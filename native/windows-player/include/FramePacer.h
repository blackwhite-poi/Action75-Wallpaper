#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace action75 {
// No wall clock, timer allocation or side effects: tested independently.
// A stopped/static scene has no deadline, and never requests a periodic wake.
class FramePacer {
public:
  using Clock = std::chrono::steady_clock;
  using Time = Clock::time_point;
  using Duration = Clock::duration;
  struct Plan {
    bool due = false;
    bool timed = false;
    Duration remaining{};
  };
  static Duration period(unsigned fps) noexcept {
    const auto safe = std::clamp(fps, 1u, 120u);
    return std::chrono::duration_cast<Duration>(std::chrono::nanoseconds((1000000000ll+safe/2)/safe));
  }
  Plan plan(Time now, bool presentable, bool dirty, bool animating,
            Duration requestedInterval = {}, bool pendingWork = false,
            bool completionEvent = false) const noexcept {
    if (!presentable) return {};
    // Servicing an outstanding operation is not a new frame request. A
    // reply/fence can become ready well before the next animation deadline.
    if (pendingWork) {
      if (!pendingServicedAt_) return {true, false, {}};
      // A worker reply or fence wakes us directly. Keep a bounded watchdog
      // for timeouts and lost signals. Keyed mutexes still need fast polling.
      const auto retry = *pendingServicedAt_ + std::chrono::milliseconds(completionEvent ? 8 : 1);
      if (now >= retry) return {true, false, {}};
      return {false, true, retry - now};
    }
    if (!dirty && !animating) return {};
    if (now < retryAt_) return {false, true, retryAt_-now};
    if (dirty && requestedInterval == Duration::zero()) return {true, false, {}};
    if (!armed_) return {true, false, {}};
    // Longer plugin intervals can slow the cadence. Short requests use the
    // paced deadline, including when new work invalidates the frame.
    const auto due = !dirty && requestedInterval > period_
        ? std::max(deadline_, lastRendered_ + requestedInterval) : deadline_;
    if (now >= due) return {true, false, {}};
    return {false, true, due-now};
  }
  void servicedPendingWork(Time now, bool stillPending) noexcept {
    // Bound retries even under a flood of messages. No deadline remains when
    // the operation/queue drains; the normal frame clock is untouched.
    if (stillPending) pendingServicedAt_ = now;
    else pendingServicedAt_.reset();
  }
  void completionSignaled() noexcept { pendingServicedAt_.reset(); }
  // A single frame may span many message-loop turns. Preserve the original
  // start and dirty state across every worker reply and GPU handoff poll.
  void startFrame(Time now, bool resetPhase) noexcept {
    frameStarted_ = now;
    frameResetPhase_ = resetPhase;
  }
  void finishFrame(unsigned fps, bool remainsActive) noexcept {
    rendered(frameStarted_, fps, remainsActive, frameResetPhase_);
  }
  void rendered(Time now, unsigned fps, bool remainsActive, bool resetPhase=false) noexcept {
    lastRendered_=now;
    const auto p=period(fps);
    if (!remainsActive) {
      armed_=false;
      return;
    }
    // Preserve phase during normal scheduler jitter. After a miss of half a
    // period, rebase instead of following a long frame with a short burst.
    if (!resetPhase && armed_ && period_==p && now>=deadline_ && now-deadline_<=p/2)
      deadline_+=p;
    else
      deadline_=now+p;
    period_=p;
    armed_=true;
  }
  // Rate changes are relative to the last submitted frame. A key can wake the
  // idle rate immediately without inserting a frame inside the active budget.
  void setRate(unsigned fps) noexcept {
    const auto next=period(fps);
    if(armed_ && next!=period_){period_=next;deadline_=lastRendered_+next;}
  }
  static std::uint32_t ceilingMilliseconds(Duration d) noexcept {
    if (d<=Duration::zero()) return 1;
    const auto n=std::chrono::ceil<std::chrono::milliseconds>(d).count();
    return static_cast<std::uint32_t>(std::min<std::int64_t>(n,0xfffffffeull));
  }
  static std::int64_t relativeHundredNanoseconds(Duration d) noexcept {
    using Ticks=std::chrono::duration<std::int64_t,std::ratio<1,10000000>>;
    return -std::max<std::int64_t>(1,std::chrono::ceil<Ticks>(d).count());
  }
  // A covered window still needs one new frame when it becomes visible.
  // Throttle only redraws. IPC and worker completions keep their own clocks.
  void occluded(Time now) noexcept { retryAt_ = now + std::chrono::milliseconds(100); }
  void reset() noexcept { armed_=false; pendingServicedAt_.reset(); retryAt_={}; }
private:
  Time retryAt_{};
  std::optional<Time> pendingServicedAt_;
  Time frameStarted_{};
  bool frameResetPhase_ = false;
  bool armed_=false;
  Time deadline_{};
  Time lastRendered_{};
  Duration period_{};
};
}
