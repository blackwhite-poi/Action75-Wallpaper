#include "NativePluginWorker12.h"
#include "NativeBuiltinWorkerHub.h"
#include "NativeSceneLoop.h"
#include "LoadMemory.h"
#include "OfficialWorkerToken.h"
#include "WallpaperTrust.h"
#include <memory>
#include <shellapi.h>
#include <dxgi1_4.h>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include "SettingsPatchMerge.h"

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

struct Instance {
  HMODULE library = nullptr;
  const A75Wallpaper *api = nullptr;
  const A75Wallpaper12 *api12 = nullptr;
  std::unique_ptr<WorkerTarget12> target12;
  ComPtr<IDXGIAdapter3> memoryAdapter;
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
    if (!msg || !patch)
      return;
    const auto length = strnlen_s(patch, sizeof(msg->patch));
    if (length >= sizeof(msg->patch))
      return;
    mergeSettingsPatch(msg->patch, std::string_view(patch, length));
  }
  HRESULT start(const fs::path &dll, const fs::path &pack, HANDLE texture, HANDLE fence, Mailbox &msg, bool builtin = false,
                BuiltinDevice12 *sharedDevice = nullptr,
                const action75::VerifiedExecutablePack *authorized = nullptr, bool officialOrdinary = false) {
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
    action75::VerifiedExecutablePack beforeLoad;
    if (authorized) {
      // Re-enumerate immediately before loading: a new file added since
      // startup must not be silently resolved as a pack-local dependency.
      // Private owner-only staging and retained file leases prevent the
      // confined author from modifying it. An already-running same-user
      // arbitrary process is outside the ordinary-mode threat boundary.
      beforeLoad = action75::inspectExecutablePack(pack, fs::u8path(authorized->moduleName()));
      if (!beforeLoad || beforeLoad.digest() != authorized->digest() ||
          beforeLoad.moduleDigest() != authorized->moduleDigest() ||
          (builtin && !beforeLoad.isBuiltin()) ||
          (officialOrdinary && (!beforeLoad.isOfficial() || beforeLoad.isBuiltin())))
        return E_ACCESSDENIED;
    } else if (builtin || officialOrdinary) {
      return E_ACCESSDENIED;
    }
    // Release-authorized official modules have only System32/API-set static
    // imports; only four reviewed Atlas packs are device-reuse eligible.
    // Do not resolve a new DLL from their pack/stage directory.
    // Explicitly authorized external DLLs retain pack-local dependency support.
    library = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32 |
                             ((builtin || officialOrdinary) ? 0 : LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR));
    if (!library)
      return HRESULT_FROM_WIN32(GetLastError());
    tracePhase(msg, WorkerPhase::ResolvePluginApi);
    if (fence && msg.abi == ACTION75_WALLPAPER_ABI12) {
      auto get = reinterpret_cast<A75GetWallpaper12>(GetProcAddress(library, "Action75GetWallpaper12"));
      if (!get)
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
      api12 = get(ACTION75_WALLPAPER_ABI12);
      if (!api12 || api12->size < offsetof(A75Wallpaper12, hit_test) ||
          api12->abi != ACTION75_WALLPAPER_ABI12 || !api12->create || !api12->on_event ||
          !api12->render || !api12->destroy)
        return E_NOINTERFACE;
      target12 = std::make_unique<WorkerTarget12>();
      if (builtin) adapter.As(&memoryAdapter);
      if (FAILED(hr = target12->initialize(adapter.Get(), texture, fence, width,
                                            height, msg, sharedDevice)))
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
    if (state)
      action75::releaseLoadScratch();
    msg.hit = hitTest ? 1 : -1;
    return state ? S_OK : E_FAIL;
  }
  void sampleBuiltinMemory(Mailbox &msg) noexcept {
    msg.builtinMemorySampleReady = 0;
    if (!memoryAdapter) return;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
    if (SUCCEEDED(memoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
        SUCCEEDED(memoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal))) {
      msg.builtinWorkerLocalBytes = local.CurrentUsage;
      msg.builtinWorkerNonLocalBytes = nonLocal.CurrentUsage;
      msg.builtinWorkerBudget = local.Budget;
      msg.builtinMemorySampleReady = 1;
    }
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
      target12->retire();
    if (state)
      destroy(state);
    if (library)
      FreeLibrary(library);
  }
};
int runScene(const fs::path &pack, const fs::path &module, HANDLE texture, HANDLE fence,
             Mailbox &msg, HANDLE request, HANDLE response, bool builtin,
             BuiltinDevice12 *sharedDevice, const action75::VerifiedExecutablePack *authorized,
             bool officialOrdinary = false) {
  tracePhase(msg, WorkerPhase::MailboxMapped);
  tracePhase(msg, WorkerPhase::ComInitialize);
  ComRuntime com;
  if (FAILED(com.result)) return 7;
  Instance plugin;
  return runSceneLoop(plugin, msg, request, response, [&](Instance &instance) {
    return instance.start(module, pack, texture, fence, msg, builtin, sharedDevice, authorized, officialOrdinary);
  }, sharedDevice != nullptr);
}
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
  if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32))
    return 2;
  int count = 0;
  auto args = CommandLineToArgvW(GetCommandLineW(), &count);
  if (!args)
    return 3;
  const bool reuse = count >= 14 && wcscmp(args[count - 5], L"--builtin-reuse") == 0;
  const int routeCount = reuse ? count - 5 : count;
  const bool ordinary = routeCount == 9 || routeCount == 10;
  const bool builtin = ordinary && wcscmp(args[routeCount - 2], L"--builtin-official") == 0;
  const bool externalOrdinary = ordinary && wcscmp(args[routeCount - 2], L"--authorized-ordinary") == 0;
  const bool officialOrdinary = ordinary && wcscmp(args[routeCount - 2], L"--official-ordinary") == 0;
  const int handleCount = ordinary ? routeCount - 2 : routeCount;
  if ((handleCount != 7 && handleCount != 8) || (ordinary && !builtin && !externalOrdinary && !officialOrdinary) || (reuse && !builtin)) {
    LocalFree(args);
    return 3;
  }
  // A route marker is never sufficient. Check the running token, Job and
  // exact staged bytes independently before loading any author code.
  if (ordinary ? (!action75::detail::processHasOrdinaryRenderToken(GetCurrentProcess()) ||
                  !action75::detail::processInRenderJob(GetCurrentProcess())) :
                 !action75::detail::processIsAppContainer(GetCurrentProcess())) {
    LocalFree(args);
    return 2;
  }
  Handle mapping(argumentHandle(args[1])), request(argumentHandle(args[2])),
      response(argumentHandle(args[3]));
  Handle texture(argumentHandle(args[4]));
  const fs::path pack(args[5]), module(args[6]);
  Handle fence(handleCount == 8 ? argumentHandle(args[7]) : nullptr);
  action75::VerifiedExecutablePack stageProof;
  if (ordinary) {
    const std::wstring digestArg(args[routeCount - 1]);
    stageProof = action75::inspectExecutablePack(pack, module);
    const auto digest = stageProof.digest();
    if (!stageProof || std::wstring(digest.begin(), digest.end()) != digestArg ||
        (builtin && !stageProof.isBuiltin()) ||
        (officialOrdinary && (!stageProof.isOfficial() || stageProof.isBuiltin()))) {
      LocalFree(args);
      return 2;
    }
  }
  if (reuse) {
    // Only exact reviewed builtin proof + ordinary token/Job reaches this
    // process-level channel. External ordinary author DLLs never see it.
    const ReuseChannels first{reinterpret_cast<uintptr_t>(std::exchange(mapping.value, nullptr)),
      reinterpret_cast<uintptr_t>(std::exchange(request.value, nullptr)),
      reinterpret_cast<uintptr_t>(std::exchange(response.value, nullptr)),
      reinterpret_cast<uintptr_t>(std::exchange(texture.value, nullptr)),
      reinterpret_cast<uintptr_t>(std::exchange(fence.value, nullptr)),
      reinterpret_cast<uintptr_t>(argumentHandle(args[count - 1]))};
    const HANDLE controlMapping = argumentHandle(args[count - 4]);
    const HANDLE controlRequest = argumentHandle(args[count - 3]);
    const HANDLE controlResponse = argumentHandle(args[count - 2]);
    LocalFree(args);
    return runBuiltinHub(std::move(stageProof), pack, module, first, controlMapping,
                         controlRequest, controlResponse,
                         [](const fs::path &pack, const fs::path &module, HANDLE texture,
                            HANDLE fence, Mailbox &msg, HANDLE request, HANDLE response,
                            bool builtin, BuiltinDevice12 *device,
                            const action75::VerifiedExecutablePack *proof) {
                           return runScene(pack,module,texture,fence,msg,request,response,builtin,device,proof);
                         });
  }
  LocalFree(args);
  auto msg = static_cast<Mailbox *>(
      MapViewOfFile(mapping.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox)));
  if (!msg) return 4;
  const int result = runScene(pack, module, texture.value, fence.value, *msg,
                              request.value, response.value, builtin, nullptr,
                              ordinary ? &stageProof : nullptr, officialOrdinary);
  UnmapViewOfFile(msg);
  return result;
}
