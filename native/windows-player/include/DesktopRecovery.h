#pragma once

#include <algorithm>
#include <windows.h>

namespace action75 {

// Backoff belongs to the entire loss of output, including short-lived
// placements. Retrying the preferred Explorer child on a working popup is
// separate and remains the responsibility of DesktopWallpaperLayer.
class DesktopRecovery {
public:
  enum class Issue { None, AccessBlocked, BindFailed, PlacementFailed, ShowFailed };
  bool waiting() const { return issue_ != Issue::None; }
  bool confirming() const { return candidate_ != nullptr; }
  bool needsFrame() const { return confirming() && !confirmAt_; }
  bool due() const { return waiting() && GetTickCount64() >= retryAt_; }
  const char *issue() const {
    switch (issue_) {
    case Issue::AccessBlocked: return "access-blocked";
    case Issue::BindFailed: return "bind-failed";
    case Issue::PlacementFailed: return "placement-failed";
    case Issue::ShowFailed: return "show-failed";
    default: return "";
    }
  }

  void defer(Issue issue) {
    candidate_ = nullptr;
    issue_ = issue;
    retryAt_ = GetTickCount64() + delay_;
    delay_ = (std::min)(delay_ * 2, 5000u);
  }

  // A placement permits drawing, but is not proof that anything was displayed.
  bool placed(HWND target) {
    if (!waiting() && (!confirming() || candidate_ == target))
      return false;
    issue_ = Issue::None;
    candidate_ = target;
    invalidateFrame();
    return true;
  }

  void invalidateFrame() { confirmAt_ = 0; }
  void presented(HWND target) {
    if (needsFrame() && candidate_ == target)
      confirmAt_ = GetTickCount64() + 500;
  }
  bool confirm(HWND target, bool visible) {
    if (!visible || candidate_ != target) {
      invalidateFrame();
      return false;
    }
    if (!confirming() || !confirmAt_ || GetTickCount64() < confirmAt_)
      return false;
    reset();
    return true;
  }
  void reset() { *this = {}; }

private:
  HWND candidate_ = nullptr;
  Issue issue_ = Issue::None;
  ULONGLONG retryAt_ = 0, confirmAt_ = 0;
  unsigned delay_ = 500;
};
} // namespace action75
