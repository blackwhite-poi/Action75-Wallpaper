#pragma once

namespace action75 {
// One monotonic time domain for the scene's events and frames. The initial
// timestamp agrees with the provisional frame rendered before activation.
class SceneClock {
public:
  void suspend(bool value, double now) noexcept {
    if (value == stopped_)
      return;
    if (value)
      since_ = now;
    else
      offset_ += now - since_;
    stopped_ = value;
  }
  double at(double now) const noexcept { return (stopped_ ? since_ : now) - offset_; }

private:
  bool stopped_ = false;
  double since_ = 0, offset_ = 0;
};

// Owned by the player loop. One worker reply at a time. A redraw requested
// during a draw survives its completion. A revoked draw must be drained,
// never presented. No locks are held across the graphics call.
class FrameCommit {
public:
  enum class Result { Accepted, Busy, Occluded, Failed };

  void request() noexcept { requested_ = true; }
  void revoke() noexcept { active_ = requested_ = false; }
  void invalidate() noexcept { revoke(); request(); }
  bool needed() const noexcept { return requested_ || active_; }

  void begin() noexcept {
    active_ = true;
    requested_ = false;
  }
  bool canSubmit() const noexcept { return active_; }
  bool complete(Result result) noexcept {
    if (!active_)
      return false;
    active_ = false;
    if (result == Result::Accepted)
      return true;
    request();
    return false;
  }

private:
  bool requested_ = true;
  bool active_ = false;
};
} // namespace action75
