#include "Action75Wallpaper.h"
#include "Action75Wallpaper12.h"
#include <string>
#include <filesystem>
struct State {
  A75Create host;
  bool keyed = false;
  bool hang = false;
  bool exitEarly = false;
  explicit State(const A75Create &create) : host(create) {}
};
static void *__cdecl create(const A75Create *args) {
  if (std::string(args->settings_json) == "{\"hangInitialize\":true}")
    Sleep(30000);
  // Check the actual effective token and the package's read-only ACL.
  HANDLE token = nullptr;
  DWORD ac = 0, bytes = 0;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    return nullptr;
  BOOL ok = GetTokenInformation(token, TokenIsAppContainer, &ac, sizeof(ac), &bytes);
  CloseHandle(token);
  if (!ok || !ac)
    return nullptr;
  HANDLE f = CreateFileW((std::filesystem::path(args->pack_dir) / L"deny-write").c_str(),
                         GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    CloseHandle(f);
    return nullptr;
  }
  auto state = new State(*args);
  state->hang = std::string(args->settings_json) == "{\"hang\":true}";
  state->exitEarly = std::string(args->settings_json) == "{\"exit\":true}";
  return state;
}
static void __cdecl event(void *p, const A75Event *e) {
  auto s = static_cast<State *>(p);
  if (e->type == A75_SETTINGS && std::string(e->settings_json) == "{\"exit\":true}")
    ExitProcess(83);
  if (e->type == A75_KEY_DOWN) {
    s->keyed = true;
    s->host.commit_settings(s->host.host, "{\"seen\":true}");
  }
}
static int32_t __cdecl render(void *p, const A75Frame *f) {
  auto s = static_cast<State *>(p);
  if (s->hang)
    Sleep(30000);
  if (s->exitEarly)
    ExitProcess(83);
  const float rgba[] = {s->keyed ? 1.f : 0.f, 0.5f, 0.f, 1.f};
  s->host.context->ClearRenderTargetView(f->target, rgba);
  return 70;
}
static void __cdecl destroy(void *p) { delete static_cast<State *>(p); }
static int32_t __cdecl hit(void *, float x, float, uint32_t, uint32_t) { return x < 0.5f; }
#pragma comment(linker, "/export:Action75GetWallpaper")
extern "C" const A75Wallpaper *__cdecl Action75GetWallpaper(uint32_t abi) {
  static const A75Wallpaper api{sizeof(api), ACTION75_WALLPAPER_ABI, create, event, render, destroy,
                                hit};
  return abi == ACTION75_WALLPAPER_ABI ? &api : nullptr;
}

namespace {
struct State12 {
  bool failFirstFrame;
  bool hangRender;
  bool exitOnKey;
  bool lateRender;
  ID3D12Device *removeDuringRender;
  bool hangOnKey;
  bool lazyOnKey;
  bool delayed;
  bool slowFrame = false, needsRelease = false;
};
void *__cdecl create12(const A75Create12 *args) {
  const std::filesystem::path root(args->pack_dir);
  action75::InitTrace12 trace(args);
  if (std::filesystem::exists(root / L"slow-init")) {
    action75::InitTrace12::Phase pipeline(A75_INIT12_PIPELINE);
    Sleep(6500);
  }
  if (std::filesystem::exists(root / L"slow-trial.json")) {
    action75::InitTrace12::Phase pipeline(A75_INIT12_PIPELINE);
    Sleep(16000);
  }
  if (std::filesystem::exists(root / L"hang-init") || std::filesystem::exists(root / L"hang-init.json")) {
    action75::InitTrace12::Phase wait(A75_INIT12_GPU_WAIT);
    Sleep(30000);
  }
  return new State12{std::filesystem::exists(root / L"no-frame"),
                     std::filesystem::exists(root / L"hang-render"),
                     std::filesystem::exists(root / L"exit-on-key"),
                     std::string(args->settings_json) == R"({"lateRender":true})",
                     std::string(args->settings_json) == R"({"removeDevice":true})" ? args->device : nullptr,
                     std::filesystem::exists(root / L"hang-on-key"),
                     std::filesystem::exists(root / L"lazy-on-key"),
                     std::filesystem::exists(root / L"delayed")};
}
int32_t __cdecl render12(void *state, const A75Frame12 *frame) {
  auto &fixture = *static_cast<State12 *>(state);
  if (fixture.failFirstFrame)
    return -2;
  if (fixture.hangRender)
    Sleep(30000);
  if (fixture.slowFrame) {
    fixture.slowFrame = false;
    Sleep(2300);
  } else if (fixture.needsRelease) {
    // The test sends release/reset while this worker is still asleep.
    return -2;
  }
  if (fixture.lateRender)
    Sleep(2300); // A valid reply, but later than the 2000 ms composition Present deadline.
  if (fixture.removeDuringRender) {
    ID3D12Device5 *device = nullptr;
    if (SUCCEEDED(fixture.removeDuringRender->QueryInterface(IID_PPV_ARGS(&device)))) {
      device->RemoveDevice();
      device->Release();
    }
    return -2;
  }
  const float color[]{0.25f, 0.5f, 0.75f, 1.0f};
  frame->commands->ClearRenderTargetView(frame->rtv, color, 0, nullptr);
  return fixture.delayed ? 1000 : 70;
}
} // namespace

#pragma comment(linker, "/export:Action75GetWallpaper12")
extern "C" const A75Wallpaper12 *__cdecl Action75GetWallpaper12(uint32_t abi) {
  static const auto api = action75::withInitTrace12({
      sizeof(A75Wallpaper12), ACTION75_WALLPAPER_ABI12, create12,
      [](void *state, const A75Event *event) {
        auto &fixture = *static_cast<State12 *>(state);
        if (fixture.lazyOnKey && event->type == A75_KEY_DOWN)
          fixture.slowFrame = fixture.needsRelease = true;
        if (event->type == A75_KEY_UP || event->type == A75_INPUT_RESET)
          fixture.needsRelease = false;
        if (event->type == A75_KEY_DOWN && static_cast<State12 *>(state)->hangOnKey)
          static_cast<State12 *>(state)->hangRender = true;
        if (event->type == A75_KEY_DOWN && static_cast<State12 *>(state)->exitOnKey)
          ExitProcess(83);
      }, render12,
      [](void *state) { delete static_cast<State12 *>(state); }, nullptr});
  return abi == ACTION75_WALLPAPER_ABI12 ? &api.api : nullptr;
}
