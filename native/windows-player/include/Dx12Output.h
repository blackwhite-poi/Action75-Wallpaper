#pragma once
#include "NativeRenderer.h"
#include "FrameHandoff.h"
#include <d3d12.h>
#include <dcomp.h>
#include <dxgi1_6.h>

namespace action75 {
class Dx12CompositionSurface {
public:
  Dx12CompositionSurface() = default;
  ~Dx12CompositionSurface();
  Dx12CompositionSurface(const Dx12CompositionSurface &) = delete;
  Dx12CompositionSurface &operator=(const Dx12CompositionSurface &) = delete;
  HANDLE handle() const { return handle_; }

private:
  friend class Dx12Output;
  HANDLE handle_ = nullptr;
  Microsoft::WRL::ComPtr<IUnknown> content_;
};

// Only the player links this implementation. ABI 1 wallpaper DLLs still use NativeRenderer.
class Dx12Output {
public:
  Dx12Output();
  ~Dx12Output();
  bool initialize(HWND window, unsigned w, unsigned h, bool warp, GpuPreference preference,
                  std::string &error);
  bool initializeComposition(HWND window, unsigned w, unsigned h, GpuPreference preference,
                             std::string &error, const LUID *excluded = nullptr);
  enum class Setup { Ready, UnsupportedAdapter, SurfaceFailure, Failed };
  Setup initializeCompositionChain(LUID adapter, HANDLE surface, unsigned w, unsigned h,
                                   bool premultiplied, std::string &error,
                                   ID3D12CommandQueue *previousQueue = nullptr);
  // Called only on the owning player thread, before preparing the next scene.
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> reusableCompositionQueue() const noexcept;
  bool retargetComposition(HWND window, std::string &error);
  bool attachSharedWindow(HWND window, std::string &error, bool failAfterBinding = false);
  bool composes() const { return composition_ != nullptr; }
  bool hasWindowPresentation() const { return chain_ || composes(); }
  LUID compositionAdapter() const { return compositionAdapter_; }
  bool alternateAdapter() const { return alternateAdapter_; }
  std::shared_ptr<Dx12CompositionSurface> makeCompositionSurface(std::string &error);
  bool showComposition(const std::shared_ptr<Dx12CompositionSurface> &surface, std::string &error);
  // A completed copy is never a submission. Only the currently attached
  // scene may queue a frame, and present() consumes this lease exactly once.
  bool queueComposition(const std::shared_ptr<Dx12Output> &frame, std::string &error);
  void clearComposition() noexcept;
  bool resize(unsigned w, unsigned h, std::string &error);
  bool copyFrame(ID3D12Resource *surface, ID3D12Fence *handoff, UINT64 workerDone,
                 std::string &error, bool discard = false);
  FrameHandoff pollFrame(ID3D12Resource *surface, ID3D12Fence *handoff, UINT64 workerDone,
                         std::string &error, bool discard = false);
  bool saveFrame(const std::filesystem::path &path, std::string &error);
  bool readFrame(const FrameReader &read, std::string &error);
  HRESULT present(const SubmitFrame &submit = submitFrameNow);
  ID3D12Device *device() const { return device_.Get(); }
  bool deviceLost() const { return device_ && FAILED(device_->GetDeviceRemovedReason()); }
  unsigned width = 0, height = 0;
  std::wstring adapterName;
  uint64_t adapterLuid = 0;
  HANDLE frameReady = nullptr, removedEvent = nullptr;
  bool validating = false;

private:
  template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
  friend struct Dx12OutputTestAccess;
  struct Retirement;
  static constexpr unsigned maxQueues_ = 16;
  std::unique_ptr<Retirement> retirement_;
  Ptr<ID3D12Device> device_;
  Ptr<ID3D12CommandQueue> queue_;
  Ptr<ID3D12CommandAllocator> allocator_;
  Ptr<ID3D12GraphicsCommandList> list_;
  Ptr<ID3D12Fence> completion_, inFlightFence_;
  Ptr<ID3D12Resource> inFlightSurface_;
  Ptr<IDXGISwapChain3> chain_;
  Ptr<ID3D12Resource> buffers_[2];
  Ptr<IDCompositionDesktopDevice> composition_;
  Ptr<IDCompositionTarget> compositionTarget_;
  HWND compositionWindow_ = nullptr;
  Ptr<IDCompositionVisual2> visual_;
  std::shared_ptr<Dx12CompositionSurface> shownSurface_;
  LUID compositionAdapter_{};
  bool alternateAdapter_ = false;
  HANDLE boundSurface_ = nullptr; // Identity only. The owning Dx12CompositionSurface keeps it alive.
  std::weak_ptr<Dx12Output> readyComposition_;
  void initializeQueue(IDXGIAdapter1 *adapter, ID3D12CommandQueue *previousQueue = nullptr);
  bool readTarget(const FrameReader &read, std::string &error);
  bool copyReady_ = false;
  Ptr<ID3D12Resource> readback_;
  bool signalFailed_ = false;
  UINT64 submitted_ = 0;
  HANDLE event_ = nullptr;
  // Before resetting or replacing in-flight references, callers must have
  // observed submitted_ on completion_ for every non-discarded GPU copy.
  void resetCompletedCommands();
  enum class WaitMode { Block, Poll };
  FrameHandoff transferFrame(ID3D12Resource *surface, ID3D12Fence *handoff, UINT64 workerDone,
                             bool discard, WaitMode mode);
  void submit(ID3D12Fence *handoff = nullptr, UINT64 value = 0);
  ID3D12Resource *target();
};

class PlayerOutput : public NativeRenderer {
public:
  Dx12Output *dx12() const { return dx12_.get(); }
  void adoptDx12(std::unique_ptr<Dx12Output> output) {
    dx12_ = std::move(output);
    result_ = S_OK;
  }
  bool retargetDesktop11(HWND window, std::string &error, bool foreground = true);
  void clearDesktop11() noexcept;
  bool initialize(HWND window, unsigned w, unsigned h, bool offscreen, std::string &error,
                  bool hardware = false, GpuPreference preference = GpuPreference::Discrete,
                  bool use12 = false, bool allowComposition = true);
  void releaseResources() noexcept {
    clearDesktop11();
    dx12_.reset();
    NativeRenderer::releaseResources();
  }
  bool resize(unsigned w, unsigned h, std::string &error) {
    return dx12_ ? dx12_->resize(w, h, error) : NativeRenderer::resize(w, h, error);
  }
  unsigned width() const { return dx12_ ? dx12_->width : NativeRenderer::width(); }
  unsigned height() const { return dx12_ ? dx12_->height : NativeRenderer::height(); }
  const std::wstring &adapterName() const {
    return dx12_ ? dx12_->adapterName : NativeRenderer::adapterName();
  }
  uint64_t adapterLuid() const {
    return dx12_ ? dx12_->adapterLuid : NativeRenderer::adapterLuid();
  }
  HANDLE frameReady() const {
    return dx12_ ? dx12_->frameReady : desktopChain_ ? nullptr : NativeRenderer::frameReady();
  }
  HANDLE deviceRemovedEvent() const {
    return dx12_ ? dx12_->removedEvent : NativeRenderer::deviceRemovedEvent();
  }
  bool hasRenderTarget() const {
    return dx12_ ? dx12_->width != 0 : NativeRenderer::hasRenderTarget();
  }
  bool deviceLost() const { return dx12_ ? dx12_->deviceLost() : NativeRenderer::deviceLost(); }
  bool present(std::string &error, const SubmitFrame &submit);
  bool hasWindowPresentation() const {
    return dx12_ ? dx12_->hasWindowPresentation() : desktopChain_ != nullptr || NativeRenderer::hasWindowPresentation();
  }
  HRESULT lastPresentResult() const {
    return dx12_ || desktopChain_ ? result_ : NativeRenderer::lastPresentResult();
  }
  bool presentPending() const { return lastPresentResult() == DXGI_ERROR_WAS_STILL_DRAWING; }
  uint64_t presentsCompleted() const { return NativeRenderer::presentsCompleted() + completed_; }
  uint64_t presentsBusy() const { return NativeRenderer::presentsBusy() + busy_; }
  bool validateFrame(const std::function<bool()> &draw, std::string &error);
  bool saveFrame(const std::filesystem::path &file, std::string &error) {
    return dx12_ ? dx12_->saveFrame(file, error) : NativeRenderer::saveFrame(file, error);
  }
  bool readFrame(const FrameReader &read, std::string &error) {
    return dx12_ ? dx12_->readFrame(read, error) : NativeRenderer::readFrame(read, error);
  }
private:
  std::unique_ptr<Dx12Output> dx12_;
  Microsoft::WRL::ComPtr<IDXGISwapChain1> desktopChain_;
  Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> desktopDevice_;
  Microsoft::WRL::ComPtr<IDCompositionTarget> desktopTarget_;
  HWND desktopWindow_ = nullptr;
  unsigned desktopWidth_ = 0, desktopHeight_ = 0;
  HRESULT result_ = S_OK;
  uint64_t completed_ = 0, busy_ = 0;
};
} // namespace action75
