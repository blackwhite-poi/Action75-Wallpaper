#pragma once
#include <windows.h>
#include <dxgi1_2.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdint>
#include <utility>
#include "Action75Wallpaper12.h"
#include "PreviewPixels.h"

namespace action75::worker {
using Microsoft::WRL::ComPtr;
enum class Operation : unsigned { Initialize, Event, Render, HitTest, Exit };
inline constexpr DWORD FrameCompletionTimeoutMs = 1500;
inline LONG64 diagnosticMicroseconds() noexcept {
  static const LONG64 frequency = [] {
    LARGE_INTEGER ticks{};
    QueryPerformanceFrequency(&ticks);
    return ticks.QuadPart;
  }();
  LARGE_INTEGER ticks{};
  QueryPerformanceCounter(&ticks);
  return ticks.QuadPart / frequency * 1000000 +
         ticks.QuadPart % frequency * 1000000 / frequency;
}
enum class WorkerPhase : LONG {
  MailboxMapped, ComInitialize, WaitingForRequest, DxgiFactory, FindAdapter, LoadDll, ResolvePluginApi, D3D11Device, D3D11SharedTexture, D3D11RenderTarget, D3D12Device, D3D12Queue, D3D12SwapChain, D3D12SharedTexture, D3D12SharedFence, D3D12Commands, PluginCreate, InitializeReply, RenderAcquire, PluginRender, RenderSubmit, RenderGpuWait, RenderPresent, RenderReply, PluginEvent, PluginHitTest, Count
};
// Fixed-size mailbox. No address in this mapping is ever dereferenced by the host.
struct Mailbox {
  Operation operation;
  LUID adapter;
  unsigned width, height, type;
  double seconds;
  float x, y;
  char code[128];
  char settings[128 * 1024];
  char patch[16 * 1024 + 1];
  int32_t hit;
  int32_t delay;
  LONG status;
  char diagnostic[192];
  uint32_t abi;
  uint64_t waitValue, signalValue;
  // Keep the internal mailbox offsets stable. Older workers see only Off.
  uint32_t reservedOutput[4];
  LONG compositionDeviceRemoved; // 0 healthy, 1 legacy report, failed HRESULT otherwise.
  volatile LONG lastPhase; // Zero until the worker can access the mailbox.
  alignas(8) volatile LONG64 phaseTicks[static_cast<size_t>(WorkerPhase::Count)];
  struct InitTiming {
    alignas(8) volatile LONG64 started, elapsed, longest;
    volatile LONG calls;
  } initTimings[A75_INIT12_PHASE_COUNT];
  uint32_t previewRequested, previewReady;
  PreviewPixels previewPixels;
  volatile LONG dataEffects, dataParticles, dataEvicted, dataAtlas, dataBackgroundCopy;
  // Builtin device reuse is explicit telemetry, not a process-id proxy.
  uint32_t deviceReused;
  DWORD sceneExitCode;
  uint32_t builtinMemorySampleRequested, builtinMemorySampleReady;
  uint64_t builtinWorkerLocalBytes, builtinWorkerNonLocalBytes, builtinWorkerBudget;
};
inline void tracePhase(Mailbox &msg, WorkerPhase phase) noexcept {
  const auto index = static_cast<LONG>(phase);
  InterlockedExchange64(&msg.phaseTicks[index], static_cast<LONG64>(GetTickCount64()));
  InterlockedExchange(&msg.lastPhase, index + 1);
}
class Handle {
public:
  Handle() = default;
  explicit Handle(HANDLE handle) : value(handle) {}
  Handle(const Handle &) = delete;
  Handle &operator=(const Handle &) = delete;
  ~Handle() { reset(); }
  void reset(HANDLE handle = nullptr) {
    if (value && value != INVALID_HANDLE_VALUE)
      CloseHandle(value);
    value = handle;
  }
  HANDLE value = nullptr;
};
} // namespace action75::worker
