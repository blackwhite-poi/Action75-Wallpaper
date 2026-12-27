#include "NativePluginWorker12.h"
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

using namespace action75::worker;
static void require(bool ok, const char *why) {
  if (!ok) throw std::runtime_error(why);
}

static void checkSamples(unsigned width, unsigned height, unsigned padding) {
  using action75::PreviewPixels;
  const unsigned pitch = width * 4 + padding;
  std::vector<BYTE> pixels(size_t(height) * pitch);
  unsigned rng = 17;
  for (auto &component : pixels) {
    rng = rng * 1664525u + 1013904223u;
    component = static_cast<BYTE>(rng >> 24);
  }
  auto out = std::make_unique<PreviewPixels>();
  out->sample(pixels.data(), pitch, width, height);
  for (unsigned y = 0; y < PreviewPixels::Height; ++y)
    for (unsigned x = 0; x < PreviewPixels::Width; ++x) {
      const auto pixel = [&](unsigned dx, unsigned dy) {
        const auto sx = (4 * x + dx) * width / (4 * PreviewPixels::Width);
        const auto sy = (4 * y + dy) * height / (4 * PreviewPixels::Height);
        return pixels.data() + size_t(sy) * pitch + 4 * sx;
      };
      const auto a = pixel(1, 1), b = pixel(3, 1), c = pixel(1, 3), d = pixel(3, 3);
      for (unsigned i = 0; i < 4; ++i)
        require(((out->rgba[y][x] >> (8 * i)) & 255) == unsigned(a[i] + b[i] + c[i] + d[i]) / 4,
                "preview channel differs from scalar four-point sample");
    }
}

// Actual WARP shared texture and handoff fence, no HWND and no visible swap chain.
int main() try {
  checkSamples(1920, 720, 0);
  checkSamples(1920, 713, 12);
  checkSamples(768, 288, 20);
  checkSamples(1366, 768, 8);
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter> warp;
  ComPtr<ID3D12Device> device;
  require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
          SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) &&
          SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))), "WARP");
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = 65; // Nontrivial readback row pitch.
  desc.Height = 32;
  desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> texture;
  ComPtr<ID3D12Fence> fence;
  Handle surface, sync;
  require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture))) &&
          SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) &&
          SUCCEEDED(device->CreateSharedHandle(texture.Get(), nullptr, GENERIC_ALL, nullptr, &surface.value)) &&
          SUCCEEDED(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &sync.value)),
          "shared target");
  auto msg = std::make_unique<Mailbox>();
  WorkerTarget12 worker;
  require(SUCCEEDED(worker.initialize(warp.Get(), surface.value, sync.value, 65, 32, *msg)), "shared worker");
  A75Wallpaper12 api{};
  api.render = [](void *, const A75Frame12 *frame) -> int32_t {
    const float color[] = {frame->seconds == 1 ? 1.f : 0.f, frame->seconds == 2 ? 1.f : 0.f,
                           frame->seconds == 3 ? 1.f : 0.f, 1.f};
    frame->commands->ClearRenderTargetView(frame->rtv, color, 0, nullptr);
    return frame->seconds == 3 ? -1 : frame->seconds == 4 ? 40 : 0;
  };
  auto draw = [&](unsigned number, unsigned request) {
    msg->seconds = number;
    msg->previewRequested = request;
    msg->signalValue = msg->waitValue + 1;
    require(SUCCEEDED(worker.render(*msg, api, nullptr)), "render");
    // A current-frame preview must have finished inside render, before the
    // scene loop arms its timeout. An extra finish here could hide a bug.
    if (msg->previewReady != 1)
      require(SUCCEEDED(worker.finish()), "finish render");
    require(fence->GetCompletedValue() == msg->signalValue, "wrong completion fence");
    msg->waitValue = msg->signalValue + 1;
    require(SUCCEEDED(fence->Signal(msg->waitValue)), "return target");
  };
  draw(1, 2);
  require(!msg->previewReady, "moving frame waited for synchronous readback");
  draw(2, 1);
  require(msg->previewReady == 2 && msg->previewPixels.rgba[287][767] == 0xff0000ff,
          "delayed red shared preview missing");
  draw(3, 1);
  require(msg->previewReady == 1 && msg->previewPixels.rgba[0][0] == 0xffff0000,
          "idle scene failed to return final blue preview");
  require(worker.releaseIdlePreview() && !worker.releaseIdlePreview(), "idle readback not retired exactly once");
  require(msg->previewPixels.rgba[0][0] == 0xffff0000, "published pixels depended on readback");
  draw(1, 2);
  require(!worker.releaseIdlePreview(), "discarded a pending preview");
  draw(2, 1);
  require(msg->previewReady == 2 && msg->previewPixels.rgba[0][0] == 0xff0000ff,
          "failed to recreate trimmed preview");
  draw(4, 1);
  require(msg->delay == 40 && msg->previewReady == 1 && worker.releaseIdlePreview() &&
          !worker.releaseIdlePreview() && msg->previewPixels.rgba[0][0] == 0xff000000,
          "paced preview was not complete and independently releasable");
  draw(4, 1);
  require(msg->previewReady == 1 && msg->previewPixels.rgba[0][0] == 0xff000000,
          "paced preview did not resume after trim");
  draw(4, 0);
  require(!msg->previewReady && !worker.releaseIdlePreview(), "disabled subscription retained readback");
  worker.retire();
  std::cout << "WARP shared DX12 delayed, idle and unsubscribed preview passed\n";
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
