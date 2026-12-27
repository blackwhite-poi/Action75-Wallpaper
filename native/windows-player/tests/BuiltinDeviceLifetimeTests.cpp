#include "NativePluginWorker12.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <memory>
using namespace action75::worker;
static void check(bool ok,const char *why) { if(!ok)throw std::runtime_error(why); }
static int32_t __cdecl clearFrame(void *state, const A75Frame12 *frame) {
  auto &count = *static_cast<unsigned *>(state);
  ++count;
  const float color[4]{.2f,.4f,.6f,1};
  frame->commands->ClearRenderTargetView(frame->rtv,color,0,nullptr);
  return -1;
}
static void testPartialHandoffAndStaleFence(BuiltinDevice12 &lease, IDXGIFactory6 *factory,
                                               IDXGIAdapter *adapter, ID3D12Device *device,
                                               ID3D12CommandQueue *queue) {
  // Real Win32 auto-reset event signaled by an earlier registration cannot
  // authorize a new, still incomplete numerical fence.
  ComPtr<ID3D12Fence> staleFence;
  check(SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&staleFence))),"stale fence");
  Handle wake(CreateEventW(nullptr,FALSE,TRUE,nullptr));
  check(wake.value && waitForFenceCompletion(staleFence.Get(),wake.value,2,30)==DXGI_ERROR_WAIT_TIMEOUT &&
        staleFence->GetCompletedValue()==0,"stale wake must not report incomplete fence");
  check(SUCCEEDED(staleFence->Signal(2)) &&
        SUCCEEDED(waitForFenceCompletion(staleFence.Get(),wake.value,2,30)),"exact fence signal succeeds");

  // Prepare an actual old shared target on this same device and queue.
  D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_DEFAULT;
  heap.CreationNodeMask=heap.VisibleNodeMask=1;
  D3D12_RESOURCE_DESC desc{}; desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width=32; desc.Height=16; desc.DepthOrArraySize=1; desc.MipLevels=1;
  desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count=1;
  desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> texture; ComPtr<ID3D12Fence> fence;
  check(SUCCEEDED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_SHARED,&desc,
       D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&texture))),"old scene texture");
  check(SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&fence))),"old scene fence");
  Handle textureHandle, fenceHandle;
  check(SUCCEEDED(device->CreateSharedHandle(texture.Get(),nullptr,GENERIC_ALL,nullptr,&textureHandle.value)) &&
        SUCCEEDED(device->CreateSharedHandle(fence.Get(),nullptr,GENERIC_ALL,nullptr,&fenceHandle.value)),"old handles");
  auto message=std::make_unique<Mailbox>();
  WorkerTarget12 old;
  check(SUCCEEDED(old.initialize(adapter,textureHandle.value,fenceHandle.value,32,16,*message,&lease)),"old scene initialize");
  A75Wallpaper12 api{}; api.render=clearFrame; unsigned frames=0;
  message->waitValue=0;message->signalValue=1;
  check(SUCCEEDED(old.render(*message,api,&frames)) && SUCCEEDED(old.finish()),"old scene first frame");
  check(frames==1 && fence->GetCompletedValue()==1,"first old frame completed");

  // Real partial initialization: a second scene on this queue opens the
  // texture, but must reject a non-fence handle. The first scene remains valid.
  {
    WorkerTarget12 partial;
    check(FAILED(partial.initialize(adapter,textureHandle.value,textureHandle.value,32,16,*message,&lease)),
          "reject a texture in place of a fence");
    partial.retire();
  }
  message->waitValue=1;message->signalValue=2;
  check(old.render(*message,api,&frames)==E_INVALIDARG && frames==1,
        "worker completion cannot stand in for the host return");
  check(SUCCEEDED(fence->Signal(2)), "host returns the texture");
  message->waitValue=2;message->signalValue=3;
  check(SUCCEEDED(old.render(*message,api,&frames)) && SUCCEEDED(old.finish()) &&
        frames==2 && fence->GetCompletedValue()==3 && !lease.lost(),"old scene still alive after partial candidate retire");
  old.retire();
  std::cout<<"stale event exact fence and actual partial handoff/old frame rollback passed"<<std::endl;
}
int main() {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  try {
    ComPtr<IDXGIFactory6> factory; ComPtr<IDXGIAdapter> warp;
    check(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))),"factory");
    check(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))),"WARP adapter");
    BuiltinDevice12 lease;
    ComPtr<ID3D12Device> a,b,c;bool created=false;
    check(SUCCEEDED(lease.acquire(warp.Get(),a,created))&&created&&a,"first device creation");
    check(SUCCEEDED(lease.acquire(warp.Get(),b,created))&&!created&&a.Get()==b.Get(),"same actual D3D12 device pointer on second scene");
    ComPtr<IDXGIAdapter> other;
    if(SUCCEEDED(factory->EnumAdapterByGpuPreference(0,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,IID_PPV_ARGS(&other)))) {
      DXGI_ADAPTER_DESC x{},y{};warp->GetDesc(&x);other->GetDesc(&y);
      if(x.AdapterLuid.LowPart!=y.AdapterLuid.LowPart||x.AdapterLuid.HighPart!=y.AdapterLuid.HighPart)
        check(lease.acquire(other.Get(),c,created)==E_INVALIDARG&&!created&&!c,"different adapter cannot reuse device");
    }
    ComPtr<ID3D12CommandQueue> firstQueue, repeatQueue, secondQueue;
    check(SUCCEEDED(lease.acquireQueue(firstQueue)) &&
          SUCCEEDED(lease.acquireQueue(repeatQueue)) && firstQueue.Get()==repeatQueue.Get(),
          "same stable queue per slot thread");
    Handle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    check(ready.value && stop.value, "queue slot synchronization");
    HRESULT second = E_FAIL, third = E_FAIL;
    std::thread t([&] {
      second = lease.acquireQueue(secondQueue);
      SetEvent(ready.value);
      WaitForSingleObject(stop.value, INFINITE);
    });
    WaitForSingleObject(ready.value, INFINITE);
    std::thread reject([&] { ComPtr<ID3D12CommandQueue> extra; third = lease.acquireQueue(extra); });
    reject.join();
    SetEvent(stop.value);
    t.join();
    check(SUCCEEDED(second) && secondQueue && secondQueue.Get()==firstQueue.Get(),
          "two slot threads use the same serialized device queue");
    check(third==HRESULT_FROM_WIN32(ERROR_BUSY), "third concurrent slot cannot request queue");
    testPartialHandoffAndStaleFence(lease,factory.Get(),warp.Get(),a.Get(),firstQueue.Get());
    // An actual device-removal request affects only this disposable WARP
    // process/device. No product IPC, current worker or driver setting is touched.
    ComPtr<ID3D12Device5> removable;
    if(FAILED(a.As(&removable))) {std::cerr<<"Device5 RemoveDevice unavailable\n";return 77;}
    removable->RemoveDevice();
    const auto hr=lease.acquire(warp.Get(),c,created);
    check(FAILED(hr)&&!created&&!c&&lease.lost(),"removed device lease cannot recreate in same process");
    std::cout<<"same-pointer adapter guard and actual WARP RemoveDevice terminal lease passed, HRESULT="<<std::hex<<static_cast<unsigned long>(hr)<<std::endl;
    return 0;
  }catch(const std::exception &e){std::cerr<<e.what()<<std::endl;return 1;}
}
