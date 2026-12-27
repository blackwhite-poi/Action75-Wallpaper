#pragma once
#include "NativeBuiltinReuse.h"
#include "NativePluginWorker12.h"
#include "WallpaperTrust.h"
#include <atomic>
#include <memory>
#include <thread>
#include <condition_variable>
#include <mutex>
#include <filesystem>

namespace action75::worker {
namespace fs = std::filesystem;
inline std::array<uintptr_t, 6> channelValues(const ReuseChannels &c) noexcept {
  return {c.mapping, c.request, c.response, c.target, c.fence, c.done};
}
inline bool validChannelHandles(const ReuseChannels &channels) noexcept {
  const auto values = channelValues(channels);
  for (size_t i = 0; i < values.size(); ++i) {
    const auto value = values[i];
    if (!value && i == 4) continue;
    DWORD flags = 0;
    if (!value || value >= UINTPTR_MAX - 15 ||
        !GetHandleInformation(reinterpret_cast<HANDLE>(value), &flags)) return false;
    for (size_t j = 0; j < i; ++j) if (values[j] == value) return false;
  }
  return true;
}
class BuiltinSceneChannel {
public:
  explicit BuiltinSceneChannel(const ReuseChannels &c)
      : mapping(reinterpret_cast<HANDLE>(c.mapping)), request(reinterpret_cast<HANDLE>(c.request)),
        response(reinterpret_cast<HANDLE>(c.response)), target(reinterpret_cast<HANDLE>(c.target)),
        fence(reinterpret_cast<HANDLE>(c.fence)), done(reinterpret_cast<HANDLE>(c.done)) {
    msg = static_cast<Mailbox *>(MapViewOfFile(mapping.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox)));
  }
  ~BuiltinSceneChannel() { if (msg) UnmapViewOfFile(msg); }
  bool matches(LUID expected) const noexcept {
    return msg && msg->abi == ACTION75_WALLPAPER_ABI12 &&
      msg->adapter.HighPart == expected.HighPart && msg->adapter.LowPart == expected.LowPart &&
      msg->width && msg->height && msg->width <= 16384 && msg->height <= 16384 &&
      target.value && fence.value;
  }
  Handle mapping, request, response, target, fence, done;
  Mailbox *msg = nullptr;
};
using BuiltinRunScene = int (*)(const fs::path &pack, const fs::path &module, HANDLE texture,
                               HANDLE fence, Mailbox &msg, HANDLE request, HANDLE response,
                               bool builtin, BuiltinDevice12 *sharedDevice,
                               const VerifiedExecutablePack *authorized);

// Invoke only from the route that has already checked medium ordinary token,
// job membership, exact builtin proof and inherited handle list. This function
// rechecks candidate identity on every attach, and loads only the initial pinned
// reviewed DLL. Both scene threads own separate state and callback mailbox.
// On an unresponsive scene the host kills the entire process; do not use
// TerminateThread on a plugin/driver call.
inline int runBuiltinHub(VerifiedExecutablePack initialProof, const fs::path &initialPack,
                         const fs::path &initialModule, ReuseChannels initial,
                         HANDLE controlMapping, HANDLE controlRequest, HANDLE controlResponse,
                         BuiltinRunScene runScene) {
  Handle mapping(controlMapping), request(controlRequest), response(controlResponse);
  auto *control = static_cast<ReuseControl *>(MapViewOfFile(mapping.value, FILE_MAP_ALL_ACCESS, 0, 0,
                                                           sizeof(ReuseControl)));
  if (!control || !initialProof || !initialProof.isBuiltin() || !isReviewedAtlasVariant(initialProof.id()) || !validChannelHandles(initial)) return 2;
  const std::array<uintptr_t, 3> controlHandles{reinterpret_cast<uintptr_t>(mapping.value),
    reinterpret_cast<uintptr_t>(request.value), reinterpret_cast<uintptr_t>(response.value)};
  for (auto value : channelValues(initial))
    if (std::find(controlHandles.begin(), controlHandles.end(), value) != controlHandles.end()) return 2;
  auto first = std::make_unique<BuiltinSceneChannel>(initial);
  if (!first->msg || !first->matches(first->msg->adapter)) return 2;
  const BuiltinReuseIdentity identity{first->msg->adapter, std::string(initialProof.moduleName()),
                                      std::string(initialProof.moduleDigest())};
  if (!sameBuiltinReuseIdentity(identity, identity)) return 2;
  struct Work {
    std::unique_ptr<BuiltinSceneChannel> channel;
    fs::path pack;
    VerifiedExecutablePack proof;
  };
  struct Slot {
    std::thread thread;
    std::mutex mutex;
    std::condition_variable wake;
    std::unique_ptr<Work> work;
    bool busy = false, stop = false;
    std::array<uintptr_t, 6> handles{};
  };
  std::array<Slot, MaxBuiltinScenes> slots;
  BuiltinDevice12 device;
  // Preserve only the two worker threads and reviewed device. Every assignment
  // owns a newly initialized Instance, proof, mapping and GPU target. Keeping
  // two stable threads bounds driver thread-local contexts across scene changes.
  auto stopSlots = [&] {
    for (auto &slot : slots) {
      { std::lock_guard lock(slot.mutex); slot.stop = true; }
      slot.wake.notify_one();
    }
    for (auto &slot : slots) if (slot.thread.joinable()) slot.thread.join();
  };
  try {
    for (auto &slot : slots) {
      slot.thread = std::thread([&, current = &slot] {
        for (;;) {
          std::unique_ptr<Work> work;
          {
            std::unique_lock lock(current->mutex);
            current->wake.wait(lock, [&] { return current->stop || current->work; });
            if (current->stop) return;
            work = std::move(current->work);
          }
          // runScene finishes GPU work and destroys Instance and its COM
          // apartment before the next assignment on this same thread.
          const int code = runScene(work->pack, initialModule, work->channel->target.value,
                                    work->channel->fence.value, *work->channel->msg,
                                    work->channel->request.value, work->channel->response.value,
                                    true, &device, work->proof ? &work->proof : &initialProof);
          const bool removed = InterlockedCompareExchange(
              &work->channel->msg->compositionDeviceRemoved, 0, 0) != 0;
          work->channel->msg->sceneExitCode = static_cast<DWORD>(code);
          if (removed || device.lost()) {
            TerminateProcess(GetCurrentProcess(), 5);
            return;
          }
          // Keep only the completion event until all scene resources, proof and
          // mapping are destroyed. Publish availability and completion together
          // under the slot lock before a subsequent attach can reuse handles.
          Handle done(work->channel->done.value);
          work->channel->done.value = nullptr;
          work.reset();
          {
            std::lock_guard lock(current->mutex);
            current->handles = {};
            current->busy = false;
            SetEvent(done.value);
            done.reset();
          }
        }
      });
    }
  } catch (...) {
    stopSlots();
    return 5;
  }
  auto hasBusySlot = [&] {
    for (auto &slot : slots) {
      std::lock_guard lock(slot.mutex);
      if (slot.busy) return true;
    }
    return false;
  };
  auto hasFreeSlot = [&] {
    for (auto &slot : slots) {
      std::lock_guard lock(slot.mutex);
      if (!slot.busy) return true;
    }
    return false;
  };
  auto start = [&](std::unique_ptr<BuiltinSceneChannel> channel, ReuseChannels handles,
                   fs::path pack, VerifiedExecutablePack proof = {}) -> HRESULT {
    try {
      for (auto &slot : slots) {
        std::lock_guard lock(slot.mutex);
        if (slot.busy) continue;
        slot.work = std::make_unique<Work>(Work{std::move(channel), std::move(pack), std::move(proof)});
        slot.handles = channelValues(handles);
        slot.busy = true;
        slot.wake.notify_one();
        return S_OK;
      }
      return HRESULT_FROM_WIN32(ERROR_BUSY);
    } catch (...) { return E_OUTOFMEMORY; }
  };
  if (FAILED(start(std::move(first), initial, initialPack))) {
    stopSlots();
    return 5;
  }
  uint64_t lastSequence = 0;
  while (true) {
    if (WaitForSingleObject(request.value, INFINITE) != WAIT_OBJECT_0) break;
    HRESULT hr = E_INVALIDARG;
    if (control->version != ReuseControlVersion || control->sequence != lastSequence + 1) {
      control->status = E_INVALIDARG;
      SetEvent(response.value);
      break; // ambiguous/malformed channel: process must retire
    }
    lastSequence = control->sequence;
    if (control->op == ReuseOp::Shutdown) {
      if (hasBusySlot()) {
        control->status = HRESULT_FROM_WIN32(ERROR_BUSY);
        SetEvent(response.value);
        continue;
      }
      stopSlots();
      control->status = S_OK;
      SetEvent(response.value);
      UnmapViewOfFile(control);
      return 0;
    }
    const auto handles = control->channels;
    bool distinct = true;
    for (auto value : channelValues(handles)) {
      if (!value) continue;
      if (std::find(controlHandles.begin(), controlHandles.end(), value) != controlHandles.end()) distinct = false;
      for (auto &slot : slots) {
        std::lock_guard lock(slot.mutex);
        if (slot.busy && std::find(slot.handles.begin(), slot.handles.end(), value) != slot.handles.end()) distinct = false;
      }
    }
    // Do not close arbitrary handle values from a malformed mapping. A host
    // transport ambiguity is terminal; job/process cleanup closes all handles.
    if (!distinct || !validAttachControl(*control) || !validChannelHandles(handles)) {
      control->status = E_INVALIDARG;
      SetEvent(response.value);
      break;
    }
    auto channel = std::make_unique<BuiltinSceneChannel>(handles);
    if (!hasFreeSlot()) {
      hr = HRESULT_FROM_WIN32(ERROR_BUSY);
    } else if (!channel->matches(identity.adapter) || control->adapter.HighPart != identity.adapter.HighPart ||
               control->adapter.LowPart != identity.adapter.LowPart) {
      hr = E_INVALIDARG;
    } else {
      const fs::path pack(control->pack), module(control->module);
      auto proof = inspectExecutablePack(pack, module);
      const BuiltinReuseIdentity candidate{control->adapter, std::string(proof.moduleName()),
                                          std::string(proof.moduleDigest())};
      if (!proof || !proof.isBuiltin() || !isReviewedAtlasVariant(proof.id()) || proof.digest() != std::string_view(control->packDigest, 64) ||
          !sameBuiltinReuseIdentity(identity, candidate)) {
        hr = E_ACCESSDENIED;
      } else {
        hr = start(std::move(channel), handles, pack, std::move(proof));
      }
    }
    channel.reset(); // rejected channels release their duplicated handles before ACK
    control->status = hr;
    SetEvent(response.value);
  }
  // A failed control channel cannot safely outlive its host. Do not join a
  // potentially blocked D3D driver thread: stop the bounded Job process.
  TerminateProcess(GetCurrentProcess(), 6);
  return 6;
}
} // namespace action75::worker
