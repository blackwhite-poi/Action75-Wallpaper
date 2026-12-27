#pragma once
#include "FrameCommit.h"
#include <cstdint>
#include <optional>

namespace action75 {
// A decoded still can outlive several attempts to present its texture. Only
// a new layer starts fresh after a successful submission or terminal failure.
class StaticMediaPresentation {
public:
  bool due(std::uint64_t now) const noexcept { return next_ && now >= *next_; }
  void hide() noexcept { if (next_) next_ = 0; }

  unsigned complete(FrameCommit::Result result, std::uint64_t now) noexcept {
    using Result = FrameCommit::Result;
    const unsigned delay = result == Result::Busy ? 33 : result == Result::Occluded ? 250 : 0;
    if (delay)
      next_ = now + delay;
    else
      next_.reset();
    return delay;
  }

private:
  std::optional<std::uint64_t> next_ = 0;
};
} // namespace action75
