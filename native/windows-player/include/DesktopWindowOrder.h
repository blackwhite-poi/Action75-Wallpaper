#pragma once

#include <string>
#include <windows.h>
#include <dwmapi.h>

namespace action75::desktop_order {

// Adjacent placement is preferable but not required. On a machine with
// mixed integrity levels, Windows can deny even *referencing* an unrelated
// HWND in SetWindowPos. Only cross windows which cannot be obscured on the
// output monitor. Never change another process's windows to create space.
inline bool clearOfOutput(HWND h, HWND controller, const RECT &wanted) {
  if (!IsWindow(h))
    return false;
  // This is the opaque surface which will be hidden when switching outputs.
  if (h == controller || !IsWindowVisible(h) || IsIconic(h))
    return true;
  RECT r{}, overlap{};
  if (!GetWindowRect(h, &r))
    return false;
  if (!IntersectRect(&overlap, &wanted, &r))
    return true;
  DWORD cloaked = 0;
  return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
         cloaked != 0;
}

inline bool ordinary(HWND h) {
  if (!h)
    return false;
  SetLastError(ERROR_SUCCESS);
  const auto style = GetWindowLongPtrW(h, GWL_EXSTYLE);
  return (style || !GetLastError()) && !(style & WS_EX_TOPMOST) && IsWindow(h);
}

// Check the actual order after positioning and again before showing, on
// maintenance, and after an external window changes. The shell must be
// below us, and no intervening window may be covered. Bound traversal
// even if windows are being reordered or destroyed during the walk.
inline bool safe(HWND target, HWND shell, HWND controller, const RECT &wanted,
                 HWND *obstruction = nullptr) {
  if (!ordinary(target) || !IsWindowVisible(shell) || IsIconic(shell))
    return false;
  HWND h = shell;
  for (unsigned i = 0; i < 512; ++i) {
    h = GetWindow(h, GW_HWNDPREV);
    if (h == target)
      return true;
    if (!h || !clearOfOutput(h, controller, wanted)) {
      if (obstruction)
        *obstruction = h;
      return false;
    }
  }
  return false;
}

inline std::string unknown(DWORD code) { return "unknown(" + std::to_string(code) + ")"; }

// Do not attempt to open tokens until a failure. A failed query must not
// be reported as normal or low integrity. No titles or paths are recorded.
inline std::string integrity(HANDLE token) {
  alignas(TOKEN_MANDATORY_LABEL)
      BYTE buffer[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE]{};
  DWORD length = 0;
  if (!GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer), &length))
    return unknown(GetLastError());
  auto sid = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(buffer)->Label.Sid;
  if (!IsValidSid(sid) || !*GetSidSubAuthorityCount(sid))
    return unknown(ERROR_INVALID_SID);
  return std::to_string(*GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1));
}

inline std::string privileges(DWORD pid) {
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process)
    return "token=" + unknown(GetLastError());
  HANDLE token{};
  const bool opened = OpenProcessToken(process, TOKEN_QUERY, &token);
  const auto code = GetLastError();
  CloseHandle(process);
  if (!opened)
    return "token=" + unknown(code);
  DWORD ui = 0, length = 0;
  const auto access = GetTokenInformation(token, TokenUIAccess, &ui, sizeof(ui), &length)
                          ? std::to_string(ui)
                          : unknown(GetLastError());
  const auto il = integrity(token);
  CloseHandle(token);
  return "il=" + il + ",uiAccess=" + access;
}

inline std::string describe(HWND h, const RECT &wanted) {
  if (!h)
    return "none";
  DWORD pid = 0, session = 0;
  if (!GetWindowThreadProcessId(h, &pid))
    return unknown(GetLastError());
  const auto sessionId =
      ProcessIdToSessionId(pid, &session) ? std::to_string(session) : unknown(GetLastError());
  wchar_t name[96]{};
  const int n = GetClassNameW(h, name, 96);
  std::string cls;
  for (int i = 0; i < n; i++)
    cls += (name[i] >= 33 && name[i] <= 126) ? static_cast<char>(name[i]) : '_';
  RECT r{}, overlap{};
  const auto intersects = GetWindowRect(h, &r)
                              ? std::to_string(!!IntersectRect(&overlap, &r, &wanted))
                              : unknown(GetLastError());
  DWORD cloaked = 0;
  const auto cloak = DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
  SetLastError(ERROR_SUCCESS);
  const auto style = GetWindowLongPtrW(h, GWL_EXSTYLE);
  const auto ec = GetLastError();
  return "{pid=" + std::to_string(pid) + ",class=" + cls + ",session=" + sessionId + "," +
         privileges(pid) + ",visible=" + std::to_string(!!IsWindowVisible(h)) +
         ",minimized=" + std::to_string(!!IsIconic(h)) +
         ",cloaked=" + (SUCCEEDED(cloak) ? std::to_string(cloaked) : unknown(cloak)) +
         ",topmost=" + (style || !ec ? std::to_string(!!(style & WS_EX_TOPMOST)) : unknown(ec)) +
         ",overlap=" + intersects + "}";
}

enum class Mode { None, Child, Popup, Regional, Independent };

inline const char *name(Mode mode) {
  switch (mode) {
  case Mode::Child:
    return "child";
  case Mode::Popup:
    return "popup";
  case Mode::Regional:
    return "regional";
  case Mode::Independent:
    return "independent";
  default:
    return "none";
  }
}

struct Popup {
  HWND target;
  HWND shell;
  HWND controller;
  const RECT &wanted;
  static constexpr UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER;

  // If a racing anchor became topmost, undo the promotion immediately and
  // reject it. In particular never use HWND_TOP to mask an access failure.
  DWORD position(HWND after, bool keepOrder) const {
    if (!keepOrder && (!ordinary(after) || after == target))
      return ERROR_INVALID_WINDOW_HANDLE;
    SetLastError(ERROR_SUCCESS);
    if (!SetWindowPos(target, after, wanted.left, wanted.top, wanted.right - wanted.left,
                      wanted.bottom - wanted.top, flags | (keepOrder ? SWP_NOZORDER : 0))) {
      const DWORD code = GetLastError();
      return code ? code : ERROR_RETRY;
    }
    if (GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST) {
      SetWindowPos(target, HWND_NOTOPMOST, 0, 0, 0, 0,
                   flags | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW);
      return ERROR_RETRY;
    }
    return ERROR_SUCCESS;
  }

  // Once insertion directly above the desktop is denied, try a bounded
  // number of higher anchors, verifying every skipped window. The anchor
  // itself can be visible: the surface is inserted *below* it.
  bool regional(bool denyAll) const {
    if (denyAll)
      return false;
    HWND h = GetWindow(shell, GW_HWNDPREV);
    for (unsigned i = 0; i < 16; ++i) {
      if (!h || h == target || !clearOfOutput(h, controller, wanted))
        break;
      h = GetWindow(h, GW_HWNDPREV);
      if (!h || h == target || !ordinary(h))
        break;
      if (position(h, false) == ERROR_SUCCESS && safe(target, shell, controller, wanted))
        return true;
    }
    return false;
  }
};
} // namespace action75::desktop_order
