#pragma once
#include "NativePluginWire.h"
#include <cstdio>

namespace action75::worker {
// A delayed preview may already be reading back the next frame.
// Give a paced scene its full requested interval before counting idle time.
inline constexpr DWORD previewTrimDelay(int32_t delay, uint32_t ready) noexcept {
  if (ready != 1 || delay == 0 || delay < -1) return INFINITE;
  // Convert before adding the grace period, even for an INT32_MAX delay.
  return 2000u + static_cast<DWORD>(delay > 0 ? delay : 0);
}

// A channel owns exactly one scene Instance. A verified builtin process can
// host two independent copies of this loop; no callback crosses between them.
// Start supplies the already-authorized module/pack/graphics handles and is
// called once; the existing wire callback order and replies are unchanged.
template<class Instance, class Start>
int runSceneLoop(Instance &plugin, Mailbox &msg, HANDLE request, HANDLE response,
                 Start &&start, bool sharedBuiltinDevice) {
  tracePhase(msg, WorkerPhase::WaitingForRequest);
  bool initialized = false;
  DWORD trimAfter = INFINITE;
  while (true) {
    const auto removed = plugin.target12 ? plugin.target12->removalEvent() : nullptr;
    const DWORD requestIndex = removed ? 1 : 0;
    HANDLE waits[]{removed ? removed : request, request};
    // Read only local state while the host owns the mailbox. A fresh render
    // can rearm the one-shot trim, even if the last readback was still busy.
    const auto wake = WaitForMultipleObjects(requestIndex + 1, waits, FALSE, trimAfter);
    if (wake == WAIT_TIMEOUT && trimAfter != INFINITE) {
      plugin.target12->releaseIdlePreview();
      trimAfter = INFINITE;
      continue;
    }
    if (removed && wake == WAIT_OBJECT_0) {
      if (const auto reason = plugin.target12->removalReason(); FAILED(reason)) {
        InterlockedExchange(&msg.compositionDeviceRemoved, reason);
        return 5;
      }
      ResetEvent(removed);
      continue;
    }
    if (wake != WAIT_OBJECT_0 + requestIndex) break;
    HRESULT hr = E_INVALIDARG;
    switch (msg.operation) {
    case Operation::Initialize:
      // Retire the channel rather than overwriting an already live Instance.
      if (initialized) break;
      hr = start(plugin);
      if (SUCCEEDED(hr)) {
        initialized = true;
        tracePhase(msg, WorkerPhase::InitializeReply);
      }
      break;
    case Operation::Event: {
      if (!initialized) break;
      if (plugin.target12 && FAILED(hr = plugin.target12->finish(&msg))) break;
      tracePhase(msg, WorkerPhase::PluginEvent);
      A75Event event{sizeof(event), msg.type, msg.width, msg.height, msg.seconds,
                     msg.x, msg.y, msg.code, msg.settings};
      msg.patch[0] = 0;
      plugin.eventMailbox = &msg;
      plugin.onEvent(plugin.state, &event);
      plugin.eventMailbox = nullptr;
      hr = S_OK;
      break;
    }
    case Operation::Render:
      if (!initialized) break;
      hr = plugin.render(msg);
      if (SUCCEEDED(hr)) {
        trimAfter = plugin.target12 ? previewTrimDelay(msg.delay, msg.previewReady) : INFINITE;
        if (msg.builtinMemorySampleRequested) {
          plugin.sampleBuiltinMemory(msg);
          msg.builtinMemorySampleRequested = 0;
        }
        tracePhase(msg, WorkerPhase::RenderReply);
      }
      break;
    case Operation::HitTest:
      if (!initialized) break;
      if (plugin.target12 && FAILED(hr = plugin.target12->finish(&msg))) break;
      tracePhase(msg, WorkerPhase::PluginHitTest);
      msg.hit = plugin.hitTest && plugin.hitTest(plugin.state, msg.x, msg.y, plugin.width, plugin.height);
      hr = S_OK;
      break;
    case Operation::Exit:
      return 0;
    }
    msg.status = hr;
    if (FAILED(hr)) {
      if (plugin.target12 && (plugin.target12->removalEvent() || sharedBuiltinDevice))
        if (const auto reason = plugin.target12->removalReason(); FAILED(reason))
          InterlockedExchange(&msg.compositionDeviceRemoved, reason);
      std::snprintf(msg.diagnostic, sizeof(msg.diagnostic), "Wallpaper worker operation %u failed (0x%08lX)",
                    static_cast<unsigned>(msg.operation), static_cast<unsigned long>(hr));
    }
    SetEvent(response);
    if (FAILED(hr)) return 5;
  }
  return 6;
}
} // namespace action75::worker
