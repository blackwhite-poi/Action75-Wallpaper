#pragma once
#include <cwchar>
#include <string>
#include <unordered_set>
#include <windows.h>

// Explorer has two desktop layouts. In both cases leave its existing windows
// untouched.
namespace action75 {
struct ShellLayer {
  HWND parent = nullptr, after = nullptr;
};
inline DWORD shellWindowPid(HWND w) {
  DWORD pid = 0;
  GetWindowThreadProcessId(w, &pid);
  return pid;
}
inline bool shellClass(HWND w, const wchar_t *name) {
  wchar_t cls[64]{};
  return GetClassNameW(w, cls, 64) && std::wcscmp(cls, name) == 0;
}
inline std::string desktopRect(const RECT &r) {
  return std::to_string(r.left) + "," + std::to_string(r.top) + "," + std::to_string(r.right) +
         "," + std::to_string(r.bottom);
}
inline int desktopAwareness(HWND window) {
  return window ? int(GetAwarenessFromDpiAwarenessContext(GetWindowDpiAwarenessContext(window)))
                : -1;
}
inline bool usableShellWindow(HWND w) { return w && IsWindowVisible(w) && !IsIconic(w); }
inline ShellLayer findShellLayer(HWND progman, const RECT &wanted) {
  if (!progman || IsIconic(progman))
    return {};
  const auto pid = shellWindowPid(progman);
  const auto icons = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
  // Explorer may reorder windows as we traverse them. Never cycle on the
  // player's command thread, even under continuous shell churn.
  std::unordered_set<HWND> seen;
  const auto visit = [&](HWND h) { return h && seen.size() < 8192 && seen.insert(h).second; };
  if (icons && usableShellWindow(progman) && shellWindowPid(icons) == pid) {
    for (HWND h = GetWindow(icons, GW_HWNDNEXT); visit(h); h = GetWindow(h, GW_HWNDNEXT))
      if (shellClass(h, L"WorkerW") && shellWindowPid(h) == pid)
        return {progman, icons};
  }
  seen.clear();
  HWND candidate = nullptr;
  bool belowIcons = false;
  for (HWND h = GetTopWindow(nullptr); visit(h); h = GetWindow(h, GW_HWNDNEXT)) {
    if (shellWindowPid(h) != pid)
      continue;
    const bool worker = shellClass(h, L"WorkerW");
    if (!worker && h != progman)
      continue;
    if (FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr)) {
      belowIcons = true;
      continue;
    }
    // Some shells retain a hidden or undersized WorkerW while replacing it.
    if (!belowIcons || !worker || !usableShellWindow(h))
      continue;
    if (!candidate)
      candidate = h;
    RECT r{}, overlap{};
    if (GetWindowRect(h, &r) && IntersectRect(&overlap, &r, &wanted) &&
        EqualRect(&overlap, &wanted))
      return {h, HWND_TOP};
  }
  return {candidate, HWND_TOP};
}

class DesktopWallpaperLayer {
public:
  static constexpr UINT Lost = WM_APP + 54, Refresh = WM_APP + 55;
  ~DesktopWallpaperLayer() { reset(); }
  HWND get() const { return window_; }
  bool fallback() const { return ownSurface() && !GetParent(window_); }
  bool ownSurface() const {
    return window_ && shellWindowPid(window_) == GetCurrentProcessId() &&
           shellClass(window_, L"Action75DesktopSurface") &&
           reinterpret_cast<HWND>(GetWindowLongPtrW(window_, GWLP_USERDATA)) == owner_;
  }
  // A valid HWND can still be hidden, iconic or displaced by the shell.
  const char *surfaceProblem(const RECT &wanted) const {
    if (!ownSurface())
      return "lost";
    if (IsIconic(window_))
      return "minimized";
    if (!IsWindowVisible(window_))
      return "hidden";
    RECT current{};
    if (!GetWindowRect(window_, &current) || !EqualRect(&current, &wanted))
      return "misaligned";
    if (fallback() ? GetWindow(parent_, GW_HWNDPREV) != window_
                   : GetWindow(window_, GW_HWNDPREV) != after_)
      return "order-changed";
    return nullptr;
  }
  const char *refreshReason(const RECT &wanted, bool showOutput) const {
    if (!showOutput)
      return nullptr;
    if (auto problem = surfaceProblem(wanted))
      return problem;
    RECT current{};
    if (!usableShellWindow(parent_) || !GetWindowRect(parent_, &current) ||
        !EqualRect(&current, &parentBounds_))
      return "shell-changed";
    if (fallback() && GetTickCount64() >= retryChildAt_)
      return "retry-child";
    return nullptr;
  }
  std::string describe() const {
    RECT actual{};
    const bool own = ownSurface();
    const bool measured = own && GetWindowRect(window_, &actual);
    return " shell=" + shellInfo_ + " actual=" + (measured ? desktopRect(actual) : "none") +
           " visible=" + std::to_string(own && IsWindowVisible(window_)) +
           " iconic=" + std::to_string(own && IsIconic(window_));
  }
  const std::string &diagnostic() const { return diagnostic_; }
  template <class Bind>
  bool place(HWND controller, const RECT &wanted, HWND progman, bool requestLayer,
             std::string &error, Bind bind, bool testInvalidSibling = false) {
    diagnostic_.clear();
    shellInfo_ = "missing";
    if (IsRectEmpty(&wanted))
      return failed(error, "empty-output", ERROR_INVALID_DATA);
    auto layer = findShellLayer(progman, wanted);
    if (!layer.parent && progman && requestLayer) {
      DWORD_PTR ignored{};
      SendMessageTimeoutW(progman, 0x052c, 0xd, 1, SMTO_ABORTIFHUNG | SMTO_BLOCK, 300, &ignored);
      layer = findShellLayer(progman, wanted);
    }
    if (!usableShellWindow(layer.parent)) {
      error = "无法找到桌面图标下方的壁纸层，请等待 Windows 资源管理器就绪后重试。";
      return false;
    }
    // Cross-process parenting can change the player's DPI awareness, resizing
    // both windows together. Compare against the physical monitor, not the
    // host.
    RECT bounds = wanted, area{}, overlap{}, parentBounds{};
    const int controllerDpi = desktopAwareness(controller);
    const int parentDpi = desktopAwareness(layer.parent);
    const bool measured = GetWindowRect(layer.parent, &parentBounds);
    const DWORD measureError = measured ? ERROR_SUCCESS : GetLastError();
    shellInfo_ = std::string(layer.parent == progman ? "Progman" : "WorkerW") +
                 " shellRect=" + (measured ? desktopRect(parentBounds) : "unknown") +
                 " shellDpi=" + std::to_string(GetDpiForWindow(layer.parent)) +
                 " awareness=" + std::to_string(controllerDpi) + "/" + std::to_string(parentDpi);
    if (!measured) {
      diagnostic_ = issue("GetWindowRect.shell", measureError);
    } else if (controllerDpi < 0 || parentDpi < 0 || controllerDpi != parentDpi) {
      diagnostic_ = "incompatible-shell-dpi";
    } else {
      SetLastError(ERROR_SUCCESS);
      if (!MapWindowPoints(HWND_DESKTOP, layer.parent, reinterpret_cast<POINT *>(&bounds), 2) &&
          GetLastError())
        diagnostic_ = issue("MapWindowPoints", GetLastError());
      else if (!GetClientRect(layer.parent, &area))
        diagnostic_ = issue("GetClientRect.shell", GetLastError());
      else if (!IntersectRect(&overlap, &area, &bounds) || !EqualRect(&overlap, &bounds))
        diagnostic_ = "clipped-shell";
      else if (fallback() && parent_ == layer.parent && GetTickCount64() < retryChildAt_)
        diagnostic_ = retryReason_;
    }
    if (diagnostic_.empty()) {
      // Explorer may reject a child even when its geometry is valid.
      std::string childError;
      if (attach(controller, layer, wanted, bounds, parentBounds, false, childError, bind,
                 testInvalidSibling && !requestLayer)) {
        retryChildAt_ = 0;
        retryDelay_ = 5000;
        return true;
      }
      diagnostic_ = childError.empty() ? "bind.child" : childError;
      retryReason_ = diagnostic_;
      retryChildAt_ = GetTickCount64() + retryDelay_;
      retryDelay_ = retryDelay_ < 15000 ? retryDelay_ * 2 : 30000;
    }
    if (!usableShellWindow(layer.parent)) {
      diagnostic_ += " popup=shell-unavailable";
      return failed(error, "shell-unavailable", ERROR_INVALID_WINDOW_HANDLE);
    }
    if (!attach(controller, layer, wanted, wanted, parentBounds, true, error, bind,
                testInvalidSibling && !requestLayer)) {
      diagnostic_ += " popup=" + error;
      return false;
    }
    // Geometry and shell changes are detected immediately via refreshReason.
    // Do not rebuild or rebind a stable fallback twice per second.
    if (retryChildAt_ <= GetTickCount64()) {
      retryReason_ = diagnostic_;
      retryChildAt_ = GetTickCount64() + 1000;
    }
    return true;
  }

private:
  template <class Bind>
  bool attach(HWND controller, ShellLayer layer, const RECT &wanted, const RECT &bounds,
              const RECT &parentBounds, bool popup, std::string &error, Bind &bind,
              bool testInvalidSibling) {
    HWND parent = popup ? nullptr : layer.parent;
    const bool replace = !ownSurface() || GetParent(window_) != parent || parent_ != layer.parent;
    HWND target = window_;
    if (replace) {
      WNDCLASSW cls{};
      cls.lpfnWndProc = procedure;
      cls.hInstance = GetModuleHandleW(nullptr);
      cls.lpszClassName = L"Action75DesktopSurface";
      if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return failed(error, "RegisterClassW", GetLastError());
      // Create at the destination DPI. If a layered window rejects
      // no-redirection, retry without that optimization, retaining input
      // transparency.
      for (int attempt = 0;; ++attempt) {
        const DWORD style = WS_EX_NOACTIVATE | WS_EX_TRANSPARENT |
                            (popup ? WS_EX_TOOLWINDOW | WS_EX_LAYERED : WS_EX_NOPARENTNOTIFY) |
                            (attempt ? 0 : WS_EX_NOREDIRECTIONBITMAP);
        target =
            CreateWindowExW(style, cls.lpszClassName, L"", popup ? WS_POPUP : WS_CHILD, bounds.left,
                            bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                            parent, nullptr, cls.hInstance, nullptr);
        if (target && (!popup || SetLayeredWindowAttributes(target, 0, 255, LWA_ALPHA)))
          break;
        const DWORD code = GetLastError();
        const char *stage = target ? "SetLayeredWindowAttributes"
                                   : (popup ? "CreateWindowExW.popup" : "CreateWindowExW.child");
        if (target)
          DestroyWindow(target);
        if (!popup || attempt)
          return failed(error, stage, code);
        diagnostic_ += " retry-style=" + issue(stage, code);
      }
    }
    if (!replace && IsIconic(target) && (GetWindowLongPtrW(target, GWL_STYLE) & WS_VISIBLE))
      ShowWindow(target, SW_SHOWNOACTIVATE);
    RECT screen{};
    const bool moved = !GetWindowRect(target, &screen) || !EqualRect(&screen, &wanted);
    // Explorer can reorder or destroy the previous sibling during this call.
    // Re-read the anchor once. Never promote a failed insertion to topmost.
    for (int attempt = 0;; ++attempt) {
      HWND after = popup ? GetWindow(layer.parent, GW_HWNDPREV) : layer.after;
      UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER;
      if (testInvalidSibling && !attempt)
        after = reinterpret_cast<HWND>(static_cast<INT_PTR>(-42));
      else if (popup && after == target)
        flags |= SWP_NOZORDER;
      else if (popup && (!after || (GetWindowLongPtrW(after, GWL_EXSTYLE) & WS_EX_TOPMOST)))
        after = HWND_TOP;
      if (!moved && (popup ? (flags & SWP_NOZORDER) : GetWindow(target, GW_HWNDPREV) == after))
        break;
      const bool positioned =
          SetWindowPos(target, after, bounds.left, bounds.top, bounds.right - bounds.left,
                       bounds.bottom - bounds.top, flags);
      if (positioned && (popup ? GetWindow(layer.parent, GW_HWNDPREV) == target
                               : GetWindow(target, GW_HWNDPREV) == layer.after))
        break;
      const DWORD code = positioned ? ERROR_RETRY : GetLastError();
      if (popup && !attempt && IsWindowVisible(layer.parent)) {
        diagnostic_ += " retry-order=" + issue("SetWindowPos.popup", code);
        continue;
      }
      if (replace)
        DestroyWindow(target);
      return failed(error, popup ? "SetWindowPos.popup" : "SetWindowPos.child", code);
    }
    // A successful SetWindowPos can still leave the surface at the wrong DPI.
    if (!IsIconic(target) && (!GetWindowRect(target, &screen) || !EqualRect(&screen, &wanted))) {
      if (replace)
        DestroyWindow(target);
      error = "窗口与目标屏幕位置不一致。" + std::string(popup ? "popup" : "child") +
              " actual=" + desktopRect(screen);
      return false;
    }
    if (!bind(target, error)) {
      error = std::string(popup ? "bind.popup " : "bind.child ") + error;
      if (replace)
        DestroyWindow(target);
      return false;
    }
    if (replace) {
      reset();
      window_ = target;
      owner_ = controller;
      parent_ = layer.parent;
      SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(controller));
      listener_ = this;
      destroyHook_ = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY, nullptr,
                                     shellReordered, shellWindowPid(parent_), 0,
                                     WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      reorderHook_ =
          SetWinEventHook(EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER, nullptr, shellReordered, 0,
                          0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    parentBounds_ = parentBounds;
    after_ = layer.after;
    return true;
  }

public:
  bool show(bool visible, std::string *failure = nullptr) {
    if (!ownSurface()) {
      if (visible && failure)
        *failure = "surface-lost";
      return !visible;
    }
    if (visible && IsIconic(window_))
      ShowWindow(window_, SW_SHOWNOACTIVATE);
    if (bool(GetWindowLongPtrW(window_, GWL_STYLE) & WS_VISIBLE) != visible &&
        !SetWindowPos(window_, nullptr, 0, 0, 0, 0,
                      SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE |
                          (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW))) {
      if (failure)
        *failure = issue(visible ? "show" : "hide", GetLastError());
      if (!visible)
        ShowWindow(window_, SW_HIDE);
      return false;
    }
    if (visible && (!IsWindowVisible(window_) || IsIconic(window_))) {
      if (failure)
        *failure = "not-visible";
      return false;
    }
    return true;
  }
  void reset() {
    if (reorderHook_)
      UnhookWinEvent(reorderHook_);
    if (destroyHook_)
      UnhookWinEvent(destroyHook_);
    reorderHook_ = destroyHook_ = nullptr;
    if (listener_ == this)
      listener_ = nullptr;
    if (ownSurface()) {
      SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
      DestroyWindow(window_);
    }
    owner_ = parent_ = window_ = after_ = nullptr;
  }

private:
  RECT parentBounds_{};
  HWND window_ = nullptr, owner_ = nullptr, parent_ = nullptr, after_ = nullptr;
  HWINEVENTHOOK reorderHook_ = nullptr, destroyHook_ = nullptr;
  inline static DesktopWallpaperLayer *listener_ = nullptr; // One output window per player.
  static void CALLBACK shellReordered(HWINEVENTHOOK hook, DWORD, HWND window, LONG object, LONG,
                                      DWORD, DWORD) {
    auto *self = listener_;
    if (self && (self->reorderHook_ == hook || self->destroyHook_ == hook) && window &&
        (object == OBJID_WINDOW || object == OBJID_CLIENT) &&
        (window == self->parent_ || GetParent(window) == self->parent_))
      PostMessageW(self->owner_, Refresh, 0, 0);
  }
  ULONGLONG retryChildAt_ = 0, retryDelay_ = 5000;
  std::string diagnostic_, retryReason_, shellInfo_;
  static std::string issue(const char *stage, DWORD code) {
    return std::string(stage) + " win32=" + std::to_string(code);
  }
  static bool failed(std::string &error, const char *stage, DWORD code) {
    error = "无法在所选屏幕上建立透明桌面窗口。" + issue(stage, code);
    return false;
  }
  static LRESULT CALLBACK procedure(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST)
      return HTTRANSPARENT;
    if (m == WM_ERASEBKGND)
      return 1;
    if (m == WM_MOUSEACTIVATE)
      return MA_NOACTIVATE;
    if (m == WM_NCDESTROY)
      if (auto owner = reinterpret_cast<HWND>(GetWindowLongPtrW(h, GWLP_USERDATA)))
        PostMessageW(owner, Lost, reinterpret_cast<WPARAM>(h), 0);
    return DefWindowProcW(h, m, w, l);
  }
};
} // namespace action75
