#pragma once
#include "DesktopWindowOrder.h"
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
  using Mode = desktop_order::Mode;

public:
  static constexpr UINT Lost = WM_APP + 54, Refresh = WM_APP + 55;
  ~DesktopWallpaperLayer() { reset(); }
  HWND get() const { return window_; }
  const char *mode() const { return desktop_order::name(ownSurface() ? mode_ : Mode::None); }
  bool accessBlocked() const { return accessBlocked_; }
  bool bindingFailed() const { return bindFailed_; }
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
    if (fallback() ? !popupFits({window_, parent_, owner_, wanted})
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
           " iconic=" + std::to_string(own && IsIconic(window_)) + " mode=" + mode() +
           windowDetails_;
  }
  const std::string &diagnostic() const { return diagnostic_; }
  template <class Bind>
  bool place(HWND controller, const RECT &wanted, HWND progman, bool requestLayer,
             std::string &error, Bind bind, bool testInvalidSibling = false,
             bool testAccessDenied = false, bool testAllAnchorsDenied = false) {
    refreshPosted_ = false;
    accessBlocked_ = false;
    bindFailed_ = false;
    windowDetails_.clear();
    diagnostic_.clear();
    const bool deny = !requestLayer && (testAccessDenied || testAllAnchorsDenied);
    if (testDenied_ != deny)
      retryChildAt_ = 0;
    testDenied_ = deny;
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
      if (deny) {
        failed(childError, "CreateWindowExW.child", ERROR_ACCESS_DENIED);
      } else if (attach(controller, layer, wanted, bounds, parentBounds, false, childError, bind,
                        testInvalidSibling && !requestLayer, false, false)) {
        retryChildAt_ = 0;
        retryDelay_ = 5000;
        return true;
      }
      diagnostic_ = childError.empty() ? "bind.child" : childError;
      describeAccess(controller, layer.parent, wanted);
      if (layer.after && childError.find("SetWindowPos.child") != std::string::npos)
        windowDetails_ += " childAnchor=" + desktop_order::describe(layer.after, wanted);
      retryReason_ = diagnostic_;
      retryChildAt_ = GetTickCount64() + retryDelay_;
      retryDelay_ = retryDelay_ < 15000 ? retryDelay_ * 2 : 30000;
    }
    if (!usableShellWindow(layer.parent)) {
      diagnostic_ += " popup=shell-unavailable";
      return failed(error, "shell-unavailable", ERROR_INVALID_WINDOW_HANDLE);
    }
    if (!attach(controller, layer, wanted, wanted, parentBounds, true, error, bind,
                testInvalidSibling && !requestLayer, deny, deny && testAllAnchorsDenied)) {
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
  // Only the shell's own secondary taskbar can carve out an edge. SubtractRect
  // returns a bounding box, so recheck the remaining rectangle against *all*
  // intervening windows. A floating or full-screen obstruction must still yield.
  static bool popupArea(const desktop_order::Popup &popup, RECT &area, HWND *obstruction = nullptr) {
    const auto &[target, shell, controller, wanted] = popup;
    area = wanted;
    HWND blocked = nullptr;
    if (desktop_order::safe(target, shell, controller, wanted, &blocked))
      return true;
    if (obstruction)
      *obstruction = blocked;
    RECT bar{};
    if (!blocked || !shellClass(blocked, L"Shell_SecondaryTrayWnd") ||
        shellWindowPid(blocked) != shellWindowPid(shell) || !GetWindowRect(blocked, &bar) ||
        !SubtractRect(&area, &wanted, &bar) || EqualRect(&area, &wanted))
      return false;
    return desktop_order::safe(target, shell, controller, area);
  }

  // Keep the composition target at its native resolution and origin. Clip
  // only our popup, so that keyboard calibration and the other displays stay put.
  struct PopupRegion {
    RECT local{};
    bool clipped = false;
  };
  static bool popupRegion(const desktop_order::Popup &popup, PopupRegion &region) {
    if (!popupArea(popup, region.local))
      return false;
    region.clipped = !EqualRect(&region.local, &popup.wanted);
    return OffsetRect(&region.local, -popup.wanted.left, -popup.wanted.top) != FALSE;
  }
  bool regionMatches(const PopupRegion &region) const {
    if (!region.clipped)
      return !clipped_;
    RECT actual{};
    return clipped_ && GetWindowRgnBox(window_, &actual) == SIMPLEREGION && EqualRect(&actual, &region.local);
  }
  bool popupFits(const desktop_order::Popup &popup) const {
    PopupRegion region;
    return popupRegion(popup, region) && regionMatches(region);
  }

  bool fitPopup() {
    const desktop_order::Popup popup{window_, parent_, owner_, wanted_};
    PopupRegion wanted;
    if (!popupRegion(popup, wanted))
      return false;
    if (regionMatches(wanted))
      return true;
    const auto region = wanted.clipped ? CreateRectRgnIndirect(&wanted.local) : nullptr;
    if (wanted.clipped && !region)
      return false;
    // Windows takes ownership of the region only on success.
    if (!SetWindowRgn(window_, region, TRUE)) {
      if (region)
        DeleteObject(region);
      return false;
    }
    clipped_ = wanted.clipped;
    return popupFits(popup);
  }

  void describeAccess(HWND controller, HWND shell, const RECT &wanted) {
    if (windowDetails_.empty())
      windowDetails_ = " controller=" + desktop_order::describe(controller, wanted) +
                       " desktop=" + desktop_order::describe(shell, wanted);
  }

  bool positionPopup(const desktop_order::Popup &popup, bool moved, bool invalidSibling, bool deny,
                     bool denyAll, Mode &mode, std::string &error) {
    using namespace desktop_order;
    const auto &[target, shell, controller, wanted] = popup;
    // Avoid touching an existing safe window on unrelated shell activity.
    if (target == window_ && !moved && safe(target, shell, controller, wanted)) {
      mode = mode_;
      return true;
    }
    HWND first = nullptr, last = nullptr;
    DWORD code = ERROR_RETRY;
    for (int attempt = 0; attempt != 2; ++attempt) {
      last = GetWindow(shell, GW_HWNDPREV);
      if (!attempt)
        first = last;
      if (deny)
        code = ERROR_ACCESS_DENIED;
      else if (invalidSibling && !attempt)
        code = ERROR_INVALID_WINDOW_HANDLE;
      else {
        const bool keep = last == target || !last || !ordinary(last);
        code = popup.position(keep ? nullptr : last, keep);
        if (code == ERROR_SUCCESS) {
          if (GetWindow(shell, GW_HWNDPREV) == target && safe(target, shell, controller, wanted)) {
            mode = Mode::Popup;
            return true;
          }
          code = ERROR_RETRY;
        }
      }
      if (!attempt) {
        // Keep the deduplication key stable when a valid popup needs no
        // repositioning during a periodic retry of its original child route.
        describeAccess(controller, shell, wanted);
        windowDetails_ += " retry-order=" + issue("SetWindowPos.popup", code);
      }
    }
    windowDetails_ += " anchor=" + desktop_order::describe(first, wanted) +
                      " sameAnchor=" + std::to_string(first == last);
    if (first != last)
      windowDetails_ += " retryAnchor=" + desktop_order::describe(last, wanted);
    if (!usableShellWindow(shell))
      return failed(error, "SetWindowPos.popup", code);
    if (popup.regional(denyAll)) {
      mode = Mode::Regional;
      return true;
    }
    // Do not guess the position of the desktop with HWND_BOTTOM. Use
    // the existing position only after proving it safe on this monitor.
    HWND obstruction = nullptr;
    RECT area{};
    if (popupArea(popup, area, &obstruction)) {
      code = popup.position(nullptr, true);
      if (code == ERROR_SUCCESS && popupArea(popup, area, &obstruction)) {
        mode = Mode::Independent;
        return true;
      }
      if (code == ERROR_SUCCESS)
        code = ERROR_RETRY;
    }
    if (obstruction)
      windowDetails_ += " obstruction=" + desktop_order::describe(obstruction, wanted);
    // If the child already failed to bind its composition target, this is
    // not just an access problem. Keep the original transaction rollback.
    accessBlocked_ = !bindFailed_ && (code == ERROR_ACCESS_DENIED || obstruction);
    return failed(error, "SetWindowPos.popup", code);
  }

  template <class Bind>
  bool attach(HWND controller, ShellLayer layer, const RECT &wanted, const RECT &bounds,
              const RECT &parentBounds, bool popup, std::string &error, Bind &bind,
              bool testInvalidSibling, bool deny, bool denyAll) {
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
    // Restoring can change z-order even when the original bounds are retained.
    const bool restoring = !replace && IsIconic(target) && (GetWindowLongPtrW(target, GWL_STYLE) & WS_VISIBLE);
    if (restoring)
      ShowWindow(target, SW_SHOWNOACTIVATE);
    RECT screen{};
    const bool moved = !GetWindowRect(target, &screen) || !EqualRect(&screen, &wanted);
    Mode mode = Mode::Child;
    if (popup) {
      if (!positionPopup({target, layer.parent, controller, wanted}, moved || restoring, testInvalidSibling,
                         deny, denyAll, mode, error)) {
        if (replace)
          DestroyWindow(target);
        return false;
      }
    } else if (testInvalidSibling || moved || GetWindow(target, GW_HWNDPREV) != layer.after) {
      const auto after =
          testInvalidSibling ? reinterpret_cast<HWND>(static_cast<INT_PTR>(-42)) : layer.after;
      const auto ok =
          SetWindowPos(target, after, bounds.left, bounds.top, bounds.right - bounds.left,
                       bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      if (!ok || GetWindow(target, GW_HWNDPREV) != layer.after) {
        const DWORD code = ok ? ERROR_RETRY : GetLastError();
        if (replace)
          DestroyWindow(target);
        return failed(error, "SetWindowPos.child", code);
      }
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
      bindFailed_ = true;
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
          SetWinEventHook(EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER, nullptr, shellReordered, 0, 0,
                          WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      if (popup) {
        changesHook_ =
            SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, shellReordered, 0, 0,
                            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        locationHook_ =
            SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
                            shellReordered, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      }
    }
    mode_ = mode;
    wanted_ = wanted;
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
    // A new application can enter the output between selection, binding
    // and showing. Recheck both sides of SWP_SHOWWINDOW.
    const auto blocked = [&]() {
      if (!visible || !fallback() || fitPopup())
        return false;
      if (IsWindowVisible(window_))
        ShowWindow(window_, SW_HIDE);
      if (failure)
        *failure = "unsafe-popup-order";
      accessBlocked_ = true;
      return true;
    };
    if (blocked())
      return false;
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
    return !blocked();
  }
  void reset() {
    if (changesHook_)
      UnhookWinEvent(changesHook_);
    if (locationHook_)
      UnhookWinEvent(locationHook_);
    changesHook_ = locationHook_ = nullptr;
    refreshPosted_ = false;
    mode_ = Mode::None;
    clipped_ = false;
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
  Mode mode_ = Mode::None;
  bool clipped_ = false;
  bool accessBlocked_ = false, bindFailed_ = false, refreshPosted_ = false, testDenied_ = false;
  RECT wanted_{};
  std::string windowDetails_;
  RECT parentBounds_{};
  HWND window_ = nullptr, owner_ = nullptr, parent_ = nullptr, after_ = nullptr;
  HWINEVENTHOOK reorderHook_ = nullptr, destroyHook_ = nullptr;
  HWINEVENTHOOK changesHook_ = nullptr, locationHook_ = nullptr;
  inline static DesktopWallpaperLayer *listener_ = nullptr; // One output window per player.
  static void CALLBACK shellReordered(HWINEVENTHOOK hook, DWORD, HWND window, LONG object, LONG,
                                      DWORD, DWORD) {
    auto *self = listener_;
    if (!self || self->refreshPosted_ || !window ||
        (object != OBJID_WINDOW && object != OBJID_CLIENT))
      return;
    const bool shell = (self->reorderHook_ == hook || self->destroyHook_ == hook) &&
                       (window == self->parent_ || GetParent(window) == self->parent_);
    if (!shell) {
      if ((hook != self->changesHook_ && hook != self->locationHook_ &&
           hook != self->reorderHook_) ||
          self->mode_ == Mode::Child || self->mode_ == Mode::None ||
          (hook != self->reorderHook_ &&
           (object != OBJID_WINDOW || GetAncestor(window, GA_ROOT) != window)))
        return;
      // Ignore unrelated desktop activity. The maintenance timer is a
      // safety net if hooks are unavailable or our surface is hidden.
      if (!IsWindowVisible(self->window_) ||
          self->popupFits({self->window_, self->parent_, self->owner_, self->wanted_}))
        return;
    }
    self->refreshPosted_ = PostMessageW(self->owner_, Refresh, 0, 0) != FALSE;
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
