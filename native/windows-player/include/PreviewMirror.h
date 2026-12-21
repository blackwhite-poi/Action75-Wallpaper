#pragma once
#include "RawKeyboard.h"
#include <algorithm>
#include <functional>
#include <string>
#include <windows.h>

namespace action75 {
// The display player is the only physical input owner. The offscreen window
// gets mapped gestures, never a second keyboard hook or a replay on reconnect.
class PreviewMirror {
  HWND target_ = nullptr;
  DWORD pid_ = 0;
  std::wstring marker_;
  std::string pack_;
  static std::wstring marker(const std::wstring &root, const std::string &pack) {
    return root + L"-Preview-" + std::to_wstring(std::hash<std::string>{}(pack));
  }
  static HANDLE tag(DWORD pid) { return reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(pid)); }
  struct Source { DWORD pid; HWND preview; std::wstring marker; };
  static BOOL CALLBACK findSource(HWND h, LPARAM data) {
    const auto &src = *reinterpret_cast<const Source *>(data);
    DWORD pid = 0;
    if (GetWindowThreadProcessId(h, &pid) && pid == src.pid && GetPropW(h, src.marker.c_str())) {
      PostMessageW(h, Attach, reinterpret_cast<WPARAM>(src.preview), 0);
      return FALSE;
    }
    return TRUE;
  }
  static bool sameExecutable(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    std::wstring path(32768, 0), own(32768, 0);
    DWORD length = static_cast<DWORD>(path.size());
    const bool same = QueryFullProcessImageNameW(process, 0, path.data(), &length) &&
                      GetModuleFileNameW(nullptr, own.data(), static_cast<DWORD>(own.size())) == length &&
                      _wcsicmp(path.c_str(), own.c_str()) == 0;
    CloseHandle(process);
    return same;
  }
  void send(WPARAM w, LPARAM l) {
    if (!target_) return;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(target_, &pid) || pid != pid_ ||
        GetPropW(target_, marker_.c_str()) != tag(GetCurrentProcessId()) ||
        !PostMessageW(target_, Gesture, w, l))
      target_ = nullptr;
  }
public:
  static constexpr UINT Attach = WM_APP + 91, Gesture = WM_APP + 92;
  static constexpr WPARAM Reset = 0x20000;
  std::uint64_t downs = 0, ups = 0;

  void follow(HWND preview, DWORD player, const std::wstring &root, const std::string &pack) {
    if (!player) return;
    detach(preview);
    marker_ = marker(root, pack);
    if (!SetPropW(preview, marker_.c_str(), tag(player))) return;
    Source source{player, preview, root + L"-PlayerWindow"};
    EnumWindows(findSource, reinterpret_cast<LPARAM>(&source));
  }
  void detach(HWND preview) {
    if (!marker_.empty()) RemovePropW(preview, marker_.c_str());
  }
  void attach(HWND target, const std::wstring &root, const std::string &pack) {
    const auto property = marker(root, pack);
    DWORD pid = 0;
    if (!target || pack.empty() || !GetWindowThreadProcessId(target, &pid) ||
        pid == GetCurrentProcessId() || GetPropW(target, property.c_str()) != tag(GetCurrentProcessId()) ||
        !sameExecutable(pid)) return;
    target_ = target;
    pid_ = pid;
    marker_ = property;
    pack_ = pack;
  }
  void reset() { send(Reset, 0); }
  void key(const KeyEvent &event, const std::string &pack) {
    if (!target_ || pack != pack_) return;
    const auto coord = [](float x) { return static_cast<WORD>(std::clamp(x, 0.f, 1.f) * 65535.f + .5f); };
    send(MAKEWPARAM(event.usage, event.down ? 1 : 0), MAKELPARAM(coord(event.x), coord(event.y)));
  }
};
} // namespace action75

