#pragma once
#include "NativeBuiltinReuse.h"
#include "NativePluginWire.h"
#include <filesystem>
#include <mutex>
#include <atomic>
#include <vector>

namespace action75::worker {
// Host side of the inherited, private control channel. Scene callback traffic
// never uses this mailbox. A response is accepted only for the current sequence.
// Sender owns remote duplicates until the attach request is signalled, then
// recipient owns them. An ambiguous send/reply makes this endpoint terminal;
// caller must retire the process rather than guessing about handle ownership.
class BuiltinReuseEndpoint {
public:
  BuiltinReuseEndpoint() = default;
  BuiltinReuseEndpoint(const BuiltinReuseEndpoint &) = delete;
  BuiltinReuseEndpoint &operator=(const BuiltinReuseEndpoint &) = delete;
  ~BuiltinReuseEndpoint() { if (control_) UnmapViewOfFile(control_); }

  bool initialize() noexcept {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    mapping_.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0,
                                     sizeof(ReuseControl), nullptr));
    request_.reset(CreateEventW(&inherit, FALSE, FALSE, nullptr));
    response_.reset(CreateEventW(&inherit, FALSE, FALSE, nullptr));
    if (!mapping_.value || !request_.value || !response_.value) return false;
    control_ = static_cast<ReuseControl *>(MapViewOfFile(mapping_.value, FILE_MAP_ALL_ACCESS, 0, 0,
                                                       sizeof(ReuseControl)));
    return control_ != nullptr;
  }
  std::array<HANDLE, 3> inherited() const noexcept {
    return {mapping_.value, request_.value, response_.value};
  }
  bool healthy() const noexcept { return !terminal_.load(); }

  HRESULT attach(HANDLE process, const std::array<HANDLE, 6> &channels,
                 const std::filesystem::path &pack, const std::filesystem::path &module,
                 std::string_view digest, LUID adapter, DWORD timeout, HANDLE cancel = nullptr) noexcept {
    std::lock_guard lock(mutex_);
    if (!control_ || terminal_.load() || !process) return E_HANDLE;
    if (cancel && WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0)
      return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    const auto &rootText = pack.native();
    const auto &moduleText = module.native();
    if (rootText.empty() || rootText.size() >= ReusePathChars || moduleText.empty() ||
        moduleText.size() >= ReusePathChars || !validDigest(digest)) return E_INVALIDARG;
    std::array<HANDLE, 6> remote{};
    auto discardRemote = [&] {
      for (auto handle : remote) if (handle) {
        HANDLE local = nullptr;
        // Before signalling, recipient cannot know about these handles.
        DuplicateHandle(process, handle, GetCurrentProcess(), &local, 0, FALSE,
                        DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
        if (local) CloseHandle(local);
      }
    };
    for (size_t i = 0; i < remote.size(); ++i) {
      if (!channels[i] && i == 4) continue;
      if (!channels[i] || !DuplicateHandle(GetCurrentProcess(), channels[i], process,
                                           &remote[i], 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        const auto hr = HRESULT_FROM_WIN32(GetLastError());
        discardRemote();
        return FAILED(hr) ? hr : E_HANDLE;
      }
    }
    control_->version = ReuseControlVersion;
    control_->op = ReuseOp::Attach;
    control_->sequence = ++sequence_;
    control_->status = E_PENDING;
    control_->channels = {reinterpret_cast<uintptr_t>(remote[0]), reinterpret_cast<uintptr_t>(remote[1]),
                          reinterpret_cast<uintptr_t>(remote[2]), reinterpret_cast<uintptr_t>(remote[3]),
                          reinterpret_cast<uintptr_t>(remote[4]), reinterpret_cast<uintptr_t>(remote[5])};
    control_->adapter = adapter;
    memcpy(control_->packDigest, digest.data(), 64);
    control_->packDigest[64] = 0;
    std::copy(rootText.begin(), rootText.end(), control_->pack);
    control_->pack[rootText.size()] = 0;
    std::copy(moduleText.begin(), moduleText.end(), control_->module);
    control_->module[moduleText.size()] = 0;
    if (!validAttachControl(*control_) || !SetEvent(request_.value)) {
      discardRemote();
      return E_INVALIDARG;
    }
    // Once signalled, nobody on the host closes remote handles directly.
    return wait(process, timeout, cancel);
  }

  HRESULT shutdown(HANDLE process, DWORD timeout) noexcept {
    std::lock_guard lock(mutex_);
    if (!control_ || terminal_.load()) return E_HANDLE;
    control_->version = ReuseControlVersion;
    control_->op = ReuseOp::Shutdown;
    control_->sequence = ++sequence_;
    control_->status = E_PENDING;
    if (!SetEvent(request_.value)) {
      terminal_.store(true);
      return E_HANDLE;
    }
    return wait(process, timeout, nullptr);
  }
private:
  HRESULT wait(HANDLE process, DWORD timeout, HANDLE cancel) noexcept {
    HANDLE waits[]{response_.value, process, cancel};
    const auto result = WaitForMultipleObjects(cancel ? 3 : 2, waits, FALSE, timeout);
    if (result == WAIT_OBJECT_0 && control_->sequence == sequence_ && control_->status != E_PENDING)
      return control_->status;
    terminal_.store(true);
    if (result == WAIT_TIMEOUT) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    if (result == WAIT_OBJECT_0 + 2) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    return E_FAIL;
  }
  std::mutex mutex_;
  std::atomic<bool> terminal_{false};
  Handle mapping_, request_, response_;
  ReuseControl *control_ = nullptr;
  uint64_t sequence_ = 0;
};
} // namespace action75::worker
