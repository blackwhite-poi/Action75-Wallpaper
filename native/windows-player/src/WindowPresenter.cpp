#include "WindowPresenter.h"
#include "NativeRenderer.h"
#include <utility>

namespace action75 {
using Slot = PresentationSlot;

WindowPresenter::~WindowPresenter() {
  // submit() never hands an unsettled job back to the window. Shutdown
  // wakes an idle worker; it never joins a driver from a window callback.
  if (output_.joinable()) {
    {
      std::lock_guard lock(gate_);
      shutdown_ = true;
    }
    work_.notify_one();
    output_.join();
  }
  if (finished_)
    CloseHandle(finished_);
}

void WindowPresenter::run() {
  for (;;) {
    Job job;
    std::optional<Slot::Attempt> attempt;
    {
      std::unique_lock lock(gate_);
      work_.wait(lock, [&] { return shutdown_ || job_; });
      if (shutdown_)
        return;
      job = std::move(*job_);
      job_.reset();
      attempt = slot_.begin(job.frame);
    }
    // No lock, window callback or player-owned context across DXGI. Even
    // DO_NOT_WAIT doesn't bound the duration of the driver call itself.
    HRESULT result = E_ABORT;
    if (attempt) {
      result = job.diagnostic.busy ? DXGI_ERROR_WAS_STILL_DRAWING : submitFrameNow(job.chain.Get());
      if (job.diagnostic.delayMs)
        Sleep(job.diagnostic.delayMs); // Isolated test windows only, withhold the receipt.
    }
    job.chain.Reset();
    {
      std::lock_guard lock(gate_);
      result_ = result;
    }
    SetEvent(finished_);
  }
}

void WindowPresenter::revoke() {
  std::lock_guard lock(gate_);
  slot_.invalidate();
  revoked_ = active_;
}

void WindowPresenter::stopRetry() {
  std::lock_guard lock(gate_);
  const auto state = slot_.snapshot();
  if (state.slot)
    slot_.cancel(state.slot->frame.ticket);
}

void WindowPresenter::wait(HWND window, std::initializer_list<UINT> permitted) {
  // DXGI can synchronously message the window. Never block it in a bare
  // wait or pump arbitrary timers that could re-enter the renderer.
  const auto deadline = GetTickCount64() + 100;
  std::optional<int> quit;
  for (;;) {
    const auto now = GetTickCount64();
    const DWORD interval = unknown_ ? 16 : now < deadline ? static_cast<DWORD>(deadline - now) : 0;
    const auto event = MsgWaitForMultipleObjectsEx(1, &finished_, interval, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
    if (event == WAIT_OBJECT_0)
      break;
    if (event == WAIT_FAILED) {
      // Failure to pump is not a completion. Retain the lease until signaled.
      if (WaitForSingleObject(finished_, 10) == WAIT_OBJECT_0)
        break;
    }
    if (!unknown_ && GetTickCount64() >= deadline) {
      std::optional<Job> withdrawn;
      {
        std::lock_guard lock(gate_);
        const auto state = slot_.snapshot();
        if (state.slot) {
          slot_.timeout(*state.slot);
          serial_ = state.slot->serial;
        } else if (job_) {
          // No attempt exists yet. Taking the job back under the claim
          // lock prevents both a late call and a stale completion signal.
          slot_.cancel(state.latest);
          withdrawn = std::exchange(job_, std::nullopt);
        }
      }
      if (withdrawn)
        break; // Drop the lease outside the gate. Delivery is known not to have begun.
      unknown_ = true;
      timedOut_ = true;
      SendMessageW(window, Timeout, 0, 0);
    }
    MSG message{};
    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    if (!unknown_)
      continue;
    for (UINT id : permitted) {
      if (!id || !PeekMessageW(&message, window, id, id, PM_REMOVE))
        continue;
      if (message.message == WM_QUIT) {
        quit = static_cast<int>(message.wParam);
        revoke();
      } else {
        DispatchMessageW(&message);
      }
    }
  }
  if (quit)
    PostQuitMessage(*quit);
}

HRESULT WindowPresenter::submit(IDXGISwapChain *chain, HWND window, std::initializer_list<UINT> permitted,
                                Diagnostic diagnostic) {
  if (active_ || !chain)
    return DXGI_ERROR_INVALID_CALL;
  if (!output_.joinable()) {
    if (!finished_)
      finished_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!finished_)
      return HRESULT_FROM_WIN32(GetLastError());
    try {
      output_ = std::thread(&WindowPresenter::run, this);
    } catch (const std::system_error &) {
      return E_OUTOFMEMORY;
    }
  }
  Job next{chain, {}, diagnostic}; // Retain the chain outside the gate.
  active_ = true;
  revoked_ = timedOut_ = false;
  {
    std::lock_guard lock(gate_);
    next.frame = slot_.request();
    job_.emplace(std::move(next));
  }
  work_.notify_one();
  wait(window, permitted);
  std::lock_guard lock(gate_);
  active_ = unknown_ = false;
  const auto attempt = slot_.snapshot().slot;
  if (!attempt)
    return revoked_ ? E_ABORT : DXGI_ERROR_WAS_STILL_DRAWING;
  serial_ = attempt->serial;
  const auto outcome = result_ == S_OK ? Slot::Outcome::Accepted
                     : result_ == DXGI_ERROR_WAS_STILL_DRAWING ? Slot::Outcome::Busy : Slot::Outcome::Failed;
  const auto decision = slot_.complete(*attempt, outcome);
  if (decision == Slot::Reply::Ignored)
    return E_UNEXPECTED;
  // A late Busy is conclusive non-delivery, not permission to retry.
  if (outcome == Slot::Outcome::Busy && decision != Slot::Reply::Retryable && !revoked_)
    return DXGI_ERROR_WAIT_TIMEOUT;
  return result_;
}
} // namespace action75
