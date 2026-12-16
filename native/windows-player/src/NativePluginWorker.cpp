#include "NativePluginWorker12.h"
#include <memory>
#include <shellapi.h>
#include <dxgi1_4.h>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <nlohmann/json.hpp>

using namespace action75::worker;
namespace fs = std::filesystem;

namespace {
struct ComRuntime {
  HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ~ComRuntime() {
    if (SUCCEEDED(result))
      CoUninitialize();
  }
};
HANDLE argumentHandle(const wchar_t *text) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(text, nullptr, 10)));
}
bool isConfined() {
  Handle token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value))
    return false;
  DWORD value = 0, bytes = 0;
  return GetTokenInformation(token.value, TokenIsAppContainer, &value, sizeof(value), &bytes) &&
         value;
}
struct Instance {
  HMODULE library = nullptr;
  const A75Wallpaper *api = nullptr;
  const A75Wallpaper12 *api12 = nullptr;
  std::unique_ptr<WorkerTarget12> target12;
  decltype(A75Wallpaper::on_event) onEvent = nullptr;
  decltype(A75Wallpaper::destroy) destroy = nullptr;
  decltype(A75Wallpaper::hit_test) hitTest = nullptr;
  void *state = nullptr;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11RenderTargetView> view;
  ComPtr<IDXGIKeyedMutex> mutex;
  unsigned width = 0, height = 0;
  Mailbox *eventMailbox = nullptr;
  Mailbox *initializationMailbox = nullptr;
  static void __cdecl traceInitialize(void *host, uint32_t phase, uint32_t entering) {
    auto *msg = static_cast<Instance *>(host)->initializationMailbox;
    if (!msg || phase >= A75_INIT12_PHASE_COUNT)
      return;
    auto &timing = msg->initTimings[phase];
    const auto now = diagnosticMicroseconds();
    if (entering) {
      InterlockedExchange64(&timing.started, now);
    } else if (const auto start = InterlockedExchange64(&timing.started, 0)) {
      const auto elapsed = now - start;
      InterlockedAdd64(&timing.elapsed, elapsed);
      if (elapsed > InterlockedCompareExchange64(&timing.longest, 0, 0))
        InterlockedExchange64(&timing.longest, elapsed);
      InterlockedIncrement(&timing.calls);
    }
  }
  static void __cdecl commit(void *host, const char *patch) {
    auto msg = static_cast<Instance *>(host)->eventMailbox;
    if (!msg || !patch || strnlen_s(patch, sizeof(msg->patch)) >= sizeof(msg->patch))
      return;
    try {
      auto values = nlohmann::json::parse(patch);
      if (!values.is_object())
        return;
      auto prior = msg->patch[0] ? nlohmann::json::parse(msg->patch) : nlohmann::json::object();
      prior.update(values);
      auto merged = prior.dump();
      if (merged.size() < sizeof(msg->patch))
        memcpy(msg->patch, merged.c_str(), merged.size() + 1);
    } catch (...) {
    }
  }
  HRESULT start(const fs::path &dll, const fs::path &pack, HANDLE texture, HANDLE fence, Mailbox &msg) {
    ComPtr<IDXGIFactory4> factory;
    tracePhase(msg, WorkerPhase::DxgiFactory);
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr))
      return hr;
    ComPtr<IDXGIAdapter> adapter;
    tracePhase(msg, WorkerPhase::FindAdapter);
    hr = factory->EnumAdapterByLuid(msg.adapter, IID_PPV_ARGS(&adapter));
    if (FAILED(hr))
      return hr;
    width = msg.width;
    height = msg.height;
    tracePhase(msg, WorkerPhase::LoadDll);
    library = LoadLibraryExW(dll.c_str(), nullptr,
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library)
      return HRESULT_FROM_WIN32(GetLastError());
    tracePhase(msg, WorkerPhase::ResolvePluginApi);
    if ((fence || msg.composition != CompositionMode::Off) && msg.abi == ACTION75_WALLPAPER_ABI12) {
      auto get = reinterpret_cast<A75GetWallpaper12>(GetProcAddress(library, "Action75GetWallpaper12"));
      if (!get)
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
      api12 = get(ACTION75_WALLPAPER_ABI12);
      if (!api12 || api12->size < offsetof(A75Wallpaper12, hit_test) ||
          api12->abi != ACTION75_WALLPAPER_ABI12 || !api12->create || !api12->on_event ||
          !api12->render || !api12->destroy)
        return E_NOINTERFACE;
      target12 = std::make_unique<WorkerTarget12>();
      if (FAILED(hr = target12->initialize(factory.Get(), adapter.Get(), texture, fence, width,
                                            height, msg.composition, msg)))
        return hr;
      onEvent = api12->on_event;
      destroy = api12->destroy;
      hitTest = api12->size >= sizeof(A75Wallpaper12) ? api12->hit_test : nullptr;
      A75Create12Diagnostics create{{sizeof(create), width, height, target12->device(), pack.c_str(),
                                     msg.settings, this, commit}, traceInitialize};
      if (api12->size < sizeof(A75Wallpaper12Diagnostics) ||
          reinterpret_cast<const A75Wallpaper12Diagnostics *>(api12)->create_diagnostics !=
              ACTION75_INIT_TRACE_CREATE12)
        create.create.size = sizeof(A75Create12);
      tracePhase(msg, WorkerPhase::PluginCreate);
      initializationMailbox = &msg;
      state = api12->create(&create.create);
      initializationMailbox = nullptr;
    } else if (!fence && msg.abi <= ACTION75_WALLPAPER_ABI) {
      auto get = reinterpret_cast<A75GetWallpaper>(GetProcAddress(library, "Action75GetWallpaper"));
      if (!get)
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
      api = get(ACTION75_WALLPAPER_ABI);
      if (!api || api->size < offsetof(A75Wallpaper, hit_test) ||
          api->abi != ACTION75_WALLPAPER_ABI || !api->create || !api->on_event || !api->render ||
          !api->destroy)
        return E_NOINTERFACE;
      tracePhase(msg, WorkerPhase::D3D11Device);
      hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device,
                             nullptr, &context);
      if (FAILED(hr))
        return hr;
      ComPtr<ID3D11Device1> device1;
      ComPtr<ID3D11Texture2D> surface;
      tracePhase(msg, WorkerPhase::D3D11SharedTexture);
      if (FAILED(hr = device.As(&device1)) ||
          FAILED(hr = device1->OpenSharedResource1(texture, IID_PPV_ARGS(&surface))) ||
          FAILED(hr = surface.As(&mutex)))
        return hr;
      tracePhase(msg, WorkerPhase::D3D11RenderTarget);
      if (FAILED(hr = device->CreateRenderTargetView(surface.Get(), nullptr, &view)))
        return hr;
      onEvent = api->on_event;
      destroy = api->destroy;
      hitTest = api->size >= sizeof(A75Wallpaper) ? api->hit_test : nullptr;
      A75Create create{sizeof(create), width, height, device.Get(), context.Get(),
                       pack.c_str(), msg.settings, this, commit};
      tracePhase(msg, WorkerPhase::PluginCreate);
      state = api->create(&create);
    } else {
      return E_NOINTERFACE;
    }
    msg.hit = hitTest ? 1 : -1;
    return state ? S_OK : E_FAIL;
  }
  HRESULT render(Mailbox &msg) {
    if (target12)
      return target12->render(msg, *api12, state);
    tracePhase(msg, WorkerPhase::RenderAcquire);
    HRESULT hr = mutex->AcquireSync(0, 200);
    if (hr != S_OK)
      return E_FAIL;
    A75Frame frame{sizeof(frame), width, height, msg.seconds, view.Get()};
    tracePhase(msg, WorkerPhase::PluginRender);
    msg.delay = api->render(state, &frame);
    tracePhase(msg, WorkerPhase::RenderSubmit);
    context->Flush();
    hr = mutex->ReleaseSync(1);
    return msg.delay < -1 ? E_FAIL : hr;
  }
  ~Instance() {
    if (target12)
      target12->finish();
    if (state)
      destroy(state);
    if (library)
      FreeLibrary(library);
  }
};
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
  if (!isConfined() || !SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32))
    return 2;
  int count = 0;
  auto args = CommandLineToArgvW(GetCommandLineW(), &count);
  if (!args || (count != 7 && count != 8))
    return 3;
  Handle mapping(argumentHandle(args[1])), request(argumentHandle(args[2])),
      response(argumentHandle(args[3]));
  Handle texture(argumentHandle(args[4]));
  const fs::path pack(args[5]), module(args[6]);
  Handle fence(count == 8 ? argumentHandle(args[7]) : nullptr);
  LocalFree(args);
  auto msg = static_cast<Mailbox *>(
      MapViewOfFile(mapping.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox)));
  if (!msg)
    return 4;
  tracePhase(*msg, WorkerPhase::MailboxMapped);
  tracePhase(*msg, WorkerPhase::ComInitialize);
  ComRuntime com;
  if (FAILED(com.result))
    return 7;
  Instance plugin;
  tracePhase(*msg, WorkerPhase::WaitingForRequest);
  while (true) {
    const auto removed = plugin.target12 ? plugin.target12->removalEvent() : nullptr;
    const DWORD requestIndex = removed ? 1 : 0;
    // Handle a pending device removal before dispatching another callback.
    HANDLE waits[]{removed ? removed : request.value, request.value};
    const auto wake = WaitForMultipleObjects(requestIndex + 1, waits, FALSE, INFINITE);
    if (removed && wake == WAIT_OBJECT_0) {
      if (plugin.target12->deviceLost()) {
        InterlockedExchange(&msg->compositionDeviceRemoved, 1);
        return 5;
      }
      ResetEvent(removed);
      continue;
    }
    if (wake != WAIT_OBJECT_0 + requestIndex)
      break;
    HRESULT hr = E_INVALIDARG;
    switch (msg->operation) {
    case Operation::Initialize:
      hr = plugin.start(module, pack, texture.value, fence.value, *msg);
      if (SUCCEEDED(hr)) tracePhase(*msg, WorkerPhase::InitializeReply);
      break;
    case Operation::Event: {
      if (plugin.target12 && FAILED(hr = plugin.target12->finish(msg)))
        break;
      tracePhase(*msg, WorkerPhase::PluginEvent);
      A75Event event{sizeof(event), msg->type, msg->width, msg->height,  msg->seconds,
                     msg->x,        msg->y,    msg->code,  msg->settings};
      msg->patch[0] = 0;
      plugin.eventMailbox = msg;
      plugin.onEvent(plugin.state, &event);
      plugin.eventMailbox = nullptr;
      hr = S_OK;
      break;
    }
    case Operation::Render:
      hr = plugin.render(*msg);
      if (SUCCEEDED(hr)) tracePhase(*msg, WorkerPhase::RenderReply);
      break;
    case Operation::HitTest:
      if (plugin.target12 && FAILED(hr = plugin.target12->finish(msg)))
        break;
      tracePhase(*msg, WorkerPhase::PluginHitTest);
      msg->hit = plugin.hitTest && plugin.hitTest(plugin.state, msg->x, msg->y, plugin.width, plugin.height);
      hr = S_OK;
      break;
    case Operation::Exit:
      return 0;
    }
    msg->status = hr;
    if (FAILED(hr)) {
      if (plugin.target12 && plugin.target12->removalEvent() && plugin.target12->deviceLost())
        InterlockedExchange(&msg->compositionDeviceRemoved, 1);
      std::snprintf(msg->diagnostic, sizeof(msg->diagnostic),
                    "Wallpaper worker operation %u failed (0x%08lX)",
                    static_cast<unsigned>(msg->operation), static_cast<unsigned long>(hr));
    }
    SetEvent(response.value);
    if (FAILED(hr))
      return 5;
  }
  return 6;
}
