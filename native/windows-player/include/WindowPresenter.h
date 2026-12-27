#pragma once
#include "PresentationSlot.h"
#include <atomic>
#include <condition_variable>
#include <dxgi.h>
#include <initializer_list>
#include <mutex>
#include <thread>
#include <wrl/client.h>

namespace action75 {
// The window owns this object. The output thread can claim exactly one
// immutable chain, but cannot enter the scene, dispatch IPC or resize it.
class WindowPresenter {
public:
  struct Diagnostic {
    DWORD delayMs = 0;
    bool busy = false;
  };
  ~WindowPresenter();
  static constexpr UINT Timeout = WM_APP + 33;
  HRESULT submit(IDXGISwapChain *, HWND window, std::initializer_list<UINT> permitted, Diagnostic diagnostic);
  bool active() const noexcept { return active_; }
  bool unknown() const noexcept { return unknown_; }
  bool revoked() const noexcept { return revoked_; }
  bool timedOut() const noexcept { return timedOut_; }
  std::uint64_t serial() const noexcept { return serial_; }
  void revoke();
  void stopRetry();

private:
  void run();
  void wait(HWND window, std::initializer_list<UINT> permitted);
  struct Job {
    Microsoft::WRL::ComPtr<IDXGISwapChain> chain;
    PresentationSlot::Frame frame;
    Diagnostic diagnostic;
  };
  // Owned by the window thread, including the restricted message pump.
  bool active_ = false, revoked_ = false, timedOut_ = false;
  std::atomic<bool> unknown_{false}; // Also sampled by the legacy IPC waiter.
  std::uint64_t serial_ = 0;

  std::mutex gate_;
  std::condition_variable work_;
  std::optional<Job> job_;
  PresentationSlot slot_;
  HRESULT result_ = E_PENDING;
  bool shutdown_ = false;
  HANDLE finished_ = nullptr;
  std::thread output_;
};
} // namespace action75
