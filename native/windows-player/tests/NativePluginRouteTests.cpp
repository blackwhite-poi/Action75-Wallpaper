#include "NativePluginSession.h"
#include "Dx12Output.h"
#include <dcomp.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <objbase.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace action75 {
// Inspect the actual host-owned backbuffer before its first submission.
// Never attach the surface to a real display in this test.
struct Dx12OutputTestAccess {
  static UINT index(Dx12Output &output) { return output.chain_->GetCurrentBackBufferIndex(); }
  static bool premultiplied(Dx12Output &output, std::string &error) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (FAILED(output.chain_->GetDesc1(&desc)) || desc.AlphaMode != DXGI_ALPHA_MODE_PREMULTIPLIED)
      return false;
    return output.readTarget([&](UINT pitch, BYTE *pixels) {
      for (UINT y = 0; y < desc.Height; ++y) {
        for (UINT x = 0; x < desc.Width; ++x) {
          const auto *p = pixels + pitch * y + x * 4;
          if (p[0] != 64 || p[1] != 32 || p[2] != 0 || p[3] != 128) {
            error = "pixel " + std::to_string(x) + "," + std::to_string(y) + " RGBA " +
                    std::to_string(p[0]) + " " + std::to_string(p[1]) + " " +
                    std::to_string(p[2]) + " " + std::to_string(p[3]);
            return false;
          }
        }
      }
      return true;
    }, error);
  }
};
}
using action75::NativePluginSession;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
namespace {
void require(bool condition, const std::string &what) {
  if (!condition) throw std::runtime_error(what);
}
struct Handle {
  HANDLE value = nullptr;
  ~Handle() { if (value) CloseHandle(value); }
};
struct TestDirectory {
  fs::path path;
  ~TestDirectory() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
};
}
int wmain(int argc, wchar_t **argv) {
  try {
    const bool hardware = argc == 3 && std::wstring_view(argv[2]) == L"--hardware-alpha";
    require(argc == 2 || hardware, "test DLL argument");
    GUID id{};
    wchar_t text[40]{};
    require(SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, text, 40), "test GUID");
    const auto isolatedPath = fs::temp_directory_path() / (L"a75-route-" + std::wstring(text + 1, 36));
    require(fs::create_directory(isolatedPath), "test temp directory");
    TestDirectory isolated{isolatedPath};
    const auto temp = isolated.path / L"temp", pack = isolated.path / L"pack";
    require(fs::create_directory(temp) && fs::create_directory(pack) &&
            SetEnvironmentVariableW(L"TMP", temp.c_str()) && SetEnvironmentVariableW(L"TEMP", temp.c_str()) &&
            fs::equivalent(fs::temp_directory_path(), temp), "isolated worker temp");
    fs::copy_file(fs::absolute(argv[1]), pack / L"wallpaper.dll");
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "DXGI factory");
    Handle surface;
    require(SUCCEEDED(DCompositionCreateSurfaceHandle(0x0003, nullptr, &surface.value)), "test composition surface");
    NativePluginSession session;
    std::string error;
    auto clean = [&] {
      require(!session.active() && fs::is_empty(temp), "failed worker/stage not cleaned");
    };
    auto start = [&](HANDLE target, DWORD timeout = 3000, HANDLE cancel = nullptr, DWORD grace = 8000) {
      error.clear();
      return session.startComposition(desc.AdapterLuid, target, pack, L"wallpaper.dll", 32, 16,
                                      "{}", error, false, timeout, cancel, grace);
    };
    auto withMarker = [&](const char *name, auto check) {
      const auto marker = pack / name;
      require(bool(std::ofstream(marker) << "fault"), "create fault fixture");
      check();
      require(fs::remove(marker), "remove fault fixture");
      clean();
    };
    auto translucent = [&] {
      using Frame = NativePluginSession::CompositionFrame;
      using Probe = action75::Dx12OutputTestAccess;
      HRESULT present = E_FAIL;
      int32_t delay = 0;
      const auto started = session.startComposition(desc.AdapterLuid, surface.value, pack, L"wallpaper.dll", 32, 16,
                                                    "{}", error, true);
      require(started, "transparent host: " + error);
      auto output = session.compositionOutput();
      require(output && output->device(), "no host composition queue");
      const auto initial = Probe::index(*output);
      // Activation may still fail to persist settings. Attaching this surface
      // must not expose the candidate, even when the worker returned pixels.
      const bool validated = session.renderComposition(0., delay, Frame::Validate, present, error);
      require(validated && !session.renderPending() && delay == 70 && present == S_OK,
              "first frame validation: " + error);
      require(Probe::index(*output) == initial && output->present() == DXGI_ERROR_INVALID_CALL,
              "first frame was submitted or left ready for submission during validation");
      const auto poll = [&](Frame frame) {
        const auto started = GetTickCount64();
        do {
          require(session.renderComposition(1., delay, frame, present, error), "shared frame: " + error);
          require(GetTickCount64() - started < 3000, "shared frame timed out");
          if (session.renderPending()) Sleep(1);
        } while (session.renderPending());
      };
      require(session.renderComposition(1., delay, Frame::Interactive, present, error) && session.renderPending(),
              "expected an asynchronous frame");
      poll(Frame::Discard);
      require(Probe::index(*output) == initial && output->present() == DXGI_ERROR_INVALID_CALL,
              "a discarded reply reached the swap chain");
      poll(Frame::Interactive);
      require(Probe::index(*output) == initial, "worker advanced the host swap chain");
      const auto rgba = Probe::premultiplied(*output, error);
      require(rgba, "incorrect host RGBA or alpha mode: " + error);
      require(SUCCEEDED(output->present()) && Probe::index(*output) != initial,
              "host could not submit a verified translucent frame");
      require(output->present() == DXGI_ERROR_INVALID_CALL, "one copy was submitted twice");
      session.stop();
      std::cout << (hardware ? "Hardware" : "WARP") << " host-only submit, premultiplied RGBA 64 32 0 128, discard and duplicate rejection passed\n";
    };
    if (hardware) {
      unsigned tested = 0;
      for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> candidate;
        const auto hr = factory->EnumAdapters1(i, &candidate);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        require(SUCCEEDED(hr) && SUCCEEDED(candidate->GetDesc1(&desc)), "enumerate hardware adapter");
        if (desc.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE | DXGI_ADAPTER_FLAG_REMOTE)) continue;
        if (FAILED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr)))
          continue;
        std::cout << "Hardware adapter vendor=" << desc.VendorId << " device=" << desc.DeviceId
                  << " LUID=" << desc.AdapterLuid.HighPart << ":" << desc.AdapterLuid.LowPart << '\n';
        withMarker("translucent-frame", translucent);
        ++tested;
      }
      if (!tested) std::cout << "No compatible hardware DX12 adapter\n";
      return tested ? 0 : 77;
    }
    require(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetDesc1(&desc)), "private WARP adapter");
    withMarker("translucent-frame", translucent);
    // Positive control: the same device creation call runs for either output
    // route; only the expressly unsupported device merits an alternate LUID.
    withMarker("device-unsupported", [&] {
      const bool started = start(surface.value);
      require(!started && session.compositionDeviceUnsupported() &&
              session.canRetryWithOtherOutput() && !session.canRetryWithSharedOutput() &&
              error.find("last_phase=D3D12Device") != std::string::npos &&
              error.find("0x887A0004") != std::string::npos, "unsupported device: " + error);
    });
    withMarker("device-denied", [&] {
      const bool started = start(surface.value);
      require(!started && !session.canRetryWithOtherOutput() &&
              !session.compositionDeviceUnsupported() &&
              error.find("last_phase=D3D12Device") != std::string::npos &&
              error.find("0x80070005") != std::string::npos, "device denial: " + error);
    });
    withMarker("device-hang", [&] {
      const auto began = GetTickCount64();
      const bool started = start(surface.value, 2000);
      require(!started && !session.canRetryWithOtherOutput() &&
              !session.initializationTimedOutInPlugin() &&
              error.find("last_phase=D3D12Device") != std::string::npos &&
              error.find("timed out") != std::string::npos &&
              error.find("init_grace_ms") == std::string::npos &&
              GetTickCount64() - began < 5000, "device timeout: " + error);
      std::cout << "Device initialization timeout: " << GetTickCount64() - began << " ms\n";
    });
    withMarker("device-hang", [&] {
      Handle cancel{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      require(cancel.value != nullptr, "cancel event");
      std::thread trigger([&] { Sleep(1000); SetEvent(cancel.value); });
      const auto began = GetTickCount64();
      const bool started = start(surface.value, 6000, cancel.value);
      trigger.join();
      require(!started && !session.canRetryWithOtherOutput() &&
              error.find("cancelled") != std::string::npos && GetTickCount64() - began < 4000,
              "cancel device initialization: " + error);
      std::cout << "Device initialization cancellation: " << GetTickCount64() - began << " ms\n";
    });
    // A duplicable event handle is not a composition surface; the real DXGI
    // swap-chain call must decline it, and this route-specific reply alone can
    // permit the existing shared-copy path (same AppContainer constraints).
    Handle invalidSurface{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    require(invalidSurface.value != nullptr, "invalid surface fixture");
    const bool invalidStarted = start(invalidSurface.value);
    require(!invalidStarted && session.canRetryWithSharedOutput() &&
            !session.compositionDeviceUnsupported() &&
            error.find("last_phase=D3D12SwapChain") != std::string::npos, "composition surface failure: " + error);
    clean();
    // Exercise the actual fallback route in the same process/session object.
    // A new shared worker must not inherit the earlier composition retry state.
    ComPtr<ID3D12Device> shared;
    require(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&shared))),
            "host WARP device");
    error.clear();
    const bool sharedStarted = session.start12(shared.Get(), pack, L"wallpaper.dll", 32, 16, "{}", error, 3000);
    require(sharedStarted && !session.canRetryWithOtherOutput(), "shared output recovery: " + error);
    Handle frameReady{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    require(frameReady.value != nullptr, "shared frame event");
    int32_t sharedDelay = 0;
    auto handoff = [&](ID3D12Resource *, ID3D12Fence *fence, UINT64 value, std::string &) {
      return (value == 1 && SUCCEEDED(fence->SetEventOnCompletion(value, frameReady.value)) &&
          WaitForSingleObject(frameReady.value, 2000) == WAIT_OBJECT_0 &&
          fence->GetCompletedValue() == value && SUCCEEDED(fence->Signal(value + 1))) ? action75::FrameHandoff::Completed : action75::FrameHandoff::Failed;
    };
    const bool sharedRendered = session.render12(0., sharedDelay, handoff, error);
    require(sharedRendered && sharedDelay == 70, "shared fallback frame: " + error);
    session.stop();
    clean();
    // A pack's own failed first frame is not a composition-route failure.
    withMarker("no-frame", [&] {
      const bool started = start(surface.value);
      require(started, "initialize bad-frame fixture: " + error);
      HRESULT present = S_OK;
      int32_t delay = 0;
      const bool rendered = session.renderComposition(0., delay, NativePluginSession::CompositionFrame::Validate,
                                                       present, error);
      require(!rendered && !session.canRetryWithOtherOutput() &&
              error.find("last_phase=PluginRender") != std::string::npos &&
              error.find("retry_route=none") != std::string::npos, "plugin render error: " + error);
    });
    // The fully valid route still initializes and renders after every fault.
    const bool recovered = start(surface.value);
    require(recovered && !session.canRetryWithOtherOutput() && session.active(),
            "valid composition recovery: " + error);
    HRESULT present = E_FAIL;
    int32_t delay = 0;
    const bool rendered = session.renderComposition(0., delay, NativePluginSession::CompositionFrame::Validate, present, error);
    require(rendered &&
            delay == 70 && SUCCEEDED(present), "valid frame after fault: " + error);
    session.stop();
    clean();
    std::cout << "Confined worker device failure classification, timeout, cancellation and recovery passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
