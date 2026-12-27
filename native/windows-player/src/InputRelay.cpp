#include "InputRelay.h"

#include <bcrypt.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>
#include <array>
#include <filesystem>
#include <thread>

namespace action75 {
using namespace input_relay;

namespace {
std::filesystem::path bundledHelper() {
    // Use the executable's directory so a library or runtime override cannot
    // choose the image passed to the Windows elevation prompt.
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size())
        return {};
    path.resize(length);
    return std::filesystem::path(path).parent_path() / Executable;
}
} // namespace

bool InputRelay::helperAvailable() {
    const auto helper = bundledHelper();
    std::error_code error;
    return !helper.empty() && std::filesystem::is_regular_file(helper, error);
}

InputRelay::~InputRelay() { stop(); }

bool InputRelay::start() {
    if (pipe_) return true;
    // A cancelled request closes its unique pipe immediately, but Windows
    // can still be displaying that request's consent dialog. Keep its launch
    // future until it settles; never issue another runas concurrently.
    if (launch_.valid()) {
        if (launch_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            error_ = "launch";
            return false;
        }
        // Never adopt a stopped request's process handle or pipe.
        launch_ = {};
    }
    const auto helper = bundledHelper();
    std::error_code fileError;
    if (helper.empty() || !std::filesystem::is_regular_file(helper, fileError)) {
        error_ = "componentMissing";
        return false;
    }
    std::array<UCHAR, 16> nonce{};
    if (BCryptGenRandom(nullptr, nonce.data(), static_cast<ULONG>(nonce.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        error_ = "pipe";
        return false;
    }
    std::wstring name = PipePrefix;
    constexpr wchar_t hex[] = L"0123456789abcdef";
    for (const auto byte : nonce) {
        name += hex[byte >> 4];
        name += hex[byte & 15];
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    // Read (for disconnect and peer identity) plus WRITE_DATA, without
    // FILE_CREATE_PIPE_INSTANCE. The client must also match the exact child.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;0x12008b;;;BA)(A;;GA;;;SY)", SDDL_REVISION_1, &descriptor, nullptr)) {
        error_ = "pipe";
        return false;
    }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    pipe_.reset(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                                FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_MESSAGE |
                                PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS,
                                1, 256, 8192, 0, &attributes));
    LocalFree(descriptor);
    event_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!pipe_ || !event_) {
        fail("pipe");
        return false;
    }
    operation_ = {};
    operation_.hEvent = event_.value;
    connectCompleted_ = ConnectNamedPipe(pipe_.value, &operation_) != FALSE;
    if (!connectCompleted_) {
        const auto error = GetLastError();
        if (error != ERROR_IO_PENDING && error != ERROR_PIPE_CONNECTED) {
            fail("pipe");
            return false;
        }
        connectCompleted_ = error == ERROR_PIPE_CONNECTED;
    }
    step_ = Step::Connecting;
    error_.clear();
    deadline_ = GetTickCount64() + 90000;
    const auto args = name + L" " + std::to_wstring(GetCurrentProcessId());
    try {
        std::promise<std::shared_ptr<Handle>> result;
        launch_ = result.get_future();
        // UAC can wait for a person to respond. Closing the player closes the
        // pipe immediately, including when consent comes after shutdown.
        if (launcher_) {
            launcher_(args, std::move(result));
            return true;
        }
        std::thread([helper, args, result = std::move(result)]() mutable {
            const auto workingDirectory = helper.parent_path();
            const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            const auto child = std::make_shared<Handle>();
            SHELLEXECUTEINFOW shell{sizeof(shell)};
            shell.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
            shell.lpVerb = L"runas";
            shell.lpFile = helper.c_str();
            shell.lpParameters = args.c_str();
            shell.lpDirectory = workingDirectory.c_str();
            shell.nShow = SW_HIDE;
            if (ShellExecuteExW(&shell)) child->reset(shell.hProcess);
            const auto error = *child ? ERROR_SUCCESS : GetLastError();
            if (SUCCEEDED(com)) CoUninitialize();
            if (error == ERROR_SUCCESS)
                result.set_value(child);
            else
                result.set_exception(std::make_exception_ptr(error));
        }).detach();
    } catch (const std::exception&) {
        fail("launch");
        return false;
    }
    return true;
}

void InputRelay::stop() {
    if (pipe_ && step_ != Step::Idle && !(step_ == Step::Connecting && connectCompleted_))
        cancel(pipe_.value, operation_);
    step_ = Step::Idle;
    pipe_.reset();
    event_.reset();
    child_.reset();
    // The outstanding consent result is deliberately retained until it
    // settles. With pipe_ closed, pump() cannot adopt this old helper.
    if (active()) route_.reset(InputRoute::Source::Local, GetTickCount64());
    error_.clear();
}

void InputRelay::fail(const char* error) {
    stop();
    error_ = error;
}

HANDLE InputRelay::event() const noexcept {
    // Poll the UAC result before accepting or draining the pipe.
    return child_ && step_ != Step::Idle ? event_.value : nullptr;
}

bool InputRelay::nextRead() {
    ResetEvent(event_.value);
    operation_ = {};
    operation_.hEvent = event_.value;
    DWORD bytes{};
    if (ReadFile(pipe_.value, &packet_, sizeof(packet_), &bytes, &operation_)) {
        SetEvent(event_.value);
        return true;
    }
    return GetLastError() == ERROR_IO_PENDING;
}

void InputRelay::pump(const Dispatch& dispatch) {
    if (!pipe_) return;
    if (!active() && GetTickCount64() >= deadline_) {
        fail("timeout");
        return;
    }
    if (!child_) {
        if (launch_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        try {
            child_ = launch_.get();
        } catch (DWORD error) {
            fail(error == ERROR_CANCELLED ? "cancelled" : "launch");
            return;
        } catch (const std::exception&) {
            fail("launch");
            return;
        }
        if (!child_ || !*child_) {
            fail("launch");
            return;
        }
        deadline_ = GetTickCount64() + 5000;
    }
    if (WaitForSingleObject(child_->value, 0) == WAIT_OBJECT_0) {
        fail(active() ? "disconnected" : "unavailable");
        return;
    }
    if (step_ == Step::Connecting) {
        DWORD bytes{}, clientPid{}, clientSession{}, selfSession{};
        if (!connectCompleted_ && !GetOverlappedResult(pipe_.value, &operation_, &bytes, FALSE)) {
            if (GetLastError() != ERROR_IO_INCOMPLETE) fail("pipe");
            return;
        }
        step_ = Step::Idle;
        if (!GetNamedPipeClientProcessId(pipe_.value, &clientPid) ||
            clientPid != GetProcessId(child_->value) ||
            !GetNamedPipeClientSessionId(pipe_.value, &clientSession) ||
            !ProcessIdToSessionId(GetCurrentProcessId(), &selfSession) ||
            selfSession != clientSession || !nextRead()) {
            fail("unavailable");
            return;
        }
        step_ = Step::Reading;
    }
    for (unsigned count = 0; count < 32; ++count) {
        DWORD bytes{};
        if (!GetOverlappedResult(pipe_.value, &operation_, &bytes, FALSE)) {
            if (GetLastError() != ERROR_IO_INCOMPLETE)
                fail(active() ? "disconnected" : "unavailable");
            return;
        }
        step_ = Step::Idle;
        const auto kind = packet_.kind;
        const auto usage = packet_.usage;
        const bool valid = bytes == sizeof(packet_) && packet_.reserved == 0 &&
            (!active() ? kind == Kind::Ready && usage == 0 :
             kind == Kind::Reset ? usage == 0 :
             (kind == Kind::Down || kind == Kind::Up) && (usage == 0 || (usage >= 4 && usage <= 0xe7)));
        if (!valid) {
            fail("protocol");
            return;
        }
        if (kind == Kind::Ready)
            route_.reset(InputRoute::Source::Game, GetTickCount64());
        else if (kind == Kind::Reset)
            route_.resetCapture(GetTickCount64());
        dispatch(packet_);
        if (!nextRead()) {
            fail("disconnected");
            return;
        }
        step_ = Step::Reading;
    }
}

} // namespace action75
