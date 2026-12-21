#pragma once
#include "PreviewMirror.h"

// Two real message queues exercise the preview protocol without generating
// desktop input. The child acts as the private offscreen renderer.
namespace mirror_test {
using action75::PreviewMirror;
inline HWND endpoint(HWND parent) {
    return CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0,
                            parent, nullptr, GetModuleHandleW(nullptr), nullptr);
}
inline MSG receive(HWND h, UINT id) {
    MSG message{};
    const auto deadline = GetTickCount64() + 5000;
    while (!PeekMessageW(&message, h, id, id, PM_REMOVE)) {
        if (GetTickCount64() >= deadline) throw std::runtime_error("Missing preview gesture");
        Sleep(5);
    }
    return message;
}
inline std::wstring root(DWORD pid) { return L"Action75Test-" + std::to_wstring(pid); }
inline int child(DWORD pid) {
    HWND h = endpoint(HWND_MESSAGE);
    if (!h) return 1;
    PreviewMirror view;
    view.follow(h, pid, root(pid), "sample");
    const auto down = receive(h, PreviewMirror::Gesture);
    const auto up = receive(h, PreviewMirror::Gesture);
    const auto reset = receive(h, PreviewMirror::Gesture);
    view.detach(h);
    DestroyWindow(h);
    return down.wParam == MAKEWPARAM(4, 1) && LOWORD(down.lParam) == 16384 &&
           HIWORD(down.lParam) == 49151 && up.wParam == MAKEWPARAM(4, 0) &&
           up.lParam == down.lParam && reset.wParam == PreviewMirror::Reset ? 0 : 2;
}
inline void run() {
    HWND host = endpoint(nullptr);
    const auto name = root(GetCurrentProcessId());
    if (!host || !SetPropW(host, (name + L"-PlayerWindow").c_str(), ULongToHandle(1)))
        throw std::runtime_error("Cannot register test player");
    std::wstring exe(32768, 0);
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    auto cmd = L"\"" + exe + L"\" --mirror-test " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi))
        throw std::runtime_error("Cannot launch test preview");
    CloseHandle(pi.hThread);
    auto target = reinterpret_cast<HWND>(receive(host, PreviewMirror::Attach).wParam);
    PreviewMirror source;
    source.attach(target, name + L"-unrelated", "sample");
    source.reset();
    source.attach(target, name, "sample");
    source.key({"KeyB", 5, true, .1f, .2f}, "other-pack");
    source.key({"KeyA", 4, true, .25f, .75f}, "sample");
    source.key({"KeyA", 4, false, .25f, .75f}, "sample");
    source.reset();
    DWORD result = 1;
    WaitForSingleObject(pi.hProcess, 6500);
    GetExitCodeProcess(pi.hProcess, &result);
    CloseHandle(pi.hProcess);
    DestroyWindow(host);
    if (result) throw std::runtime_error("Preview event or isolation mismatch");
    source.reset(); // stale destination must be harmless
}
} // namespace mirror_test
