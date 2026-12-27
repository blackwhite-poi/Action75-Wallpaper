#include "Dx12Output.h"
#include <atomic>
#include <stdexcept>
#include <cstdio>
#include <vector>

namespace action75 {
namespace {
void checked(HRESULT hr, const char *op) {
  if (FAILED(hr)) {
    char message[160];
    snprintf(message, sizeof(message), "%s (HRESULT 0x%08lx)", op, static_cast<unsigned long>(hr));
    throw std::runtime_error(message);
  }
}
bool complete(ID3D12Fence *fence, UINT64 value) {
  const auto completed = fence->GetCompletedValue();
  if (completed == UINT64_MAX)
    throw std::runtime_error("D3D12 device removed");
  return completed >= value;
}
void waitFor(ID3D12Fence *fence, UINT64 value, HANDLE event) {
  if (complete(fence, value))
    return;
  ResetEvent(event);
  checked(fence->SetEventOnCompletion(value, event), "Arm D3D12 fence");
  const auto deadline = GetTickCount64() + 1000;
  for (auto now = GetTickCount64(); now < deadline; now = GetTickCount64()) {
    if (WaitForSingleObject(event, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0)
      break;
    if (complete(fence, value))
      return;
    // A registration from an earlier timed-out wait can still signal this event.
  }
  throw std::runtime_error("D3D12 frame did not complete");
}
D3D12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE type) {
  D3D12_HEAP_PROPERTIES p{};
  p.Type = type;
  p.CreationNodeMask = p.VisibleNodeMask = 1;
  return p;
}
D3D12_RESOURCE_BARRIER transition(ID3D12Resource *resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
  return b;
}
} // namespace

Dx12CompositionSurface::~Dx12CompositionSurface() {
  content_.Reset();
  if (handle_)
    CloseHandle(handle_);
}

// Reserve a retirement slot before any work can reach this queue. A permanently
// stalled device cannot turn repeated output recreation into unbounded retention.
struct Dx12Output::Retirement {
  struct Slot {
    inline static std::atomic<unsigned> count{0};
    Slot() {
      if (count.fetch_add(1) >= maxQueues_) {
        --count;
        throw std::runtime_error("D3D12 output queue limit reached, waiting for GPU retirement");
      }
    }
    ~Slot() { --count; }
  } slot;
  Ptr<ID3D12Device> device;
  Ptr<ID3D12CommandQueue> queue;
  Ptr<ID3D12CommandAllocator> allocator;
  Ptr<ID3D12GraphicsCommandList> commands;
  Ptr<ID3D12Fence> fence, handoff;
  Ptr<IDXGISwapChain3> chain;
  Ptr<ID3D12Resource> source, buffers[2], pixels;
  HANDLE event = nullptr, removed = nullptr, ready = nullptr;
  UINT64 value = 0;
  bool armed = false;
  PTP_WAIT wait = CreateThreadpoolWait(wake, this, nullptr);

  Retirement() {
    if (!wait)
      throw std::runtime_error("Cannot create D3D12 retirement wait");
  }
  ~Retirement() {
    CloseThreadpoolWait(wait);
    if (event) CloseHandle(event);
    if (removed) CloseHandle(removed);
    if (ready) CloseHandle(ready);
  }
  void watch() noexcept {
    // No resident worker or periodic timer. Only retry a failed event
    // registration (e.g. out of memory) with a one-shot relative timeout.
    if (!armed)
      armed = SUCCEEDED(fence->SetEventOnCompletion(value, event));
    FILETIME retry{static_cast<DWORD>(-1000000), MAXDWORD}; // 100 ms
    SetThreadpoolWait(wait, event, armed ? nullptr : &retry);
  }
  static void CALLBACK wake(PTP_CALLBACK_INSTANCE, void *context, PTP_WAIT, TP_WAIT_RESULT) {
    auto *pending = static_cast<Retirement *>(context);
    // An old timed-out wait may also have signalled the shared event.
    if (pending->fence->GetCompletedValue() >= pending->value ||
        FAILED(pending->device->GetDeviceRemovedReason()))
      delete pending;
    else
      pending->watch();
  }
};

Dx12Output::Dx12Output() = default;
Dx12Output::~Dx12Output() {
  clearComposition();
  const auto pending = [&] {
    return submitted_ && completion_->GetCompletedValue() < submitted_ && !deviceLost();
  };
  if (pending()) {
    // Only a signal on this queue can prove the commands drained. Retry a
    // failed signal once, never substitute a CPU signal for GPU completion.
    if (signalFailed_)
      queue_->Signal(completion_.Get(), submitted_);
    ResetEvent(event_);
    retirement_->armed = SUCCEEDED(completion_->SetEventOnCompletion(submitted_, event_));
    // Give a healthy chain one frame to release its HWND for immediate reuse.
    if (retirement_->armed)
      WaitForSingleObject(event_, 16);
    if (pending()) {
      auto *flight = retirement_.release();
      flight->device = std::move(device_);
      flight->queue = std::move(queue_);
      flight->allocator = std::move(allocator_);
      flight->commands = std::move(list_);
      flight->fence = std::move(completion_);
      flight->handoff = std::move(inFlightFence_);
      flight->chain = std::move(chain_);
      flight->source = std::move(inFlightSurface_);
      flight->buffers[0] = std::move(buffers_[0]);
      flight->buffers[1] = std::move(buffers_[1]);
      flight->pixels = std::move(readback_);
      flight->value = submitted_;
      flight->event = event_;
      flight->removed = removedEvent;
      flight->ready = frameReady;
      flight->watch();
      return;
    }
  }
  if (frameReady)
    CloseHandle(frameReady);
  if (event_)
    CloseHandle(event_);
  if (removedEvent)
    CloseHandle(removedEvent);
}
bool Dx12Output::initializeComposition(HWND window, unsigned w, unsigned h, GpuPreference preference,
                                       std::string &error, const LUID *excluded) {
  try {
    Ptr<IDXGIFactory6> factory;
    checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
    const auto order = preference == GpuPreference::Discrete ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE
                                                              : DXGI_GPU_PREFERENCE_MINIMUM_POWER;
    Ptr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    for (UINT index = 0;; ++index) {
      checked(factory->EnumAdapterByGpuPreference(index, order,
                                                   IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf())),
              "Select composition adapter");
      checked(adapter->GetDesc1(&desc), "Read composition adapter");
      if (excluded && ((desc.AdapterLuid.LowPart == excluded->LowPart &&
                        desc.AdapterLuid.HighPart == excluded->HighPart) ||
                       (desc.Flags & DXGI_ADAPTER_FLAG_REMOTE)))
        continue;
      if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        break;
    }
    // The compositor binds the player HWND. Each prepared host chain
    // gets a separate copy queue and never exports its surface handle.
    checked(DCompositionCreateDevice2(nullptr, IID_PPV_ARGS(&composition_)), "Create desktop compositor");
    if (window && !retargetComposition(window, error))
      return false;
    compositionAdapter_ = desc.AdapterLuid;
    alternateAdapter_ = excluded != nullptr;
    adapterName = desc.Description;
    adapterLuid = (uint64_t(uint32_t(desc.AdapterLuid.HighPart)) << 32) | desc.AdapterLuid.LowPart;
    return resize(w, h, error);
  } catch (const std::exception &failure) {
    error = failure.what();
    return false;
  }
}

bool Dx12Output::retargetComposition(HWND window, std::string &error) {
  if (!composition_ || !IsWindow(window)) {
    error = "Invalid wallpaper composition window";
    return false;
  }
  if (compositionTarget_ && compositionWindow_ == window)
    return true;
  try {
    Ptr<IDCompositionTarget> target;
    Ptr<IDCompositionVisual2> visual;
    checked(composition_->CreateTargetForHwnd(window, TRUE, &target), "Bind wallpaper window");
    checked(composition_->CreateVisual(&visual), "Create wallpaper visual");
    if (shownSurface_)
      checked(visual->SetContent(shownSurface_->content_.Get()), "Attach current wallpaper surface");
    checked(target->SetRoot(visual.Get()), "Set wallpaper visual");
    // Commit the old detach and new attach together. An Explorer restart may have
    // already destroyed the previous destination, in which case it needs no detach.
    const bool detach = compositionTarget_ && IsWindow(compositionWindow_);
    HRESULT hr = detach ? compositionTarget_->SetRoot(nullptr) : S_OK;
    if (SUCCEEDED(hr))
      hr = composition_->Commit();
    if (FAILED(hr)) {
      target->SetRoot(nullptr);
      if (detach)
        compositionTarget_->SetRoot(visual_.Get());
      composition_->Commit();
      checked(hr, "Move wallpaper visual");
    }
    compositionTarget_ = std::move(target);
    visual_ = std::move(visual);
    compositionWindow_ = window;
    return true;
  } catch (const std::exception &failure) {
    error = failure.what();
    return false;
  }
}

std::shared_ptr<Dx12CompositionSurface> Dx12Output::makeCompositionSurface(std::string &error) {
  try {
    auto surface = std::make_shared<Dx12CompositionSurface>();
    constexpr DWORD compositionReadWrite = 0x0003;
    checked(DCompositionCreateSurfaceHandle(compositionReadWrite, nullptr, &surface->handle_),
            "Create wallpaper composition surface");
    checked(composition_->CreateSurfaceFromHandle(surface->handle_, &surface->content_),
            "Open wallpaper composition surface");
    return surface;
  } catch (const std::exception &failure) {
    error = failure.what();
    return {};
  }
}

bool Dx12Output::showComposition(const std::shared_ptr<Dx12CompositionSurface> &surface,
                                 std::string &error) {
  if (validating)
    return true;
  try {
    if (surface != shownSurface_) {
      checked(visual_->SetContent(surface->content_.Get()), "Set wallpaper surface");
      const auto committed = composition_->Commit();
      if (FAILED(committed)) {
        visual_->SetContent(shownSurface_ ? shownSurface_->content_.Get() : nullptr);
        composition_->Commit();
        checked(committed, "Commit wallpaper surface");
      }
      readyComposition_.reset();
      shownSurface_ = surface;
    }
    return true;
  } catch (const std::exception &failure) {
    error = failure.what();
    return false;
  }
}

void Dx12Output::clearComposition() noexcept {
  if (visual_ && shownSurface_) {
    visual_->SetContent(nullptr);
    composition_->Commit();
    shownSurface_.reset();
  }
  readyComposition_.reset();
}

Microsoft::WRL::ComPtr<ID3D12CommandQueue> Dx12Output::reusableCompositionQueue() const noexcept {
  if (!boundSurface_ || !chain_ || signalFailed_ || !completion_ ||
      completion_->GetCompletedValue() != submitted_ || deviceLost())
    return {};
  return queue_;
}

void Dx12Output::initializeQueue(IDXGIAdapter1 *adapter, ID3D12CommandQueue *previousQueue) {
  retirement_ = std::make_unique<Retirement>();
  DXGI_ADAPTER_DESC1 desc{};
  checked(adapter->GetDesc1(&desc), "Read DX12 adapter");
  adapterName = desc.Description;
  adapterLuid = (uint64_t(uint32_t(desc.AdapterLuid.HighPart)) << 32) | desc.AdapterLuid.LowPart;
  // The host only queues completed worker frames. It never enqueues a GPU
  // wait on a worker. Validation returns ownership on the CPU and all actual
  // copies and Presents are serialized by the player. Only the DIRECT queue
  // is shared; each chain owns its own commands, surfaces, fences and slot.
  Ptr<ID3D12Device> owner;
  if (previousQueue && SUCCEEDED(previousQueue->GetDevice(IID_PPV_ARGS(&owner))) &&
      owner.Get() == device_.Get() && previousQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
    queue_ = previousQueue;
  if (!queue_) {
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    checked(device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_)), "Create output queue");
  }
  checked(
      device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)),
      "Create output allocator");
  checked(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr,
                                     IID_PPV_ARGS(&list_)),
          "Create output command list");
  checked(list_->Close(), "Close output command list");
  checked(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completion_)),
          "Create output completion fence");
  event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  removedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!event_ || !removedEvent)
    throw std::runtime_error("Cannot create output fence events");
  checked(completion_->SetEventOnCompletion(UINT64_MAX, removedEvent),
          "Arm D3D12 removal notification");
}

// Only this host creates a chain. Its back buffers are distinct from the
// shared offscreen texture even during detached first-frame validation.
Dx12Output::Setup Dx12Output::initializeCompositionChain(LUID adapterId, HANDLE surface,
    unsigned w, unsigned h, bool premultiplied, std::string &error, ID3D12CommandQueue *previousQueue) {
  try {
    Ptr<IDXGIFactory4> factory;
    Ptr<IDXGIAdapter1> adapter;
    checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
    checked(factory->EnumAdapterByLuid(adapterId, IID_PPV_ARGS(&adapter)), "Find host composition adapter");
    const auto deviceResult = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_));
    if (deviceResult == DXGI_ERROR_UNSUPPORTED) {
      error = "Host adapter does not support D3D12 (0x887A0004)";
      return Setup::UnsupportedAdapter;
    }
    checked(deviceResult, "Create host composition device");
    initializeQueue(adapter.Get(), previousQueue);
    Ptr<IDXGIFactoryMedia> media;
    Ptr<IDXGISwapChain1> chain;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = w;
    desc.Height = h;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = premultiplied ? DXGI_ALPHA_MODE_PREMULTIPLIED : DXGI_ALPHA_MODE_IGNORE;
    HRESULT hr = factory.As(&media);
    if (SUCCEEDED(hr)) {
      hr = media->CreateSwapChainForCompositionSurfaceHandle(queue_.Get(), surface, &desc, nullptr, &chain);
      if ((hr == DXGI_ERROR_INVALID_CALL || hr == DXGI_ERROR_UNSUPPORTED || hr == E_INVALIDARG) &&
          previousQueue && queue_.Get() == previousQueue && !deviceLost()) {
        // Preserve the original route if this driver needs a dedicated queue.
        chain.Reset();
        D3D12_COMMAND_QUEUE_DESC dedicated{};
        checked(device_->CreateCommandQueue(&dedicated, IID_PPV_ARGS(queue_.ReleaseAndGetAddressOf())),
                "Create dedicated output queue");
        hr = media->CreateSwapChainForCompositionSurfaceHandle(queue_.Get(), surface, &desc, nullptr, &chain);
      }
    }
    if (FAILED(hr)) {
      char detail[128]{};
      snprintf(detail, sizeof(detail), "Host composition setup (HRESULT 0x%08lX) last_phase=D3D12SwapChain", hr);
      error = detail;
      if (deviceLost() || hr == E_ACCESSDENIED || hr == DXGI_ERROR_ACCESS_DENIED ||
          hr == DXGI_ERROR_WAIT_TIMEOUT || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_REMOVED ||
          hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
        return Setup::Failed;
      return Setup::SurfaceFailure;
    }
    checked(chain.As(&chain_), "Open host composition chain");
    boundSurface_ = surface;
    return resize(w, h, error) ? Setup::Ready : Setup::Failed;
  } catch (const std::exception &failure) {
    error = failure.what();
    return Setup::Failed;
  }
}

bool Dx12Output::initialize(HWND window, unsigned w, unsigned h, bool warp,
                            GpuPreference preference, std::string &error) {
  try {
    Ptr<IDXGIFactory6> factory;
    checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
    Ptr<IDXGIAdapter1> adapter;
    if (warp) {
      checked(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "Select D3D12 WARP adapter");
      checked(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_)),
              "Create D3D12 WARP device");
    } else {
      auto order = preference == GpuPreference::Discrete ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE
                                                         : DXGI_GPU_PREFERENCE_MINIMUM_POWER;
      for (UINT i = 0; SUCCEEDED(factory->EnumAdapterByGpuPreference(
               i, order, IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf())));
           ++i) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(
                D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_))))
          break;
      }
      if (!device_)
        throw std::runtime_error("No compatible Direct3D 12 graphics adapter");
    }
    initializeQueue(adapter.Get());
    width = w;
    height = h;
    if (window)
      return attachSharedWindow(window, error);
    return resize(w, h, error);
  } catch (const std::exception &e) {
    error = e.what();
    return false;
  }
}
bool Dx12Output::attachSharedWindow(HWND window, std::string &error, bool failAfterBinding) {
  try {
    Ptr<IDXGIFactory2> factory;
    checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create swap chain factory");
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    Ptr<IDXGISwapChain1> base;
    checked(factory->CreateSwapChainForHwnd(queue_.Get(), window, &desc, nullptr, nullptr, &base),
            "Create D3D12 swap chain");
    checked(base.As(&chain_), "Get D3D12 swap chain");
    if (failAfterBinding)
      throw std::runtime_error("Diagnostic failure after binding wallpaper swap chain");
    factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
    checked(chain_->SetMaximumFrameLatency(1), "Set D3D12 frame latency");
    frameReady = chain_->GetFrameLatencyWaitableObject();
    if (!frameReady)
      throw std::runtime_error("Cannot get D3D12 swap-chain frame latency event");
    // Binding precedes the final activation checks. Retire the offscreen
    // candidate here. Only the player's approved next frame may present.
    return resize(width, height, error);
  } catch (const std::exception &failure) {
    error = failure.what();
    return false;
  }
}
bool Dx12Output::resize(unsigned w, unsigned h, std::string &error) {
  try {
    if (!w || !h || w > 16384 || h > 16384)
      throw std::runtime_error("Invalid D3D12 output dimensions");
    if (composes()) {
      width = w;
      height = h;
      return true;
    }
    waitFor(completion_.Get(), submitted_, event_);
    // A newly attached HWND chain can still have the old offscreen buffer
    // at this size. Only reuse an existing offscreen target while detached.
    if (!chain_ && buffers_[0] && width == w && height == h)
      return true;
    readback_.Reset();
    for (auto &buffer : buffers_)
      buffer.Reset();
    if (chain_) {
      DXGI_SWAP_CHAIN_DESC1 actual{};
      checked(chain_->GetDesc1(&actual), "Inspect D3D12 swap chain");
      if (actual.Width != w || actual.Height != h)
        checked(chain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN,
                                      actual.Flags),
                "Resize D3D12 swap chain");
      for (UINT i = 0; i < 2; ++i)
        checked(chain_->GetBuffer(i, IID_PPV_ARGS(&buffers_[i])), "Acquire D3D12 swap buffer");
    } else {
      auto memory = heap(D3D12_HEAP_TYPE_DEFAULT);
      D3D12_RESOURCE_DESC d{};
      d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      d.Width = w;
      d.Height = h;
      d.DepthOrArraySize = d.MipLevels = 1;
      d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      d.SampleDesc.Count = 1;
      checked(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &d,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&buffers_[0])),
              "Create D3D12 offscreen output");
    }
    width = w;
    height = h;
    return true;
  } catch (const std::exception &e) {
    width = height = 0;
    error = e.what();
    return false;
  }
}
ID3D12Resource *Dx12Output::target() {
  return buffers_[chain_ ? chain_->GetCurrentBackBufferIndex() : 0].Get();
}
void Dx12Output::resetCompletedCommands() {
  checked(allocator_->Reset(), "Reset output allocator");
  checked(list_->Reset(allocator_.Get(), nullptr), "Reset output command list");
}
void Dx12Output::submit(ID3D12Fence *handoff, UINT64 value) {
  checked(list_->Close(), "Close output commands");
  const auto completionValue = ++submitted_;
  ID3D12CommandList *commands[] = {list_.Get()};
  queue_->ExecuteCommandLists(1, commands);
  const auto returned = handoff ? queue_->Signal(handoff, value) : S_OK;
  const auto signalled = queue_->Signal(completion_.Get(), completionValue);
  signalFailed_ = FAILED(signalled);
  checked(signalled, "Signal output completion");
  checked(returned, "Return texture to wallpaper worker");
}
FrameHandoff Dx12Output::transferFrame(ID3D12Resource *src, ID3D12Fence *fence, UINT64 done,
                                      bool discard, WaitMode mode) {
  const bool copy = !validating && !discard;
  // A crashed worker must never leave an indefinite Wait on the host queue.
  // Both fences are monotonic. Poll once, before touching in-flight resources.
  if (mode == WaitMode::Poll) {
    if (!complete(fence, done) || (copy && !complete(completion_.Get(), submitted_)))
      return FrameHandoff::Pending;
  } else {
    waitFor(fence, done, event_);
    if (copy)
      waitFor(completion_.Get(), submitted_, event_);
  }
  if (copy) {
    resetCompletedCommands();
    inFlightFence_ = fence;
    inFlightSurface_ = src;
    auto *dest = target();
    const D3D12_RESOURCE_BARRIER before[] = {
        transition(src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(dest, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
    list_->ResourceBarrier(2, before);
    list_->CopyResource(dest, src);
    const D3D12_RESOURCE_BARRIER after[] = {
        transition(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON),
        transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON)};
    list_->ResourceBarrier(2, after);
    submit(fence, done + 1);
    copyReady_ = true;
  } else {
    copyReady_ = false;
    // No host queue references this frame. CPU may return its ownership.
    checked(fence->Signal(done + 1), "Return validated texture to wallpaper worker");
  }
  return FrameHandoff::Completed;
}
bool Dx12Output::copyFrame(ID3D12Resource *src, ID3D12Fence *fence, UINT64 done,
                           std::string &error, bool discard) {
  try {
    return transferFrame(src, fence, done, discard, WaitMode::Block) == FrameHandoff::Completed;
  } catch (const std::exception &e) {
    error = e.what();
    return false;
  }
}
FrameHandoff Dx12Output::pollFrame(ID3D12Resource *src, ID3D12Fence *fence, UINT64 done,
                                  std::string &error, bool discard) {
  try {
    return transferFrame(src, fence, done, discard, WaitMode::Poll);
  } catch (const std::exception &failure) {
    error = failure.what();
    return FrameHandoff::Failed;
  }
}
bool Dx12Output::queueComposition(const std::shared_ptr<Dx12Output> &frame, std::string &error) {
  readyComposition_.reset();
  if (!shownSurface_ || !frame || !frame->copyReady_ || frame->boundSurface_ != shownSurface_->handle()) {
    error = "Wallpaper frame does not belong to the attached composition surface";
    return false;
  }
  readyComposition_ = frame;
  return true;
}
HRESULT Dx12Output::present(const SubmitFrame &submit) {
  if (composes()) {
    const auto frame = readyComposition_.lock();
    readyComposition_.reset();
    if (!shownSurface_ || !frame || frame->boundSurface_ != shownSurface_->handle())
      return DXGI_ERROR_INVALID_CALL;
    return frame->present(submit);
  }
  if (boundSurface_) {
    if (!copyReady_) return DXGI_ERROR_INVALID_CALL;
    copyReady_ = false;
  }
  return chain_ ? submit(chain_.Get()) : S_OK;
}
bool Dx12Output::saveFrame(const std::filesystem::path &path, std::string &error) {
  return readFrame([&](UINT pitch, BYTE *pixels) {
    return saveRgbaFrame(path, width, height, pitch, pixels, error);
  }, error);
}
bool Dx12Output::readFrame(const FrameReader &read, std::string &error) {
  if (chain_ || composes()) {
    error = "D3D12 readback requires offscreen output";
    return false;
  }
  return readTarget(read, error);
}
bool Dx12Output::readTarget(const FrameReader &read, std::string &error) {
  try {
    auto *source = target();
    const auto desc = source->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    // The same queue completion protects copies and readbacks. Reuse the
    // staging buffer only after confirming the previous transfer.
    if (!readback_) {
      auto memory = heap(D3D12_HEAP_TYPE_READBACK);
      D3D12_RESOURCE_DESC buffer{};
      buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      buffer.Width = total;
      buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
      buffer.SampleDesc.Count = 1;
      buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      checked(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &buffer,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&readback_)),
              "Create D3D12 readback");
    }
    waitFor(completion_.Get(), submitted_, event_);
    resetCompletedCommands();
    const auto before = transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list_->ResourceBarrier(1, &before);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = readback_.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = source;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    const auto after = transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    list_->ResourceBarrier(1, &after);
    submit();
    waitFor(completion_.Get(), submitted_, event_);
    auto readback = std::move(readback_);
    void *pixels = nullptr;
    D3D12_RANGE range{0, SIZE_T(total)};
    checked(readback->Map(0, &range, &pixels), "Map D3D12 readback");
    const bool ok = read(footprint.Footprint.RowPitch, static_cast<BYTE *>(pixels));
    D3D12_RANGE none{};
    readback->Unmap(0, &none);
    // A reader may resize the output or perform a nested read.
    if (!readback_ && !chain_ && width == desc.Width && height == desc.Height)
      readback_ = std::move(readback);
    return ok;
  } catch (const std::exception &e) {
    error = e.what();
    return false;
  }
}
bool PlayerOutput::initialize(HWND window, unsigned w, unsigned h, bool offscreen,
                              std::string &error, bool hardware, GpuPreference preference,
                              bool use12, bool allowComposition) {
  releaseResources();
  result_ = S_OK;
  if (!use12)
    return NativeRenderer::initialize(window, w, h, offscreen, error, hardware, preference);
  if (!offscreen && allowComposition) {
    auto composed = std::make_unique<Dx12Output>();
    std::string unavailable;
    if (composed->initializeComposition(window, w, h, preference, unavailable)) {
      dx12_ = std::move(composed);
      return true;
    }
  }
  auto next = std::make_unique<Dx12Output>();
  if (!next->initialize(offscreen ? nullptr : window, w, h, offscreen && !hardware, preference,
                        error))
    return false;
  dx12_ = std::move(next);
  return true;
}
bool PlayerOutput::retargetDesktop11(HWND window, std::string &error, bool foreground) {
  if (!device() || !IsWindow(window)) {
    error = "Invalid D3D11 wallpaper composition window";
    return false;
  }
  if (desktopChain_ && desktopWindow_ == window)
    return true;
  try {
    auto composition = desktopDevice_;
    auto chain = desktopChain_;
    if (!chain) {
      Microsoft::WRL::ComPtr<IDXGIDevice> adapterDevice;
      Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
      Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
      checked(device()->QueryInterface(IID_PPV_ARGS(&adapterDevice)), "Get D3D11 DXGI device");
      checked(adapterDevice->GetAdapter(&adapter), "Get D3D11 wallpaper adapter");
      checked(adapter->GetParent(IID_PPV_ARGS(&factory)), "Get D3D11 wallpaper factory");
      DXGI_SWAP_CHAIN_DESC1 desc{};
      desc.Width = width();
      desc.Height = height();
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      desc.BufferCount = 2;
      desc.Scaling = DXGI_SCALING_STRETCH;
      desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
      desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
      checked(factory->CreateSwapChainForComposition(device(), &desc, nullptr, &chain),
              "Create D3D11 transparent wallpaper swap chain");
      checked(DCompositionCreateDevice2(nullptr, IID_PPV_ARGS(&composition)),
              "Create D3D11 wallpaper composition device");
    }
    Microsoft::WRL::ComPtr<IDCompositionTarget> target;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> visual;
    checked(composition->CreateTargetForHwnd(window, foreground, &target), "Bind D3D11 wallpaper window");
    checked(composition->CreateVisual(&visual), "Create D3D11 wallpaper visual");
    checked(visual->SetContent(chain.Get()), "Attach D3D11 wallpaper swap chain");
    checked(target->SetRoot(visual.Get()), "Set D3D11 wallpaper visual");
    checked(composition->Commit(), "Commit D3D11 wallpaper visual");
    if (desktopTarget_ && IsWindow(desktopWindow_)) {
      desktopTarget_->SetRoot(nullptr);
      composition->Commit();
    }
    if (!desktopChain_) {
      desktopWidth_ = width();
      desktopHeight_ = height();
    }
    desktopChain_ = std::move(chain);
    desktopDevice_ = std::move(composition);
    desktopTarget_ = std::move(target);
    desktopWindow_ = window;
    result_ = S_OK;
    return true;
  } catch (const std::exception &e) {
    error = e.what();
    return false;
  }
}

void PlayerOutput::clearDesktop11() noexcept {
  if (desktopTarget_ && IsWindow(desktopWindow_)) {
    desktopTarget_->SetRoot(nullptr);
    desktopDevice_->Commit();
  }
  desktopTarget_.Reset();
  desktopDevice_.Reset();
  desktopChain_.Reset();
  desktopWindow_ = nullptr;
}

bool PlayerOutput::present(std::string &error, const SubmitFrame &submit) {
  if (!dx12_ && !desktopChain_)
    return NativeRenderer::present(error, submit);
  if (dx12_) {
    result_ = dx12_->present(submit);
  } else {
    if (desktopWidth_ != width() || desktopHeight_ != height()) {
      result_ = desktopChain_->ResizeBuffers(0, width(), height(), DXGI_FORMAT_UNKNOWN, 0);
      if (FAILED(result_)) {
        error = "D3D11 wallpaper composition resize failed (" + std::to_string(result_) + ")";
        return false;
      }
      desktopWidth_ = width();
      desktopHeight_ = height();
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> target;
    result_ = desktopChain_->GetBuffer(0, IID_PPV_ARGS(&target));
    if (SUCCEEDED(result_)) {
      context()->CopyResource(target.Get(), outputTexture());
      result_ = submit(desktopChain_.Get());
    }
  }
  if (presentPending()) {
    ++busy_;
    return true;
  }
  if (FAILED(result_)) {
    error = std::string(dx12_ ? "D3D12" : "D3D11 wallpaper composition") +
            " present failed (" + std::to_string(result_) + ")";
    return false;
  }
  ++completed_;
  return true;
}
bool PlayerOutput::validateFrame(const std::function<bool()> &draw, std::string &error) {
  if (!dx12_)
    return NativeRenderer::validateFrame(draw, error);
  dx12_->validating = true;
  struct Reset {
    bool &flag;
    ~Reset() { flag = false; }
  } reset{dx12_->validating};
  return draw();
}
} // namespace action75
