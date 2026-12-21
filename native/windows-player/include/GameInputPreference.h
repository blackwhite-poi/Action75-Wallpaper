#pragma once

namespace action75 {
// Preference survives transient relay failures. A startup attempt is consumed
// before launching the helper, so a declined UAC prompt cannot loop.
struct GameInputPreference {
  bool enabled = false;
  bool restorePending = false;

  void load(bool saved) { enabled = restorePending = saved; }
  bool takeRestore(bool eligible) {
    if (!restorePending || !eligible) return false;
    restorePending = false;
    return true;
  }
  void manualRequest() { restorePending = false; }
  bool set(bool value) {
    restorePending = false;
    if (enabled == value) return false;
    enabled = value;
    return true;
  }
};
} // namespace action75
