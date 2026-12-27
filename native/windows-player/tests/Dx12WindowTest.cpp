#include "Dx12Output.h"
#include <array>
#include <cstdio>
#include <string>
#include <chrono>
#include <exception>
#include <thread>
#include <string_view>

using Microsoft::WRL::ComPtr;
using action75::Dx12Output;
using action75::FrameHandoff;

namespace action75 {
struct Dx12OutputTestAccess {
  static bool queueReuse(Dx12Output &window, std::string &error);
  static bool expectPresents(Dx12Output &output, UINT expected, std::string &error) {
    UINT actual = 0;
    if (!output.chain_ || FAILED(output.chain_->GetLastPresentCount(&actual))) {
      error = "Cannot read shared window present count";
      return false;
    }
    std::printf("Shared window Present count %u, expected %u\n", actual, expected);
    if (actual == expected) return true;
    error = "Shared window presented outside an approved frame";
    return false;
  }
  static UINT64 copies(const Dx12Output &output) { return output.submitted_; }
  static ID3D12CommandQueue *queue(Dx12Output &output) { return output.queue_.Get(); }
  static ID3D12Fence *completion(Dx12Output &output) { return output.completion_.Get(); }
  static HANDLE event(Dx12Output &output) { return output.event_; }
  static ID3D12Resource *pixels(Dx12Output &output) { return output.readback_.Get(); }
  static constexpr unsigned maxQueues = Dx12Output::maxQueues_;
  static void missingSignal(Dx12Output &output) {
    ++output.submitted_;
    output.signalFailed_ = true;
  }
  static auto resources(Dx12Output &output) {
    return std::array<ComPtr<IUnknown>, 8>{output.queue_, output.allocator_, output.list_,
        output.completion_, output.inFlightFence_, output.inFlightSurface_, output.buffers_[0],
        output.device_};
  }
};
}

static bool frame(Dx12Output& output, std::string& error) {
  ID3D12Device* device = output.device();
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC tex{};
  tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  tex.Width = output.width;
  tex.Height = output.height;
  tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
  ComPtr<ID3D12Resource> source;
  ComPtr<ID3D12Fence> fence;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&source))) ||
      FAILED(device->CreateFence(1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
    error = "Create test source or fence";
    return false;
  }
  if (!output.copyFrame(source.Get(), fence.Get(), 1, error))
    return false;
  const HRESULT hr = output.present();
  std::printf("%ux%u Present HRESULT 0x%08lx\n", output.width, output.height, static_cast<unsigned long>(hr));
  if (hr != S_OK && hr != DXGI_STATUS_OCCLUDED) {
    error = "Unable to present on private desktop";
    return false;
  }
  HANDLE completed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  const bool returned = completed && SUCCEEDED(fence->SetEventOnCompletion(2, completed)) &&
                        WaitForSingleObject(completed, 2000) == WAIT_OBJECT_0;
  if (completed) CloseHandle(completed);
  if (!returned) error = "Output did not return ownership of the source texture";
  return returned;
}

// CPU signalling a real WARP fence makes the delayed dependency deterministic
// without stressing the GPU or relying on display timing.
static bool waitFence(ID3D12Fence *fence, UINT64 value) {
  HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  const bool ok = ready && SUCCEEDED(fence->SetEventOnCompletion(value, ready)) &&
                  WaitForSingleObject(ready, 2000) == WAIT_OBJECT_0 &&
                  fence->GetCompletedValue() == value;
  if (ready) CloseHandle(ready);
  return ok;
}

static ComPtr<ID3D12Resource> solid(Dx12Output &output, const float (&color)[4]) {
  auto *device = output.device();
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC texture{};
  texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  texture.Width = output.width;
  texture.Height = output.height;
  texture.DepthOrArraySize = texture.MipLevels = texture.SampleDesc.Count = 1;
  texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> source;
  ComPtr<ID3D12DescriptorHeap> views;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> commands;
  ComPtr<ID3D12Fence> finished;
  D3D12_DESCRIPTOR_HEAP_DESC desc{};
  desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  desc.NumDescriptors = 1;
  D3D12_COMMAND_QUEUE_DESC queueDesc{};
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&source))) ||
      FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&views))) ||
      FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
      FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
      FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                      IID_PPV_ARGS(&commands))) ||
      FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&finished))))
    return {};
  auto rtv = views->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(source.Get(), nullptr, rtv);
  commands->ClearRenderTargetView(rtv, color, 0, nullptr);
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON};
  commands->ResourceBarrier(1, &barrier);
  if (FAILED(commands->Close())) return {};
  ID3D12CommandList *lists[] = {commands.Get()};
  queue->ExecuteCommandLists(1, lists);
  if (FAILED(queue->Signal(finished.Get(), 1)) || !waitFence(finished.Get(), 1)) return {};
  return source;
}

static bool hasColor(Dx12Output &output, BYTE red, BYTE blue, std::string &error) {
  return output.readFrame([&](UINT pitch, BYTE *pixels) {
    for (unsigned y = 0; y < output.height; ++y) {
      for (unsigned x = 0; x < output.width; ++x) {
        const auto *p = pixels + y * pitch + x * 4;
        if (p[0] != red || p[1] != 0 || p[2] != blue || p[3] != 255) return false;
      }
    }
    return true;
  }, error);
}

bool action75::Dx12OutputTestAccess::queueReuse(Dx12Output &window, std::string &error) try {
  // Use the real WARP swap chain before its first frame. The surface handle
  // is only an identity marker here; no desktop composition support is needed.
  if (window.reusableCompositionQueue()) {
    error = "An ordinary window exposed its queue for composition";
    return false;
  }
  window.boundSurface_ = window.event_;
  auto reusable = window.reusableCompositionQueue();
  ComPtr<IDXGISwapChain3> chain;
  chain.Swap(window.chain_);
  const auto unbound = window.reusableCompositionQueue();
  chain.Swap(window.chain_);
  ComPtr<ID3D12Fence> fence;
  fence.Swap(window.completion_);
  const auto missing = window.reusableCompositionQueue();
  fence.Swap(window.completion_);
  ++window.submitted_;
  const auto busy = window.reusableCompositionQueue();
  --window.submitted_;
  window.signalFailed_ = true;
  const auto failed = window.reusableCompositionQueue();
  window.signalFailed_ = false;
  window.boundSurface_ = nullptr;
  if (!reusable || reusable.Get() != window.queue_.Get() || unbound || missing || busy || failed) {
    error = "DX12 composition queue eligibility ignored chain or completion state";
    return false;
  }

  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter1> adapter;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
      FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))) {
    error = "Cannot enumerate the WARP adapter for queue reuse";
    return false;
  }
  Dx12Output next;
  next.device_ = window.device_;
  next.initializeQueue(adapter.Get(), reusable.Get());
  if (next.queue_.Get() != reusable.Get() || !next.allocator_ || !next.list_ || !next.completion_ ||
      next.allocator_.Get() == window.allocator_.Get() || next.list_.Get() == window.list_.Get() ||
      next.completion_.Get() == window.completion_.Get() || next.event_ == window.event_ ||
      next.removedEvent == window.removedEvent) {
    error = "DX12 queue reuse failed to isolate per-output commands, fences or events";
    return false;
  }
  if (!next.resize(16, 16, error)) return false;
  constexpr float red[]{1, 0, 0, 1};
  auto source = solid(next, red);
  ComPtr<ID3D12Fence> handoff;
  if (!source || FAILED(next.device()->CreateFence(1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&handoff))) ||
      !next.copyFrame(source.Get(), handoff.Get(), 1, error) || !waitFence(handoff.Get(), 2) ||
      !hasColor(next, 255, 0, error) || !next.submitted_ ||
      next.completion_->GetCompletedValue() != next.submitted_ ||
      window.completion_->GetCompletedValue() != 0 || window.submitted_ != 0) {
    error = "Shared queue copy altered the original output or lost pixels: " + error;
    return false;
  }

  D3D12_COMMAND_QUEUE_DESC desc{};
  desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
  ComPtr<ID3D12CommandQueue> copy;
  if (FAILED(window.device()->CreateCommandQueue(&desc, IID_PPV_ARGS(&copy)))) {
    error = "Cannot create WARP copy queue";
    return false;
  }
  Dx12Output fallback;
  fallback.device_ = window.device_;
  fallback.initializeQueue(adapter.Get(), copy.Get());
  if (!fallback.queue_ || fallback.queue_.Get() == copy.Get() ||
      fallback.queue_->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
    error = "A non-DIRECT queue bypassed dedicated queue fallback";
    return false;
  }
  std::printf("DX12 WARP composition queue reuse, independent commands and fallback passed\n");
  return true;
} catch (const std::exception &failure) {
  error = failure.what();
  return false;
}

static bool preparedWindow(HWND window, bool warp, bool approved, std::string &error) {
  using Probe = action75::Dx12OutputTestAccess;
  Dx12Output output;
  if (!output.initialize(nullptr, 640, 360, warp, action75::GpuPreference::Integrated, error))
    return false;
  constexpr float red[]{1, 0, 0, 1};
  auto source = solid(output, red);
  ComPtr<ID3D12Fence> fence;
  if (!source || FAILED(output.device()->CreateFence(1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
      !output.copyFrame(source.Get(), fence.Get(), 1, error) || !waitFence(fence.Get(), 2) ||
      !hasColor(output, 255, 0, error))
    return false;
  const auto before = Probe::copies(output);
  if (!output.attachSharedWindow(window, error) || !Probe::expectPresents(output, 0, error))
    return false;
  if (Probe::copies(output) != before) {
    error = "Binding copied the unapproved candidate into a swap buffer";
    return false;
  }
  // A failed post-attachment recheck retires the candidate right here.
  if (!approved) return true;
  return output.frameReady && frame(output, error) && Probe::expectPresents(output, 1, error);
}

static bool delayedFence(std::string &error) {
  using Clock = std::chrono::steady_clock;
  Dx12Output output;
  if (!output.initialize(nullptr, 16, 16, true, action75::GpuPreference::Integrated, error)) return false;
  constexpr float red[]{1, 0, 0, 1}, blue[]{0, 0, 1, 1};
  auto sourceBlue = solid(output, blue), sourceRed = solid(output, red);
  ComPtr<ID3D12Fence> initial;
  if (!sourceBlue || !sourceRed ||
      FAILED(output.device()->CreateFence(1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&initial))) ||
      !output.copyFrame(sourceBlue.Get(), initial.Get(), 1, error) ||
      !waitFence(initial.Get(), 2) || !hasColor(output, 0, 255, error))
    return false;

  for (bool discard : {false, true}) {
    ComPtr<ID3D12Fence> late;
    if (FAILED(output.device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&late)))) return false;
    auto *source = discard ? sourceBlue.Get() : sourceRed.Get();
    HRESULT signalled = E_PENDING;
    std::thread signal([late, &signalled] {
      Sleep(250);
      signalled = late->Signal(1);
    });
    const auto start = Clock::now();
    const auto first = output.pollFrame(source, late.Get(), 1, error, discard);
    const auto delay = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    // Join the bounded helper before reporting any failure.
    bool pending = first == FrameHandoff::Pending && delay < 120 && late->GetCompletedValue() == 0;
    double maxPoll = delay;
    for (int i = 0; pending && i < 4; ++i) {
      const auto before = Clock::now();
      const auto more = output.pollFrame(source, late.Get(), 1, error, discard);
      const double ms = std::chrono::duration<double, std::milli>(Clock::now() - before).count();
      if (ms > maxPoll) maxPoll = ms;
      pending = more == FrameHandoff::Pending && ms <= 60 && late->GetCompletedValue() == 0;
      Sleep(5);
    }
    if (pending)
      pending = hasColor(output, discard ? 255 : 0, discard ? 0 : 255, error);
    signal.join();
    if (!pending || maxPoll > 60) {
      error = "Unsignalled GPU fence blocked or changed output: " + std::to_string(maxPoll) + " ms";
      return false;
    }
    if (FAILED(signalled) || late->GetCompletedValue() != 1) return false;
    const auto completeStart = Clock::now();
    auto result = FrameHandoff::Pending;
    do {
      result = output.pollFrame(source, late.Get(), 1, error, discard);
      if (result == FrameHandoff::Pending) Sleep(5);
    } while (result == FrameHandoff::Pending && Clock::now() - completeStart < std::chrono::seconds(1));
    if (result != FrameHandoff::Completed || !waitFence(late.Get(), 2) || !hasColor(output, 255, 0, error))
      return false;
    std::printf("DX12 late fence %s: first poll %.3fms, max of five %.3fms, exact RGBA/ownership passed\n",
                discard ? "discard" : "copy", delay, maxPoll);
  }
  return true;
}

static ULONG references(IUnknown *object) {
  object->AddRef();
  return object->Release();
}

// Keep independent test references even on failure: an early host release
// must be observable without letting WARP consume a dangling texture.
static bool delayedDestruction(std::string &error) {
  using Probe = action75::Dx12OutputTestAccess;
  auto output = std::make_unique<Dx12Output>();
  if (!output->initialize(nullptr, 16, 16, true, action75::GpuPreference::Integrated, error)) return false;
  constexpr float red[]{1, 0, 0, 1};
  auto source = solid(*output, red);
  ComPtr<ID3D12Fence> gate, handoff;
  auto *device = output->device();
  if (!source || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
      FAILED(device->CreateFence(1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&handoff))) ||
      FAILED(Probe::queue(*output)->Wait(gate.Get(), 1))) return false;
  if (!output->copyFrame(source.Get(), handoff.Get(), 1, error)) {
    gate->Signal(1);
    return false;
  }
  auto held = Probe::resources(*output);
  auto *completion = Probe::completion(*output);
  const auto countsNow = [&] {
    std::array<ULONG, 8> counts{};
    for (size_t i = 0; i != held.size(); ++i) counts[i] = references(held[i].Get());
    return counts;
  };
  const auto before = countsNow();
  HANDLE stale = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), Probe::event(*output), GetCurrentProcess(), &stale,
                       EVENT_MODIFY_STATE, FALSE, 0)) {
    gate->Signal(1);
    return false;
  }
  const auto start = GetTickCount64();
  output.reset();
  const auto elapsed = GetTickCount64() - start;
  // Simulate an old registration waking this wait before its own fence.
  const bool woke = SetEvent(stale);
  CloseHandle(stale);
  if (elapsed < 1200) Sleep(static_cast<DWORD>(1200 - elapsed));
  const auto delayed = countsNow();
  const bool pending = completion->GetCompletedValue() == 0 && handoff->GetCompletedValue() == 1;
  if (FAILED(gate->Signal(1)) || !waitFence(completion, 1)) return false;
  const auto deadline = GetTickCount64() + 2000;
  while (countsNow()[5] >= before[5] && GetTickCount64() < deadline) Sleep(5);
  const auto after = countsNow();
  std::printf("DX12 gated copy: destructor %llu ms, source refs %lu -> %lu -> %lu\n",
              elapsed, before[5], delayed[5], after[5]);
  if (!woke || !pending || before != delayed || elapsed >= 250 || after[5] >= before[5] ||
      handoff->GetCompletedValue() != 2) {
    error = "Copy retirement blocked, released early, or retained a completed copy";
    return false;
  }
  return true;
}

// Model ExecuteCommandLists followed by a failed Signal. A retry on the same
// queue must stay behind the gate, and a new output must not evict old work.
static bool stalledQueues(std::string &error) {
  using Probe = action75::Dx12OutputTestAccess;
  using action75::GpuPreference;
  std::array<ComPtr<ID3D12Fence>, Probe::maxQueues> completions;
  ComPtr<ID3D12Fence> gate;
  const auto fill = [&] {
    for (auto &completion : completions) {
      Dx12Output output;
      if (!output.initialize(nullptr, 16, 16, true, GpuPreference::Integrated, error)) return false;
      if (!gate && FAILED(output.device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))))
        return false;
      if (FAILED(Probe::queue(output)->Wait(gate.Get(), 1))) return false;
      Probe::missingSignal(output);
      completion = Probe::completion(output);
    }
    Dx12Output excess;
    std::string rejection;
    if (excess.initialize(nullptr, 16, 16, true, GpuPreference::Integrated, rejection) ||
        rejection.find("queue limit") == std::string::npos) return false;
    for (const auto &completion : completions)
      if (completion->GetCompletedValue() != 0) return false;
    return true;
  };
  const bool full = fill();
  if (gate && FAILED(gate->Signal(1))) return false;
  if (!full) {
    error = "Stalled queues exceeded retirement capacity or falsely completed: " + error;
    return false;
  }
  for (const auto &completion : completions)
    if (!waitFence(completion.Get(), 1)) return false;
  const auto deadline = GetTickCount64() + 2000;
  std::array<Dx12Output, Probe::maxQueues> recovered;
  for (auto &output : recovered) {
    while (!output.initialize(nullptr, 16, 16, true, GpuPreference::Integrated, error)) {
      if (error.find("queue limit") == std::string::npos || GetTickCount64() >= deadline) return false;
      Sleep(5);
    }
  }
  std::printf("DX12 stalled queue limit %u, all slots recovered after GPU signals\n", Probe::maxQueues);
  return true;
}

// Last test in this isolated WARP process. Do not remove a physical GPU.
static bool removedDuringReadback(std::string &error) {
  using Probe = action75::Dx12OutputTestAccess;
  auto output = std::make_unique<Dx12Output>();
  if (!output->initialize(nullptr, 16, 16, true, action75::GpuPreference::Integrated, error)) return false;
  ComPtr<ID3D12Device5> warp;
  ComPtr<ID3D12Fence> gate;
  if (FAILED(output->device()->QueryInterface(IID_PPV_ARGS(&warp))) ||
      FAILED(warp->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
      FAILED(Probe::queue(*output)->Wait(gate.Get(), 1))) return false;
  std::string timeout;
  if (output->readFrame([](UINT, BYTE *) { return true; }, timeout) ||
      timeout != "D3D12 frame did not complete" || !Probe::pixels(*output)) {
    gate->Signal(1);
    error = "Gated readback did not time out: " + timeout;
    return false;
  }
  ComPtr<ID3D12Resource> pixels = Probe::pixels(*output);
  ComPtr<ID3D12Fence> completion = Probe::completion(*output);
  const auto before = references(pixels.Get());
  output.reset();
  const auto pending = references(pixels.Get());
  warp->RemoveDevice();
  const auto deadline = GetTickCount64() + 2000;
  while (references(pixels.Get()) >= before && GetTickCount64() < deadline) Sleep(5);
  const auto after = references(pixels.Get());
  std::printf("DX12 WARP removal after timeout: staging refs %lu -> %lu -> %lu\n", before, pending, after);
  if (pending != before || after >= before || completion->GetCompletedValue() != UINT64_MAX) {
    error = "Readback released early or not retired on device removal";
    return false;
  }
  return true;
}

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--fence-only") {
    std::string error;
    const bool ok = delayedFence(error) && delayedDestruction(error) &&
                    stalledQueues(error) && removedDuringReadback(error);
    if (!ok) std::fprintf(stderr, "DX12 fence test: %s\n", error.c_str());
    return ok ? 0 : 1;
  }
  // The test never activates this desktop or routes the user's input to it.
  const auto name = L"Action75Dx12WindowTest-" + std::to_wstring(GetCurrentProcessId());
  HDESK original = GetThreadDesktop(GetCurrentThreadId());
  HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
  if (!desktop || !SetThreadDesktop(desktop)) return 1;
  HWND window = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Action75 DX12 output test",
                                 WS_POPUP | WS_VISIBLE, 0, 0, 640, 360, nullptr, nullptr, nullptr, nullptr);
  bool ok = false;
  std::string error;
  if (window) {
    Dx12Output output;
    ok = output.initialize(window, 640, 360, argc == 1, action75::GpuPreference::Integrated, error)
      && output.frameReady && (argc != 1 || action75::Dx12OutputTestAccess::queueReuse(output, error))
      && frame(output, error)
      && output.resize(800, 450, error) && frame(output, error);
  }
  if (window) DestroyWindow(window);
  for (bool approved : {false, true}) {
    if (!ok) break;
    window = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Prepared DX12 output test",
                             WS_POPUP | WS_VISIBLE, 0, 0, 640, 360, nullptr, nullptr, nullptr, nullptr);
    ok = window && preparedWindow(window, argc == 1, approved, error);
    if (window) DestroyWindow(window);
  }
  SetThreadDesktop(original);
  CloseDesktop(desktop);
  if (!ok) std::fprintf(stderr, "DX12 window test: %s\n", error.c_str());
  return ok ? 0 : 1;
}
