#include <windows.h>
#include <cwchar>
#include <string_view>

// Minimal Explorer hierarchy for the player integration test. Never run on an interactive desktop.
namespace {
INT_PTR iconReplacements = 0;

// A shell can invalidate the insertion sibling synchronously, before
// CreateWindowExW returns to the player. Reproduce this with real notifications.
LRESULT CALLBACK rebuildingDesktop(HWND desktop, UINT message, WPARAM w, LPARAM l) {
  if (message == WM_PARENTNOTIFY && LOWORD(w) == WM_CREATE) {
    wchar_t name[64]{};
    GetClassNameW(reinterpret_cast<HWND>(l), name, 64);
    if (std::wstring_view(name) == L"Action75DesktopSurface") {
      auto icons = FindWindowExW(desktop, nullptr, L"SHELLDLL_DefView", nullptr);
      if (icons && DestroyWindow(icons)) {
        icons = CreateWindowExW(WS_EX_NOACTIVATE, L"SHELLDLL_DefView", L"icons",
                                WS_CHILD | WS_VISIBLE, 0, 0, 3200, 1800, desktop, nullptr,
                                GetModuleHandleW(nullptr), nullptr);
        if (icons && SetWindowPos(icons, HWND_TOP, 0, 0, 0, 0,
                                  SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE))
          SetPropW(desktop, L"Action75IconReplacements",
                   reinterpret_cast<HANDLE>(++iconReplacements));
      }
    }
  }
  return DefWindowProcW(desktop, message, w, l);
}
} // namespace

int wmain(int argc, wchar_t **argv) {
  wchar_t name[128]{};
  if (argc != 2 ||
      !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, name,
                                 sizeof(name), nullptr) ||
      std::wstring_view(name).find(L"Action75MemQA-") != 0)
    return 1;
  const auto mode = std::wstring_view(argv[1]);
  SetProcessDpiAwarenessContext(mode == L"unaware" ? DPI_AWARENESS_CONTEXT_UNAWARE :
                                mode == L"system-aware" ? DPI_AWARENESS_CONTEXT_SYSTEM_AWARE :
                                DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (mode == L"foreign") {
    const auto progman = FindWindowW(L"Progman", nullptr);
    if (!progman)
      return 4;
    const auto icons = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    const auto folder = FindWindowW(L"WorkerW", L"folder");
    const auto host = icons ? progman : FindWindowExW(nullptr, folder, L"WorkerW", L"background");
    if (!host)
      return 5;
    const auto overlay =
        CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"changed wallpaper", WS_CHILD | WS_VISIBLE, 0,
                        0, 800, 450, host, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!overlay || !SetWindowPos(overlay, icons ? icons : HWND_TOP, 0, 0, 0, 0,
                                  SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE))
      return 6;
    if (!SetPropW(overlay, L"Action75ReorderComplete", reinterpret_cast<HANDLE>(1)))
      return 7;
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
      DispatchMessageW(&msg);
    return 0;
  }
  auto instance = GetModuleHandleW(nullptr);
  for (auto cls : {L"Progman", L"WorkerW", L"SHELLDLL_DefView", L"Shell_TrayWnd",
                   L"Shell_SecondaryTrayWnd"}) {
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpszClassName = cls;
    wc.lpfnWndProc = mode == L"race" && std::wstring_view(cls) == L"Progman"
                         ? rebuildingDesktop : DefWindowProcW;
    if (!RegisterClassW(&wc))
      return 2;
  }
  const bool extraWorker = mode == L"hidden-worker" || mode == L"clipped-worker";
  const bool modern = mode != L"classic" && !extraWorker;
  auto window = [&](const wchar_t *cls, const wchar_t *title, HWND parent) {
    return CreateWindowExW(WS_EX_NOACTIVATE, cls, title,
                           (parent ? WS_CHILD : WS_POPUP) | WS_VISIBLE, parent ? 0 : -100,
                           parent ? 0 : -50, 3200, 1800, parent, nullptr, instance, nullptr);
  };
  HWND progman = window(L"Progman", L"fixture", nullptr);
  HWND backdrop = window(L"WorkerW", L"background", modern ? progman : nullptr);
  HWND folder = modern ? progman : window(L"WorkerW", L"folder", nullptr);
  HWND icons = window(L"SHELLDLL_DefView", L"icons", folder);
  auto bar = [&](const wchar_t *cls, const wchar_t *title, int x) {
    return CreateWindowExW(WS_EX_NOACTIVATE, cls, title, WS_POPUP | WS_VISIBLE,
                           x, 330, 640, 30, nullptr, nullptr, instance, nullptr);
  };
  const auto primary = bar(L"Shell_TrayWnd", L"primary bar", -700);
  const auto selected = bar(L"Shell_SecondaryTrayWnd", L"keyboard bar", 0);
  const auto other = bar(L"Shell_SecondaryTrayWnd", L"other secondary bar", 800);
  if (!progman || !backdrop || !folder || !icons || !primary || !selected || !other ||
      !SetWindowPos(modern ? icons : folder, HWND_TOP, 0, 0, 0, 0,
                    SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE))
    return 3;
  if (extraWorker) {
    // Insert an unusable first match ahead of the real, full-size wallpaper.
    auto stale = window(L"WorkerW", L"stale", nullptr);
    if (!stale || !SetWindowPos(stale, folder, -100, -50, mode == L"hidden-worker" ? 3200 : 320,
                                1800, SWP_NOACTIVATE | (mode == L"hidden-worker" ? SWP_HIDEWINDOW : 0)))
      return 8;
  }
  if (mode == L"race") {
    // Positive control: an ordinary child must synchronously replace the icons.
    WNDCLASSW probe{};
    probe.hInstance = instance;
    probe.lpszClassName = L"Action75DesktopSurface";
    probe.lpfnWndProc = DefWindowProcW;
    if (!RegisterClassW(&probe))
      return 9;
    const auto child = window(probe.lpszClassName, L"notification probe", progman);
    if (!child || !DestroyWindow(child) || iconReplacements != 1)
      return 10;
  }
  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    DispatchMessageW(&msg);
  return 0;
}
