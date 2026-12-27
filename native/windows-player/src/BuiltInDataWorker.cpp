#include "BuiltInDataScene.h"
#include "OptionalGraphics.h"
#include "NativePluginWire.h"
#include "OfficialWorkerToken.h"
#include <dxgi1_4.h>
#include <shellapi.h>
#include <cstdio>
#include <cstdlib>

using namespace action75;
using namespace action75::worker;
namespace {
struct ComRuntime{
  HRESULT result=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
  ~ComRuntime(){if(SUCCEEDED(result))CoUninitialize();}
};
HANDLE argHandle(const wchar_t* s){return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(s,nullptr,10)));}
struct DataTarget {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGIKeyedMutex> mutex;
  ComPtr<ID3D11RenderTargetView> view;
  BuiltInDataScene scene;
  unsigned width=0,height=0;
  bool ready=false;
  HRESULT start(const std::filesystem::path& root,HANDLE shared,Mailbox& msg,std::string& error){
    if(ready||msg.abi!=1||msg.reservedOutput[0]!=0)return E_INVALIDARG;
    ComPtr<IDXGIFactory4> factory;tracePhase(msg,WorkerPhase::DxgiFactory);
    HRESULT hr=CreateDXGIFactory1(IID_PPV_ARGS(&factory));if(FAILED(hr))return hr;
    ComPtr<IDXGIAdapter> adapter;tracePhase(msg,WorkerPhase::FindAdapter);
    if(FAILED(hr=factory->EnumAdapterByLuid(msg.adapter,IID_PPV_ARGS(&adapter))))return hr;
    tracePhase(msg,WorkerPhase::D3D11Device);
    // Match the R4 hardware video capability and preserve non-video rendering
    // on WARP or older adapters that cannot create a video-capable device.
    ComPtr<IDXGIAdapter1> adapter1;DXGI_ADAPTER_DESC1 desc{};
    if(FAILED(hr=adapter.As(&adapter1))||FAILED(hr=adapter1->GetDesc1(&desc)))return hr;
    hr=detail::createGraphicsDevice((desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)!=0,[&](UINT requested){
      return D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,
        requested,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context);
    });
    if(FAILED(hr))return hr;
    ComPtr<ID3D11Device1> device1;ComPtr<ID3D11Texture2D> surface;
    tracePhase(msg,WorkerPhase::D3D11SharedTexture);
    if(FAILED(hr=device.As(&device1))||FAILED(hr=device1->OpenSharedResource1(shared,IID_PPV_ARGS(&surface)))||
       FAILED(hr=surface.As(&mutex)))return hr;
    tracePhase(msg,WorkerPhase::D3D11RenderTarget);
    if(FAILED(hr=device->CreateRenderTargetView(surface.Get(),nullptr,&view)))return hr;
    width=msg.width;height=msg.height;
    tracePhase(msg,WorkerPhase::PluginCreate);
    if(!scene.load(root,msg.settings,device.Get(),context.Get(),width,height,error))return E_FAIL;
    msg.hit=-1;msg.delay=-1;ready=true;return S_OK;
  }
  HRESULT render(Mailbox& msg,std::string& error){
    if(!ready)return E_UNEXPECTED;
    tracePhase(msg,WorkerPhase::RenderAcquire);
    if(mutex->AcquireSync(0,200)!=S_OK)return E_FAIL;
    A75Frame frame{sizeof(frame),width,height,msg.seconds,view.Get()};
    tracePhase(msg,WorkerPhase::PluginRender);
    bool ok=false;try{ok=scene.render(frame,msg.delay,error);}catch(const std::exception& e){error=e.what();}
    tracePhase(msg,WorkerPhase::RenderSubmit);
    context->Flush();
    const auto hr=mutex->ReleaseSync(1);
    return ok?hr:E_FAIL;
  }
};
}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int){
  SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX|SEM_NOOPENFILEERRORBOX);
  // A data worker never loads an author DLL, and it cannot run elevated or
  // outside the same job/handle ownership contract as the executable worker.
  if(!detail::processHasOrdinaryRenderToken(GetCurrentProcess()) ||
     !detail::processInRenderJob(GetCurrentProcess()) ||
     !SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32))return 2;
  int count=0;auto args=CommandLineToArgvW(GetCommandLineW(),&count);
  if(!args||count!=6){if(args)LocalFree(args);return 3;}
  Handle mapping(argHandle(args[1])),request(argHandle(args[2])),response(argHandle(args[3])),shared(argHandle(args[4]));
  const std::filesystem::path root(args[5]);LocalFree(args);
  auto msg=static_cast<Mailbox*>(MapViewOfFile(mapping.value,FILE_MAP_ALL_ACCESS,0,0,sizeof(Mailbox)));
  if(!msg)return 4;
  tracePhase(*msg,WorkerPhase::MailboxMapped);tracePhase(*msg,WorkerPhase::ComInitialize);
  ComRuntime com;if(FAILED(com.result))return 7;
  DataTarget scene;tracePhase(*msg,WorkerPhase::WaitingForRequest);
  while(WaitForSingleObject(request.value,INFINITE)==WAIT_OBJECT_0){
    HRESULT hr=E_INVALIDARG;std::string error;
    try{
      switch(msg->operation){
        case Operation::Initialize:
          hr=scene.start(root,shared.value,*msg,error);
          if(SUCCEEDED(hr))tracePhase(*msg,WorkerPhase::InitializeReply);
          break;
        case Operation::Event:{
          if(!scene.ready){hr=E_UNEXPECTED;break;}
          tracePhase(*msg,WorkerPhase::PluginEvent);
          A75Event event{sizeof(event),msg->type,msg->width,msg->height,msg->seconds,msg->x,msg->y,msg->code,msg->settings};
          msg->patch[0]=0;
          hr=scene.scene.event(event,error)?S_OK:E_FAIL;break;
        }
        case Operation::Render:
          hr=scene.render(*msg,error);if(SUCCEEDED(hr))tracePhase(*msg,WorkerPhase::RenderReply);break;
        case Operation::HitTest:msg->hit=0;hr=S_OK;break;
        case Operation::Exit:return 0;
      }
    }catch(const std::exception& e){hr=E_FAIL;error=e.what();}
    if(SUCCEEDED(hr)&&scene.ready){
      const auto metrics=scene.scene.metrics();
      InterlockedExchange(&msg->dataEffects,static_cast<LONG>(metrics.effects));
      InterlockedExchange(&msg->dataParticles,static_cast<LONG>(metrics.particles));
      InterlockedExchange(&msg->dataEvicted,static_cast<LONG>(metrics.evicted));
      InterlockedExchange(&msg->dataAtlas,static_cast<LONG>(metrics.atlas));
      InterlockedExchange(&msg->dataBackgroundCopy,metrics.backgroundCopy?1:0);
    }
    msg->status=hr;
    if(FAILED(hr))std::snprintf(msg->diagnostic,sizeof(msg->diagnostic),"Built-in data operation %u failed (0x%08lX): %.100s",
      static_cast<unsigned>(msg->operation),static_cast<unsigned long>(hr),error.c_str());
    SetEvent(response.value);
    if(FAILED(hr))return 5;
  }
  return 6;
}
