#pragma once

#include "NativePluginSession.h"
#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <utility>

namespace action75 {

// Each scene owns its worker and all input waiting for its current frame.
// NativePluginSession still owns the process, mailbox and graphics resources.
class SceneWorker {
public:
  void create() {
    reset();
    session_ = std::make_unique<NativePluginSession>();
  }
  void reset() {
    session_.reset();
    queue_.clear();
    suspended_ = false;
    settingsHold_ = false;
    delay = -1;
  }
  explicit operator bool() const noexcept { return session_ != nullptr; }
  NativePluginSession *operator->() const noexcept { return session_.get(); }
  int32_t delay = -1;

  bool framePending() const { return session_ && session_->renderPending(); }
  bool eventPending() const { return session_ && session_->eventPending(); }
  bool hitTestPending() const { return session_ && session_->hitTestPending(); }
  bool mailboxPending() const { return session_ && session_->mailboxPending(); }
  bool pending() const { return mailboxPending() || settingsHold_ || !queue_.empty(); }
  // Hold callbacks and rendering through the host-side commit or rollback after
  // a Settings reply relinquishes the worker mailbox.
  void holdSettings(bool held) noexcept { settingsHold_ = held; }
  size_t queued() const { return queue_.size() + (eventPending() ? 1u : 0u); }
  bool suspended() const { return suspended_; }
  bool setSuspended(bool value) {
    return session_ && std::exchange(suspended_, value) != value;
  }

  // Only input and visibility transitions may be queued. Settings are a
  // synchronous part of a profile transaction and never enter this queue.
  enum class InputDecision { Immediate, Queued, Overflow };
  InputDecision deferInput(uint32_t type, float x, float y, const char *code) {
    if (!pending())
      return InputDecision::Immediate;
    if (type == A75_POINTER_MOVE && !queue_.empty() && queue_.back().type == type)
      queue_.pop_back();
    if (type == A75_INPUT_RESET || queue_.size() >= 128) {
      // Never lose a release in isolation. Preserve the latest requested
      // mode unless the incoming transition already supersedes it.
      const auto last = std::find_if(queue_.rbegin(), queue_.rend(), [](const auto &item) {
        return item.type == A75_PAUSE || item.type == A75_RESUME;
      });
      const auto mode = last == queue_.rend() ? 0u : last->type;
      queue_.clear();
      queue_.push_back({A75_INPUT_RESET, 0, 0, {}});
      if (mode && type != A75_PAUSE && type != A75_RESUME)
        queue_.push_back({mode, 0, 0, {}});
      // The edge that hit the limit belongs to the discarded batch too.
      // Replaying a Down here would leave it held across the reset.
      if (type == A75_INPUT_RESET)
        return InputDecision::Queued;
      if (type < A75_KEY_DOWN || type > A75_POINTER_UP)
        queue_.push_back({type, x, y, code ? code : ""});
      return InputDecision::Overflow;
    }
    queue_.push_back({type, x, y, code ? code : ""});
    return InputDecision::Queued;
  }

  enum class Tick { StartFrame, ContinueFrame, CallbacksOnly, Failed };

  template <class Finish, class Deliver, class Complete>
  Tick beforeDraw(std::string &error, bool current, Finish &&finish, Deliver &&deliver, Complete &&complete) {
    if (!pending())
      return Tick::StartFrame;
    if (current && framePending())
      return Tick::ContinueFrame;
    // Reclaim an obsolete reply even after rapid pause/resume. A new
    // explicit edit can still render once while the scene clock is frozen.
    if (framePending() && !finish())
      return Tick::Failed;
    if (eventPending()) {
      uint32_t type = 0;
      if (!session_->pollEvent(type, error))
        return Tick::Failed;
      if (eventPending() || !complete(type))
        return Tick::CallbacksOnly;
    }
    if (hitTestPending()) {
      if (!session_->pollHitTest(error))
        return Tick::Failed;
      if (hitTestPending())
        return Tick::CallbacksOnly;
    }
    drain(deliver);
    return Tick::CallbacksOnly;
  }

  template <class Deliver>
  void afterPresent(Deliver &&deliver) {
    if (!queue_.empty())
      drain(deliver);
  }

  bool exited(const std::string &packId, std::string &error) {
    if (!session_ || session_->active())
      return false;
    error = "Wallpaper worker exited; pack=" + packId + " " + session_->diagnosticSummary();
    // A failed worker can signal its final HRESULT and phase just before exit.
    if (eventPending()) {
      uint32_t ignored = 0;
      session_->pollEvent(ignored, error);
    } else if (framePending()) {
      session_->pollExitedRender(error);
    } else if (hitTestPending()) {
      session_->pollHitTest(error);
    }
    return true;
  }

  enum class SettingsSource { External, InputPatch };
  bool settingsReady(SettingsSource source) const {
    // The drain may yield between callbacks. External edits wait for them
    // all. A patch completes the current input before the next callback.
    return source == SettingsSource::InputPatch ? !mailboxPending() : !pending();
  }

private:
  struct Input {
    uint32_t type;
    float x, y;
    std::string code;
  };
  std::unique_ptr<NativePluginSession> session_;
  std::deque<Input> queue_;
  bool suspended_ = false;
  bool settingsHold_ = false;

  template <class Deliver>
  void drain(Deliver &deliver) {
    using Clock = std::chrono::steady_clock;
    const auto until = Clock::now() + std::chrono::milliseconds(4);
    while (session_ && !queue_.empty() && !mailboxPending() && !settingsHold_) {
      auto input = std::move(queue_.front());
      queue_.pop_front();
      if (!deliver(input.type, input.x, input.y, input.code.c_str()) || Clock::now() >= until)
        break;
    }
  }
};
} // namespace action75
