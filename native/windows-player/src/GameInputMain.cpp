#include "InputRelayWire.h"
#include "RawKeyboard.h"

#include <shellapi.h>
#include <wtsapi32.h>
#include <array>
#include <cwchar>

using namespace action75;
using namespace action75::input_relay;

namespace {
constexpr wchar_t ClassName[] = L"Action75GameInputCapture";

bool elevated() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    Handle owned(token);
    TOKEN_ELEVATION elevation{};
    DWORD length{};
    return GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &length) &&
           elevation.TokenIsElevated != 0;
}

PlayerConfig captureMapping() {
    PlayerConfig config;
    config.deviceGroup = DeviceGroup;
    for (std::uint16_t usage = 4; usage <= 0xe7; ++usage)
        config.keys.push_back({{}, usage, 0, 0});
    // RawKeyboard derives the firmware Fn event from these two positions.
    // Only the usages are sent; the ordinary player applies its own mapping.
    config.keys[0xe4 - 4].code = "ControlRight";
    config.keys[0xe6 - 4].code = "AltRight";
    return config;
}

class Capture {
public:
    explicit Capture(HANDLE pipe)
        : pipe_(pipe), keyboard_(captureMapping(), [this](const KeyEvent& edge) {
            send(edge.down ? Kind::Down : Kind::Up, static_cast<std::uint8_t>(edge.usage));
        }) {}

    ~Capture() {
        if (readPending_) cancel(pipe_, read_);
        if (writePending_) cancel(pipe_, write_);
        keyboard_.resetInput(false);
        if (window_) {
            WTSUnRegisterSessionNotification(window_);
            DestroyWindow(window_);
        }
    }

    bool run() {
        if (!readEvent_ || !writeEvent_) return false;
        read_.hEvent = readEvent_.value;
        write_.hEvent = writeEvent_.value;
        DWORD bytes{};
        // This endpoint sends events only. Closing the player endpoint, or
        // sending anything to the helper, terminates capture.
        if (ReadFile(pipe_, &unexpected_, sizeof(unexpected_), &bytes, &read_) ||
            GetLastError() != ERROR_IO_PENDING) return false;
        readPending_ = true;
        const auto instance = GetModuleHandleW(nullptr);
        WNDCLASSW type{};
        type.lpfnWndProc = procedure;
        type.hInstance = instance;
        type.lpszClassName = ClassName;
        if (!RegisterClassW(&type)) return false;
        window_ = CreateWindowExW(0, ClassName, L"", WS_POPUP, 0, 0, 0, 0,
                                  nullptr, nullptr, instance, this);
        if (!window_ || !WTSRegisterSessionNotification(window_, NOTIFY_FOR_THIS_SESSION) ||
            !keyboard_.attach(window_, true) || !keyboard_.selectedDeviceCount() ||
            !keyboard_.shortcutHookActive()) return false;
        send(Kind::Ready);
        const HANDLE waits[] = {readEvent_.value};
        while (!stopping_) {
            if (MsgWaitForMultipleObjectsEx(1, waits, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE)
                != WAIT_OBJECT_0 + 1) break;
            MSG message{};
            for (unsigned count = 0; count < 32 &&
                 PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++count) {
                if (message.message == WM_QUIT) return true;
                DispatchMessageW(&message);
                if (stopping_) break;
            }
        }
        return true;
    }

private:
    void send(Kind kind, std::uint8_t usage = 0) {
        if (stopping_) return;
        outgoing_ = {kind, usage};
        DWORD sent{};
        if (WriteFile(pipe_, &outgoing_, sizeof(outgoing_), &sent, &write_) &&
            sent == sizeof(outgoing_)) return;
        // A stalled player must never block the input message loop. The
        // receiver resets held keys and reverts to local input on disconnect.
        writePending_ = GetLastError() == ERROR_IO_PENDING;
        stopping_ = true;
    }

    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
        auto* self = reinterpret_cast<Capture*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Capture*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self) {
            if (message == WM_WTSSESSION_CHANGE) {
                if (w == WTS_SESSION_LOCK || w == WTS_CONSOLE_DISCONNECT || w == WTS_REMOTE_DISCONNECT) {
                    self->locked_ = true;
                    self->keyboard_.resetInput(false);
                    self->send(Kind::Reset);
                } else if (w == WTS_SESSION_UNLOCK || w == WTS_CONSOLE_CONNECT || w == WTS_REMOTE_CONNECT) {
                    self->keyboard_.resetInput(false);
                    self->keyboard_.refreshDevices();
                    self->locked_ = false;
                }
            } else if (!self->locked_) {
                self->keyboard_.process(message, w, l);
            }
        }
        return DefWindowProcW(window, message, w, l);
    }

    HANDLE pipe_;
    Handle readEvent_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle writeEvent_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED read_{}, write_{};
    Packet outgoing_{};
    std::uint8_t unexpected_{};
    bool readPending_ = false, writePending_ = false, stopping_ = false, locked_ = false;
    HWND window_ = nullptr;
    RawKeyboard keyboard_;
};
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32) || !elevated()) return 2;
    int count{};
    auto** args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args) return 2;
    const auto free = std::unique_ptr<LPWSTR, decltype(&LocalFree)>(args, LocalFree);
    if (count != 3 || !validPipe(args[1])) return 2;
    wchar_t* end = nullptr;
    const auto wanted = wcstoul(args[2], &end, 10);
    if (!wanted || !end || *end) return 2;
    Handle pipe(CreateFileW(args[1], FILE_GENERIC_READ | FILE_WRITE_DATA, 0, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                            nullptr));
    if (!pipe) return 3;
    DWORD owner{}, ownerSession{}, selfSession{};
    if (!GetNamedPipeServerProcessId(pipe.value, &owner) || owner != wanted ||
        !GetNamedPipeServerSessionId(pipe.value, &ownerSession) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &selfSession) || selfSession != ownerSession)
        return 4;
    try {
        Capture capture(pipe.value);
        return capture.run() ? 0 : 5;
    } catch (const std::exception&) {
        return 5;
    }
}
