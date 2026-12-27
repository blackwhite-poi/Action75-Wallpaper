#pragma once
#include <cstdint>

namespace action75 {
namespace detail {
constexpr std::uint64_t nextSelection(std::uint64_t latest) {
  return latest == UINT64_MAX ? 0 : latest + 1;
}
} // namespace detail

// Serialized by the player. A request number identifies an attempt, never a pack.
// The caller determines when the output has actually accepted a selection.
class SelectionCommit {
public:
  std::uint64_t latest() const { return latest_; }
  std::uint64_t active() const { return active_; }
  bool current(std::uint64_t id) const { return id != 0 && id == active_; }

  // Zero means exhaustion. Neither a pending nor a live receipt is displaced.
  std::uint64_t begin() {
    const auto next = detail::nextSelection(latest_);
    if (next) {
      latest_ = next;
      pending_ = true;
    }
    return next;
  }

  bool accept(std::uint64_t attempt) {
    if (!pending_ || attempt != latest_)
      return false;
    pending_ = false;
    active_ = attempt;
    return true;
  }

  void reject(std::uint64_t attempt) {
    if (attempt == latest_)
      pending_ = false;
  }

  void clear() {
    pending_ = false;
    active_ = 0;
  }

private:
  std::uint64_t latest_ = 0, active_ = 0;
  bool pending_ = false;
};
} // namespace action75
