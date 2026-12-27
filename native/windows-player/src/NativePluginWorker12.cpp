#include "NativePluginWorker12.h"
#include <algorithm>

namespace action75::worker {
HRESULT waitForFenceCompletion(ID3D12Fence *fence, HANDLE event, uint64_t value, DWORD timeoutMs) {
  if (!fence || !event || value == UINT64_MAX) return E_INVALIDARG;
  auto completed = fence->GetCompletedValue();
  if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
  if (completed >= value) return S_OK;
  const auto deadline = GetTickCount64() + timeoutMs;
  HRESULT hr = fence->SetEventOnCompletion(value, event);
  if (FAILED(hr)) return hr;
  for (;;) {
    // An earlier timed-out registration may still signal this auto-reset event.
    // Only the numerical fence value proves the current submission completed.
    completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (completed >= value) return S_OK;
    const auto now = GetTickCount64();
    if (now >= deadline) return DXGI_ERROR_WAIT_TIMEOUT;
    const auto remaining = static_cast<DWORD>(deadline - now);
    const DWORD wake = WaitForSingleObject(event, remaining);
    if (wake == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
    if (wake != WAIT_OBJECT_0 && wake != WAIT_TIMEOUT) return E_UNEXPECTED;
    // Even a timeout can coincide with completion: re-read before deciding.
  }
}
HRESULT BuiltinDevice12::acquire(IDXGIAdapter *adapter, ComPtr<ID3D12Device> &device, bool &created) {
  created = false;
  if (!adapter) return E_INVALIDARG;
  DXGI_ADAPTER_DESC description{};
  HRESULT hr = adapter->GetDesc(&description);
  if (FAILED(hr)) return hr;
  std::lock_guard lock(mutex_);
  if (device_) {
    if (description.AdapterLuid.HighPart != adapter_.HighPart ||
        description.AdapterLuid.LowPart != adapter_.LowPart) return E_INVALIDARG;
    if (FAILED(hr = device_->GetDeviceRemovedReason())) return hr;
  } else {
    if (FAILED(hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_))))
      return hr;
    adapter_ = description.AdapterLuid;
    created = true;
  }
  device = device_;
  return S_OK;
}
HRESULT BuiltinDevice12::acquireQueue(ComPtr<ID3D12CommandQueue> &queue) {
  std::lock_guard lock(mutex_);
  if (!device_) return E_UNEXPECTED;
  HRESULT hr = device_->GetDeviceRemovedReason();
  if (FAILED(hr)) return hr;
  const auto thread = GetCurrentThreadId();
  auto owner = std::find(queueOwners_.begin(), queueOwners_.end(), thread);
  if (owner == queueOwners_.end()) {
    owner = std::find(queueOwners_.begin(), queueOwners_.end(), DWORD{0});
    if (owner == queueOwners_.end()) return HRESULT_FROM_WIN32(ERROR_BUSY);
  }
  if (!queue_) {
    D3D12_COMMAND_QUEUE_DESC desc{};
    if (FAILED(hr = device_->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue_)))) return hr;
  }
  *owner = thread;
  queue = queue_;
  return S_OK;
}
bool BuiltinDevice12::lost() noexcept {
  std::lock_guard lock(mutex_);
  return device_ && FAILED(device_->GetDeviceRemovedReason());
}

HRESULT WorkerTarget12::initialize(IDXGIAdapter *adapter, HANDLE targetHandle,
                                   HANDLE syncHandle, unsigned width, unsigned height, Mailbox &msg,
                                   BuiltinDevice12 *builtinDevice) {
  if (!targetHandle || !syncHandle) return E_INVALIDARG;
  tracePhase(msg, WorkerPhase::D3D12Device);
  bool created = true;
  HRESULT hr = builtinDevice ? builtinDevice->acquire(adapter, device_, created)
      : D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_));
  msg.deviceReused = SUCCEEDED(hr) && builtinDevice && !created;
  if (FAILED(hr))
    return hr;
  tracePhase(msg, WorkerPhase::D3D12Queue);
  D3D12_COMMAND_QUEUE_DESC queueDesc{};
  sharedDevice_ = builtinDevice;
  if (FAILED(hr = sharedDevice_ ? builtinDevice->acquireQueue(queue_)
      : device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_))))
    return hr;
  {
    tracePhase(msg, WorkerPhase::D3D12SharedTexture);
    if (FAILED(hr = device_->OpenSharedHandle(targetHandle, IID_PPV_ARGS(&target_))))
      return hr;
    tracePhase(msg, WorkerPhase::D3D12SharedFence);
    if (FAILED(hr = device_->OpenSharedHandle(syncHandle, IID_PPV_ARGS(&fence_))))
      return hr;
    const auto desc = target_->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != width ||
        desc.Height != height || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 ||
        !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
      return E_INVALIDARG;
  }
  // Device removal may arrive while idle. Arm an event on this device's
  // private fence, never on a shared fence that a different device can signal.
  removed_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!removed_.value) return HRESULT_FROM_WIN32(GetLastError());
  if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&deviceHealth_))) ||
      FAILED(hr = deviceHealth_->SetEventOnCompletion(UINT64_MAX, removed_.value)))
    return hr;
  width_ = width;
  height_ = height;
  tracePhase(msg, WorkerPhase::D3D12Commands);
  D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u};
  if (FAILED(hr = device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap_))) ||
      FAILED(hr = device_->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(&allocator_))) ||
      FAILED(hr = device_->CreateCommandList(0, queueDesc.Type, allocator_.Get(), nullptr,
                                             IID_PPV_ARGS(&commands_))) ||
      FAILED(hr = commands_->Close()))
    return hr;
  device_->CreateRenderTargetView(target_.Get(), nullptr, rtvHeap_->GetCPUDescriptorHandleForHeapStart());
  completed_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  return completed_.value ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

HRESULT WorkerTarget12::finish(Mailbox *callback) {
  if (!submitted_)
    return S_OK;
  const auto done = fence_->GetCompletedValue();
  if (done != UINT64_MAX && done >= submitted_) {
    // On a shared fence this may already include the host's return signal.
    completedSubmission_ = done;
    return S_OK;
  }
  if (callback)
    tracePhase(*callback, WorkerPhase::RenderGpuWait);
  if (done == UINT64_MAX)
    return DXGI_ERROR_DEVICE_REMOVED;
  HRESULT hr = waitForFenceCompletion(fence_.Get(), completed_.value, submitted_, FrameCompletionTimeoutMs);
  if (SUCCEEDED(hr)) {
    hr = device_->GetDeviceRemovedReason();
    if (SUCCEEDED(hr)) completedSubmission_ = submitted_;
  }
  return hr;
}

void WorkerTarget12::retire() noexcept {
  HRESULT hr = finish();
  if (sharedDevice_ && (unsignaledQueue_ || FAILED(hr))) {
    // A reused queue is only safe when every prior submission is completed.
    // In particular ExecuteCommandLists is void, so a failed subsequent
    // Signal must never let the next scene use this queue or release live
    // plugin resources. Retire the bounded worker Job process instead.
    TerminateProcess(GetCurrentProcess(), 5);
  }
}
// Read the preceding submission after its normal fence, without another
// GPU wait in moving scenes. Only a final idle frame has no following tick.
void WorkerTarget12::publishPreview(Mailbox &msg) {
  if (!previewPending_) return;
  previewPending_ = false;
  void *data = nullptr;
  if (FAILED(preview_->Map(0, nullptr, &data))) return;
  msg.previewPixels.sample(static_cast<const BYTE *>(data), footprint_.Footprint.RowPitch, width_, height_);
  const D3D12_RANGE empty{0, 0};
  preview_->Unmap(0, &empty);
  msg.previewReady = 1;
}
bool WorkerTarget12::copyPreview(ID3D12Resource *target) {
  if (!preview_) {
    const auto source = target->GetDesc();
    UINT64 bytes = 0;
    device_->GetCopyableFootprints(&source, 0, 1, 0, &footprint_, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&preview_)))) return false;
  }
  D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
  dst.pResource = preview_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = footprint_;
  src.pResource = target;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  commands_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  return true;
}

HRESULT WorkerTarget12::render(Mailbox &msg, const A75Wallpaper12 &api, void *state) {
  // Odd values belong to the worker, even values to the host. A repeated
  // render must not reuse a texture only the worker has finished writing.
  if (msg.waitValue != (submitted_ ? submitted_ + 1 : 0) ||
      msg.signalValue != msg.waitValue + 1 || msg.signalValue == UINT64_MAX)
    return E_INVALIDARG;
  tracePhase(msg, WorkerPhase::RenderAcquire);
  HRESULT hr = finish(&msg);
  if (FAILED(hr) || FAILED(hr = allocator_->Reset()) ||
      FAILED(hr = commands_->Reset(allocator_.Get(), nullptr)))
    return hr;
  auto *target = target_.Get();
  auto rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
  commands_->ResourceBarrier(1, &barrier);
  commands_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  const D3D12_VIEWPORT viewport{0, 0, float(width_), float(height_), 0, 1};
  const D3D12_RECT scissor{0, 0, LONG(width_), LONG(height_)};
  commands_->RSSetViewports(1, &viewport);
  commands_->RSSetScissorRects(1, &scissor);
  const A75Frame12 frame{sizeof(frame), width_, height_, msg.seconds, commands_.Get(), target, rtv};
  tracePhase(msg, WorkerPhase::PluginRender);
  msg.delay = api.render(state, &frame);
  if (msg.delay < -1)
    return E_FAIL;
  tracePhase(msg, WorkerPhase::RenderSubmit);
  msg.previewReady = 0;
  if (msg.previewRequested) {
    // An idle scene will return this frame immediately. Avoid sampling a
    // superseded readback just to replace it later in this same reply.
    if (msg.delay == 0) {
      publishPreview(msg);
      if (msg.previewReady) msg.previewReady = 2; // preceding submission
    }
    if (msg.previewRequested == 2 || msg.delay != 0) {
      barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
      barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      commands_->ResourceBarrier(1, &barrier);
      previewPending_ = copyPreview(target);
    }
  } else if (preview_) {
    previewPending_ = false;
    preview_.Reset();
  }
  barrier.Transition.StateBefore = barrier.Transition.StateAfter;
  barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
  commands_->ResourceBarrier(1, &barrier);
  // The host may have only enqueued its return signal. Wait on the queue
  // unless finish() already observed that value (including the initial 0).
  if (FAILED(hr = commands_->Close()))
    return hr;
  // One scene must never enqueue a wait that blocks the shared queue and
  // therefore the other scene. A host-owned texture return is waited on
  // only by its own scene thread, before acquiring the submission mutex.
  if (sharedDevice_ && msg.waitValue > completedSubmission_) {
    const auto value = fence_->GetCompletedValue();
    if (value == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (value < msg.waitValue) {
      if (FAILED(hr = waitForFenceCompletion(fence_.Get(), completed_.value,
                                             msg.waitValue, FrameCompletionTimeoutMs))) return hr;
      if (FAILED(hr = device_->GetDeviceRemovedReason())) return hr;
    }
    completedSubmission_ = msg.waitValue;
  }
  // Once queue operations begin, require a successful signal and later fence
  // completion before this slot can accept a different scene.
  {
    std::unique_lock<std::mutex> submit;
    if (sharedDevice_) submit = std::unique_lock(sharedDevice_->submissionMutex());
    unsignaledQueue_ = true;
    if (!sharedDevice_ && msg.waitValue > completedSubmission_ &&
        FAILED(hr = queue_->Wait(fence_.Get(), msg.waitValue)))
      return hr;
    ID3D12CommandList *lists[]{commands_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    const auto signal = msg.signalValue;
    if (FAILED(hr = queue_->Signal(fence_.Get(), signal)))
      return hr;
    unsignaledQueue_ = false;
    submitted_ = signal;
  }
  // Sleeping scenes may have no next render. Finish this readback in the
  // worker even when the host owns presentation of the shared texture.
  if (previewPending_ && msg.delay != 0) {
    if (FAILED(hr = finish(&msg))) return hr;
    publishPreview(msg);
  }
  return S_OK;
}
} // namespace action75::worker
