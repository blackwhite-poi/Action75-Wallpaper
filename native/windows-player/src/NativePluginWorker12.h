#pragma once
#include "Action75Wallpaper12.h"
#include "NativePluginWire.h"
#include <dxgi1_4.h>
#include <mutex>
#include <array>

namespace action75::worker {
// Event notifications are hints: verify the exact fence value after every wake.
HRESULT waitForFenceCompletion(ID3D12Fence *fence, HANDLE event, uint64_t value, DWORD timeoutMs);
// Device lifetime belongs to the verified builtin process, not an individual
// scene. A process uses one adapter for its entire lifetime; device removal is
// terminal. Only the one serialized device-owned queue survives scene retirement;
// command list, target, fence and plugin state are still per scene.
class BuiltinDevice12 {
public:
  HRESULT acquire(IDXGIAdapter *adapter, ComPtr<ID3D12Device> &device, bool &created);
  bool lost() noexcept;
  HRESULT acquireQueue(ComPtr<ID3D12CommandQueue> &queue);
  std::mutex &submissionMutex() noexcept { return submissionMutex_; }
private:
  std::mutex mutex_;
  LUID adapter_{};
  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12CommandQueue> queue_;
  std::array<DWORD, 2> queueOwners_{};
  std::mutex submissionMutex_;
};
class WorkerTarget12 {
public:
  HRESULT initialize(IDXGIAdapter *adapter, HANDLE targetHandle,
                     HANDLE syncHandle, unsigned width, unsigned height, Mailbox &msg,
                     BuiltinDevice12 *builtinDevice = nullptr);
  HRESULT render(Mailbox &msg, const A75Wallpaper12 &api, void *state);
  HRESULT finish(Mailbox *callback = nullptr);
  void retire() noexcept;
  // The final preview has its own copy in the mailbox. Only the scene
  // thread releases the readback, after GPU completion and Unmap.
  bool releaseIdlePreview() noexcept {
    if (!preview_ || previewPending_ || unsignaledQueue_ || completedSubmission_ < submitted_) return false;
    preview_.Reset();
    return true;
  }
  ID3D12Device *device() const { return device_.Get(); }
  HANDLE removalEvent() const { return removed_.value; }
  HRESULT removalReason() const { return device_ ? device_->GetDeviceRemovedReason() : S_OK; }

private:
  Handle completed_, removed_;
  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<ID3D12Fence> deviceHealth_;
  ComPtr<ID3D12Resource> target_;
  ComPtr<ID3D12Resource> preview_;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_{};
  bool previewPending_ = false;
  BuiltinDevice12 *sharedDevice_ = nullptr;
  bool unsignaledQueue_ = false;
  void publishPreview(Mailbox &msg);
  bool copyPreview(ID3D12Resource *target);
  ComPtr<ID3D12Fence> fence_;
  ComPtr<ID3D12DescriptorHeap> rtvHeap_;
  ComPtr<ID3D12CommandAllocator> allocator_;
  ComPtr<ID3D12GraphicsCommandList> commands_;
  unsigned width_ = 0, height_ = 0;
  uint64_t submitted_ = 0;
  uint64_t completedSubmission_ = 0;
};
} // namespace action75::worker
