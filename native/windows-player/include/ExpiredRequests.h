#pragma once
#include <array>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

namespace action75 {
// One instance per player session and request domain. Keep all 128 bits of
// each retired ticket. A hash collision must never deny a fresh request.
class ExpiredRequests {
  using Ticket = std::array<unsigned char, 16>;
  struct Hash {
    std::size_t operator()(const Ticket &ticket) const noexcept {
      return std::hash<std::string_view>{}({reinterpret_cast<const char *>(ticket.data()), ticket.size()});
    }
  };
  std::unordered_set<Ticket, Hash> ids_;

  static unsigned digit(char c) {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    throw std::invalid_argument("Invalid wallpaper request ticket");
  }
  static Ticket decode(std::string_view id) {
    Ticket ticket;
    if (id.size() != 2 * ticket.size())
      throw std::invalid_argument("Invalid wallpaper request ticket");
    for (std::size_t i = 0; i < ticket.size(); ++i)
      ticket[i] = static_cast<unsigned char>((digit(id[2 * i]) << 4) | digit(id[2 * i + 1]));
    return ticket;
  }

public:
  void retire(std::string_view id) { ids_.insert(decode(id)); }
  bool expired(std::string_view id) const { return ids_.count(decode(id)) != 0; }
  // Gate admission only. Already accepted tickets must always retire.
  void requireSpace() const {
    if (ids_.size() >= 262144)
      throw std::runtime_error("Wallpaper request history is full. Restart the player to start a new session.");
  }
};
} // namespace action75
