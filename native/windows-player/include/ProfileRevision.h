#pragma once
#include <cstdint>
#include <optional>

namespace action75::detail {
// A missing floor is exhausted. Zero denotes no loaded or provisional token.
constexpr std::optional<std::uint64_t> invalidatedProfileFloor(
    std::optional<std::uint64_t> floor, std::uint64_t loaded, std::uint64_t issued) {
  const auto last = loaded > issued ? loaded : issued;
  if (!floor || last < *floor)
    return floor;
  if (last == UINT64_MAX)
    return std::nullopt;
  return last + 1;
}
} // namespace action75::detail
