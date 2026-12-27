#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

namespace action75 {
struct DisplayIdentity {
  std::wstring path;
  std::wstring serial;
  bool empty() const noexcept { return path.empty() && serial.empty(); }
};

struct Monitor {
  std::wstring device;
  RECT bounds{};
  RECT work{};
  bool primary = false;
  DisplayIdentity identity;
};

// Owned by the player, outliving its windows, guard and output resources.
// Revalidation, suspend and hot-plug must not give another player a takeover gap.
class DisplayClaims final {
public:
  DisplayClaims() = default;
  ~DisplayClaims();
  DisplayClaims(const DisplayClaims &) = delete;
  DisplayClaims &operator=(const DisplayClaims &) = delete;
  bool acquire(const DisplayIdentity &identity);
  static constexpr auto ProtocolProperty = L"Action75.DisplayClaims.v1";
  bool legacyConflict(const RECT &bounds);

private:
  std::vector<std::pair<std::uint64_t, HANDLE>> held_;
  HANDLE legacyProcess_ = nullptr;
};

std::vector<Monitor> monitors();

// Only a user-bound device may own output. A missing target requires re-selection.
const Monitor *resolveMonitor(const std::vector<Monitor> &list, const DisplayIdentity &wanted);
// A guard may protect only the exact output that the player has already placed.
bool matchesOutput(const std::vector<Monitor> &list, const DisplayIdentity &identity,
                   const std::wstring &device, const RECT &window);
}
