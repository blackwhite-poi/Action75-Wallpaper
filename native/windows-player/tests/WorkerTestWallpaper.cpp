#include "Action75Wallpaper.h"
#include "Action75Wallpaper12.h"
#include <string>
#include <filesystem>
struct State {
  A75Create host;
  bool keyed = false;
  bool hang = false;
  bool exitEarly = false;
  bool slowOnKey = false, stallOnKey = false, slowFrame = false;
  bool slowHit = false, stallHit = false;
  bool slowSettings = false, stallSettings = false;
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
  const std::filesystem::path root(args->pack_dir);
  state->slowOnKey = std::filesystem::exists(root / L"legacy-short-render");
  state->stallOnKey = std::filesystem::exists(root / L"legacy-stall-render");
  state->slowHit = std::filesystem::exists(root / L"legacy-slow-hit");
  state->stallHit = std::filesystem::exists(root / L"legacy-stall-hit");
  state->slowSettings = std::filesystem::exists(root / L"legacy-slow-settings");
  state->stallSettings = std::filesystem::exists(root / L"legacy-stall-settings");
  if (state->slowSettings || state->stallSettings)
    state->keyed = std::string(args->settings_json).find("\"gain\":2") != std::string::npos;
  return state;
}
static void __cdecl event(void *p, const A75Event *e) {
  auto s = static_cast<State *>(p);
  if (e->type == A75_SETTINGS && (s->slowSettings || s->stallSettings)) {
    Sleep(s->stallSettings ? 30000 : 210);
    s->keyed = std::string(e->settings_json).find("\"gain\":2") != std::string::npos;
  }
  if (e->type == A75_SETTINGS && std::string(e->settings_json) == "{\"exit\":true}")
    ExitProcess(83);
  if (e->type == A75_KEY_DOWN) {
    if (s->slowSettings && std::string(e->code) == "KeyCheck" && !s->keyed)
      ExitProcess(85); // Deferred key must observe the preceding Settings callback.
    s->keyed = true;
    if (s->slowOnKey || s->stallOnKey)
      s->slowFrame = true;
    else if (!s->slowHit && !s->stallHit && !s->slowSettings && !s->stallSettings) {
      if (std::string(e->code) == "PatchParity") {
        s->host.commit_settings(s->host.host, R"({"z":1,"a":{"old":true},"dup":1,"dup":2})");
        s->host.commit_settings(s->host.host, R"({"a":{"new":true},"z":null})");
        s->host.commit_settings(s->host.host, "[1,2]");
        s->host.commit_settings(s->host.host, "{");
        // With whitespace the canonical result would fit, but the raw
        // callback itself is over the 16 KiB + NUL protocol limit.
        const auto oversized = std::string(16 * 1024 + 1, ' ') + R"({"rejected":true})";
        s->host.commit_settings(s->host.host, oversized.c_str());
      } else {
        s->host.commit_settings(s->host.host, "{\"seen\":true}");
      }
    }
  }
  if ((s->slowOnKey || s->stallOnKey || s->slowHit || s->stallHit) &&
      (e->type == A75_KEY_UP || e->type == A75_INPUT_RESET))
    s->keyed = false;
}
static int32_t __cdecl render(void *p, const A75Frame *f) {
  auto s = static_cast<State *>(p);
  if (s->hang)
    Sleep(30000);
  if (s->slowFrame) {
    s->slowFrame = false;
    Sleep(s->stallOnKey ? 30000 : 400);
  }
  if (s->exitEarly)
    ExitProcess(83);
  const float rgba[] = {s->keyed ? 1.f : 0.f, 0.5f, 0.f, 1.f};
  s->host.context->ClearRenderTargetView(f->target, rgba);
  return 70;
}
static void __cdecl destroy(void *p) { delete static_cast<State *>(p); }
static int32_t __cdecl hit(void *p, float x, float, uint32_t, uint32_t) {
  auto s = static_cast<State *>(p);
  if (x < 0.3f && (s->slowHit || s->stallHit))
    Sleep(s->stallHit ? 30000 : 180);
  return x < 0.5f;
}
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
  bool checkOrder;
  bool slowEvent;
  bool shortRender;
  bool timeoutEvent;
  bool slowHit;
  bool translucent;
  void *host;
  void (__cdecl *commitSettings)(void *, const char *);
  bool slowFrame = false, needsRelease = false;
  bool slowKeyed = false;
  float slowKeyX = 0.5f, slowKeyY = 0.5f;
  std::string callbacks;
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
                     std::filesystem::exists(root / L"delayed"),
                     std::filesystem::exists(root / L"event-order"),
                     std::filesystem::exists(root / L"slow-event"),
                     std::filesystem::exists(root / L"short-render"),
                     std::filesystem::exists(root / L"event-timeout"),
                     std::filesystem::exists(root / L"slow-hit12"),
                     std::filesystem::exists(root / L"translucent-frame"),
                     args->host, args->commit_settings};
}
int32_t __cdecl render12(void *state, const A75Frame12 *frame) {
  auto &fixture = *static_cast<State12 *>(state);
  if (fixture.failFirstFrame)
    return -2;
  if (fixture.hangRender)
    Sleep(30000);
  if (fixture.slowFrame) {
    fixture.slowFrame = false;
    Sleep(fixture.shortRender ? 180 : 2300);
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
  if (fixture.translucent) Sleep(100); // Exercise discard while the host is waiting for a reply.
  // Use exact RGBA8 code points: 0.5 falls between 127 and 128 and
  // different adapters round this tie differently during a clear.
  const float translucent[]{64.f / 255.f, 32.f / 255.f, 0.f, 128.f / 255.f};
  frame->commands->ClearRenderTargetView(frame->rtv, fixture.translucent ? translucent : color, 0, nullptr);
  if (fixture.slowKeyed) {
    const auto x = static_cast<LONG>(fixture.slowKeyX * frame->width);
    const auto y = static_cast<LONG>(fixture.slowKeyY * frame->height);
    const D3D12_RECT key{x - 6, y - 6, x + 6, y + 6};
    const float keyColor[]{1.0f, 0.0f, 0.0f, 1.0f};
    frame->commands->ClearRenderTargetView(frame->rtv, keyColor, 1, &key);
  }
  return fixture.delayed ? 1000 : 70;
}
} // namespace

#pragma comment(linker, "/export:Action75GetWallpaper12")
extern "C" const A75Wallpaper12 *__cdecl Action75GetWallpaper12(uint32_t abi) {
  static const auto api = action75::withInitTrace12({
      sizeof(A75Wallpaper12), ACTION75_WALLPAPER_ABI12, create12,
      [](void *state, const A75Event *event) {
        auto &fixture = *static_cast<State12 *>(state);
        if (fixture.timeoutEvent && event->type == A75_KEY_DOWN) {
          Sleep(30000);
          fixture.commitSettings(fixture.host, R"({"gain":2})");
        }
        if (fixture.slowEvent && event->type == A75_KEY_DOWN) {
          Sleep(180);
          fixture.slowKeyed = true;
          fixture.slowKeyX = event->x;
          fixture.slowKeyY = event->y;
          fixture.commitSettings(fixture.host, R"({"gain":2})");
        }
        if (fixture.shortRender && event->type == A75_KEY_DOWN) {
          fixture.slowFrame = true;
          fixture.slowKeyed = true;
          fixture.slowKeyX = event->x;
          fixture.slowKeyY = event->y;
        }
        if ((fixture.slowEvent || fixture.shortRender) && (event->type == A75_KEY_UP || event->type == A75_INPUT_RESET))
          fixture.slowKeyed = false;
        if (fixture.checkOrder) {
          // Force separate input drains after the frame reply. A pipe retry
          // must not deliver settings between reset, resume and pause.
          if (event->type == A75_INPUT_RESET || event->type == A75_RESUME)
            Sleep(80);
          if (event->type == A75_POINTER_UP) {
            if (fixture.callbacks != event->code)
              ExitProcess(84);
            fixture.callbacks.clear();
            return;
          }
          if (!fixture.callbacks.empty())
            fixture.callbacks += ' ';
          switch (event->type) {
          case A75_KEY_DOWN: fixture.callbacks += "down"; break;
          case A75_KEY_UP:
            fixture.callbacks += "up";
            if (std::string(event->code) == "KeyP")
              fixture.commitSettings(fixture.host, R"({"gain":1})");
            break;
          case A75_INPUT_RESET: fixture.callbacks += "reset"; break;
          case A75_PAUSE: fixture.callbacks += "pause"; break;
          case A75_RESUME: fixture.callbacks += "resume"; break;
          case A75_SETTINGS: fixture.callbacks += "settings"; break;
          default: fixture.callbacks += "unexpected"; break;
          }
        }
        if (fixture.lazyOnKey && event->type == A75_KEY_DOWN)
          fixture.slowFrame = fixture.needsRelease = true;
        if (event->type == A75_KEY_UP || event->type == A75_INPUT_RESET)
          fixture.needsRelease = false;
        if (event->type == A75_KEY_DOWN && static_cast<State12 *>(state)->hangOnKey)
          static_cast<State12 *>(state)->hangRender = true;
        if (event->type == A75_KEY_DOWN && static_cast<State12 *>(state)->exitOnKey)
          ExitProcess(83);
      }, render12,
      [](void *state) { delete static_cast<State12 *>(state); },
      [](void *state, float x, float, uint32_t, uint32_t) -> int32_t {
        const auto &fixture = *static_cast<State12 *>(state);
        if (fixture.slowHit && x < .3f)
          Sleep(180);
        return fixture.slowHit && x < .5f;
      }});
  return abi == ACTION75_WALLPAPER_ABI12 ? &api.api : nullptr;
}
