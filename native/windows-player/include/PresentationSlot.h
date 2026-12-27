#pragma once
#include <cstdint>
#include <optional>

namespace action75 {
// One session, one target, one serialized owner. The caller serializes the
// final permission check with begin(), and publishes completion before
// admitting another attempt. No driver call or clock is part of this state.
class PresentationSlot {
public:
  struct Frame {
    std::uint64_t ticket, epoch;
  };
  struct Attempt {
    Frame frame;
    std::uint64_t serial;
  };
  enum class Outcome { Accepted, Busy, Failed };
  enum class Reply { Issued, Cancelled, Settling, Invalidated, Ignored, Send, Unknown, Retryable, Settled };

  struct Snapshot {
    std::uint64_t latest = 0, epoch = 0, serial = 0;
    bool pending = false, uncertain = false, stopRetry = false;
    std::optional<Attempt> slot, last;
  };

  bool occupied() const noexcept { return state_.slot.has_value(); }
  bool uncertain() const noexcept { return state_.uncertain; }
  std::uint64_t epoch() const noexcept { return state_.epoch; }
  Snapshot snapshot() const noexcept { return state_; }

  // Ticket zero signals exhaustion. Reserve the final epoch for revocation
  // so even the last usable epoch can be invalidated without wrapping.
  Frame request() noexcept {
    if (state_.latest == UINT64_MAX || state_.serial == UINT64_MAX || epoch() == UINT64_MAX)
      return {};
    state_.pending = true;
    return {++state_.latest, epoch()};
  }

  Reply invalidate() noexcept {
    if (epoch() != UINT64_MAX)
      ++state_.epoch;
    state_.pending = false;
    return occupied() ? Reply::Settling : Reply::Invalidated;
  }

  Reply cancel(std::uint64_t ticket) noexcept {
    if (occupied() && state_.slot->frame.ticket == ticket) {
      state_.stopRetry = true;
      return Reply::Settling;
    }
    if (!state_.pending || ticket != state_.latest)
      return Reply::Ignored;
    state_.pending = false;
    return Reply::Cancelled;
  }

  std::optional<Attempt> begin(Frame frame) noexcept {
    if (occupied() || !state_.pending || frame.ticket != state_.latest ||
        frame.epoch != epoch() || state_.serial == UINT64_MAX)
      return std::nullopt;
    state_.pending = false;
    state_.slot = Attempt{frame, ++state_.serial};
    return state_.slot;
  }

  Reply timeout(Attempt attempt) noexcept {
    if (!owns(attempt))
      return Reply::Ignored;
    state_.uncertain = true; // Only an exact completion can release the slot.
    return Reply::Unknown;
  }

  Reply complete(Attempt attempt, Outcome outcome) noexcept {
    if (!owns(attempt))
      return Reply::Ignored;
    const bool sameEpoch = attempt.frame.epoch == epoch();
    const bool latest = attempt.frame.ticket == state_.latest;
    const bool retry = outcome == Outcome::Busy && latest && sameEpoch && state_.serial != UINT64_MAX &&
                       !state_.stopRetry && !uncertain();
    // A newer queued intent cannot erase an accepted submission. A revoked
    // target may return a historical receipt but cannot advance last.
    if (sameEpoch && outcome == Outcome::Accepted)
      state_.last = attempt;
    if (latest)
      state_.pending = retry;
    state_.uncertain = state_.stopRetry = false;
    state_.slot.reset();
    return retry ? Reply::Retryable : Reply::Settled;
  }

private:
  Snapshot state_;
  bool owns(Attempt attempt) const noexcept {
    return occupied() && state_.slot->serial == attempt.serial &&
           state_.slot->frame.ticket == attempt.frame.ticket &&
           state_.slot->frame.epoch == attempt.frame.epoch;
  }
};
} // namespace action75
