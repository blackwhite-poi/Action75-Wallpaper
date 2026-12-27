#include "NativePluginSession.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <windows.h>
#include "sddl.h"
#include <userenv.h>
#include <winioctl.h>
#include <objbase.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <array>
#include <vector>
#include <map>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <psapi.h>
#include <tlhelp32.h>
#include <future>
using Microsoft::WRL::ComPtr;
using action75::NativePluginSession;
using action75::FrameHandoff;
namespace fs = std::filesystem;
#ifndef ACTION75_OLD_BASELINE
namespace action75::detail {
std::wstring workerStageSddl(PCWSTR);
void retryWorkerCleanup(const fs::path &, decltype(&DeleteAppContainerProfile));
}
#endif
namespace {
void require(bool ok, const char *operation) {
  if (!ok) throw std::runtime_error(operation);
}
void check(HRESULT hr, const char *operation) { require(SUCCEEDED(hr), operation); }
struct Handle {
  HANDLE h=nullptr;
  ~Handle() { if (h && h!=INVALID_HANDLE_VALUE) CloseHandle(h); }
};
struct WorkerToken {
  bool sandbox=false,elevated=true;
  DWORD integrity=0;
  fs::path stage;
};
WorkerToken inspectWorker(DWORD pid) {
  Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
  require(process.h!=nullptr, "open actual worker");
  Handle token;
  require(OpenProcessToken(process.h,TOKEN_QUERY,&token.h)!=FALSE, "open actual worker token");
  DWORD value=0, needed=0; TOKEN_ELEVATION elevation{};
  alignas(TOKEN_MANDATORY_LABEL) BYTE label[sizeof(TOKEN_MANDATORY_LABEL)+SECURITY_MAX_SID_SIZE]{};
  BOOL inJob=FALSE;
  require(GetTokenInformation(token.h,TokenIsAppContainer,&value,sizeof(value),&needed)!=FALSE &&
      GetTokenInformation(token.h,TokenElevation,&elevation,sizeof(elevation),&needed)!=FALSE &&
      GetTokenInformation(token.h,TokenIntegrityLevel,label,sizeof(label),&needed)!=FALSE &&
      IsProcessInJob(process.h,nullptr,&inJob)!=FALSE && inJob, "actual worker token and job");
  const auto sid=reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)->Label.Sid;
  require(IsValidSid(sid)&&*GetSidSubAuthorityCount(sid)==1, "integrity label");
  std::wstring image(32768,L'\0'); DWORD length=static_cast<DWORD>(image.size());
  require(QueryFullProcessImageNameW(process.h,0,image.data(),&length)!=FALSE, "actual worker image");
  image.resize(length);
  return {value!=0,elevation.TokenIsElevated!=0,*GetSidSubAuthority(sid,0),fs::path(image).parent_path()};
}
class Readback {
  ID3D12Device *device_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<ID3D12CommandAllocator> allocator_;
  ComPtr<ID3D12GraphicsCommandList> list_;
  Handle ready_{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
public:
  unsigned replies=0; std::uint64_t hash=0; bool nonBlack=false;
  std::vector<BYTE> pixels;
  explicit Readback(ID3D12Device *device):device_(device) {
    D3D12_COMMAND_QUEUE_DESC q{}; q.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    check(device_->CreateCommandQueue(&q,IID_PPV_ARGS(&queue_)), "copy queue");
    check(device_->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&allocator_)), "allocator");
    check(device_->CreateCommandList(0,q.Type,allocator_.Get(),nullptr,IID_PPV_ARGS(&list_)), "command list");
    check(list_->Close(), "close initial list"); require(ready_.h!=nullptr,"fence event");
  }
  FrameHandoff copy(ID3D12Resource *texture,ID3D12Fence *fence,UINT64 done,std::string &error) {
    try {
      // Synchronous render12 delivers the callback before GPU completion; the
      // caller owns this bounded wait (interactive render12 polls it itself).
      check(fence->SetEventOnCompletion(done,ready_.h),"worker fence event");
      require(WaitForSingleObject(ready_.h,2000)==WAIT_OBJECT_0&&
              fence->GetCompletedValue()==done,"completed worker fence");
      const auto desc=texture->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
      UINT rows=0; UINT64 rowBytes=0,total=0;
      device_->GetCopyableFootprints(&desc,0,1,0,&footprint,&rows,&rowBytes,&total);
      D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_READBACK;
      heap.CreationNodeMask=heap.VisibleNodeMask=1;
      D3D12_RESOURCE_DESC raw{}; raw.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;raw.Width=total;
      raw.Height=1;raw.DepthOrArraySize=raw.MipLevels=raw.SampleDesc.Count=1;raw.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      ComPtr<ID3D12Resource> readback;
      check(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&raw,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)),"readback buffer");
      check(allocator_->Reset(),"reset allocator");check(list_->Reset(allocator_.Get(),nullptr),"reset list");
      D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barrier.Transition={texture,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};
      list_->ResourceBarrier(1,&barrier);
      D3D12_TEXTURE_COPY_LOCATION src{};src.pResource=texture;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      D3D12_TEXTURE_COPY_LOCATION dst{};dst.pResource=readback.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=footprint;
      list_->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
      barrier.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;
      barrier.Transition.StateAfter=D3D12_RESOURCE_STATE_COMMON;
      list_->ResourceBarrier(1,&barrier);check(list_->Close(),"close list");
      ID3D12CommandList *lists[]{list_.Get()};queue_->ExecuteCommandLists(1,lists);
      check(queue_->Signal(fence,done+1),"return texture fence");
      check(fence->SetEventOnCompletion(done+1,ready_.h),"set copy event");
      require(WaitForSingleObject(ready_.h,2000)==WAIT_OBJECT_0,"finish copy");
      void *mapped=nullptr;D3D12_RANGE range{0,static_cast<SIZE_T>(total)};
      check(readback->Map(0,&range,&mapped),"map texture pixels");
      std::uint64_t next=14695981039346656037ull;bool color=false;
      pixels.clear(); pixels.reserve(static_cast<size_t>(rows)*static_cast<size_t>(rowBytes));
      for(UINT y=0;y<rows;++y) {
        const BYTE *row=static_cast<const BYTE*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch;
        pixels.insert(pixels.end(), row, row+rowBytes);
        for(UINT64 x=0;x<rowBytes;++x) {next=(next^row[x])*1099511628211ull;if(x%4!=3&&row[x])color=true;}
      }
      const D3D12_RANGE written{};readback->Unmap(0,&written);
      hash=next;nonBlack=color;++replies;return FrameHandoff::Completed;
    }catch(const std::exception& e){error=e.what();return FrameHandoff::Failed;}
  }
};
}
namespace {
unsigned Width=192, Height=72;
const std::array<const wchar_t *,4> Ids{L"afterimage",L"carrier",L"folio",L"tidal-glass"};
using Hashes=std::array<uint64_t,5>;
using Clock=std::chrono::steady_clock;
uint64_t workerCreated(DWORD pid) {
  Handle p{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid)};
  FILETIME creation{},exit{},kernel{},user{};
  require(p.h&&GetProcessTimes(p.h,&creation,&exit,&kernel,&user),"worker process creation identity");
  return (uint64_t(creation.dwHighDateTime)<<32)|creation.dwLowDateTime;
}
uint64_t privateBytes(DWORD pid) {
  Handle p{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_VM_READ,FALSE,pid)};
  PROCESS_MEMORY_COUNTERS_EX info{}; info.cb=sizeof(info);
  require(p.h&&GetProcessMemoryInfo(p.h,reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&info),sizeof(info)),"worker private memory");
  return info.PrivateUsage;
}
void logRetiredSceneResources(bool reuse, unsigned index, DWORD pid) {
  Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid)};
  DWORD handles=0;
  require(process.h && GetProcessHandleCount(process.h,&handles),"worker handle count");
  Handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0)};
  require(snapshot.h != INVALID_HANDLE_VALUE,"worker thread snapshot");
  THREADENTRY32 entry{}; entry.dwSize=sizeof(entry);
  unsigned threads=0;
  require(Thread32First(snapshot.h,&entry),"worker thread list");
  do { if(entry.th32OwnerProcessID==pid) ++threads; entry.dwSize=sizeof(entry); }
  while(Thread32Next(snapshot.h,&entry));
  require(threads>0,"actual worker threads");
  std::cout<<"RESOURCES "<<(reuse?"reuse":"rebuild")<<" "<<index
           <<" handle_count="<<handles<<" thread_count="<<threads<<std::endl;
}
void event(NativePluginSession &scene,uint32_t type,double time,const char *settings="{}") {
  std::string error;
  const A75Event e{sizeof(e),type,Width,Height,time,.25f,.5f,"KeyA",settings};
  if(!scene.event(e,error))throw std::runtime_error(error);
}
uint64_t frame(NativePluginSession &scene,Readback &readback,double time) {
  std::string error;int32_t delay=0;
  if(!scene.render12(time,delay,[&](ID3D12Resource *surface,ID3D12Fence *fence,UINT64 done,std::string &detail){
        return readback.copy(surface,fence,done,detail);},error))throw std::runtime_error(error);
  require(readback.nonBlack,"nonblack actual frame");return readback.hash;
}
std::unique_ptr<NativePluginSession> launch(ID3D12Device *device,const fs::path &pack,
    bool reuse,action75::ExecutableRoute route=action75::ExecutableRoute::Builtin) {
  auto proof=action75::inspectExecutablePack(pack,L"wallpaper.dll");
  require(proof&&(route==action75::ExecutableRoute::OfficialOrdinary ? proof.isOfficial()&&!proof.isBuiltin() : proof.isBuiltin()),"exact reviewed pack");
  action75::ExecutableLaunchPolicy policy;
  policy.route=route;policy.digest=std::string(proof.digest());policy.reuseBuiltin=reuse;
  auto scene=std::make_unique<NativePluginSession>();std::string error;
  if(!scene->start12(device,pack,L"wallpaper.dll",Width,Height,"{}",error,15000,nullptr,0,policy))
    throw std::runtime_error(error);
  return scene;
}
Hashes visual(NativePluginSession &scene, Readback &readback, uint64_t idle) {
  const auto before=readback.pixels;
  event(scene,A75_KEY_DOWN,10.0);
  const auto hit=frame(scene,readback,10.15);
  require(hit!=idle,"key-local actual pixel response");
  require(before.size()==readback.pixels.size(),"pixel extent");
  unsigned local=0, unrelated=0;
  for(unsigned y=0;y<Height;++y)for(unsigned x=0;x<Width;++x) {
    const auto index=(y*Width+x)*4;
    const bool changed=!std::equal(before.begin()+index,before.begin()+index+4,readback.pixels.begin()+index);
    if(changed) {if(x<Width/2)++local;else ++unrelated;}
  }
  require(local>0&&unrelated==0,"trigger modifies only the selected key region");
  event(scene,A75_KEY_UP,10.17);
  event(scene,A75_INPUT_RESET,10.2);
  const auto reset=frame(scene,readback,10.21);
  require(reset==idle,"key reset restores original frame");
  event(scene,A75_PAUSE,10.22);
  event(scene,A75_KEY_DOWN,10.3);
  const auto paused=frame(scene,readback,10.4);
  require(paused==idle,"paused key not visible");
  event(scene,A75_SETTINGS,10.45,"{\"backgroundOpacity\":30,\"backgroundBrightness\":80,\"foregroundOpacity\":35}");
  const auto settings=frame(scene,readback,10.5);
  require(settings!=idle,"paused explicit settings updates static frame");
  event(scene,A75_RESUME,10.55);
  return {idle,hit,reset,paused,settings};
}
struct Measurement {
  std::vector<double> ms;
  std::vector<uint64_t> priv, peakPrivate, local, nonLocal, peakLocal, peakNonLocal;
  bool memorySampled = true;
};
Measurement runMode(ID3D12Device *device, const fs::path &library, unsigned rounds, bool reuse,
                    std::map<std::wstring,Hashes> &reference) {
  Readback readback(device);
  std::unique_ptr<NativePluginSession> active;
  Measurement result;
  DWORD firstPid=0,previousPid=0;
  for(unsigned i=0;i<rounds*Ids.size();++i) {
    const auto id=Ids[i%Ids.size()];
    const auto begin=Clock::now();
    auto candidate=launch(device,library/id,reuse);
    require(candidate->requestBuiltinMemorySample(),"request candidate GPU memory sample");
    const auto idle=frame(*candidate,readback,9.0);
    const auto elapsed=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
    const auto pid=candidate->workerPid();
    const auto candidateMemory = candidate->builtinMemorySample();
    auto peakPrivate = privateBytes(pid);
    uint64_t peakLocal = candidateMemory ? candidateMemory->localBytes : 0;
    uint64_t peakNonLocal = candidateMemory ? candidateMemory->nonLocalBytes : 0;
    if (active && active->workerPid() != pid) {
      peakPrivate += privateBytes(active->workerPid());
      if (const auto priorMemory = active->builtinMemorySample()) {
        peakLocal += priorMemory->localBytes; peakNonLocal += priorMemory->nonLocalBytes;
      }
    }
    if(!firstPid)firstPid=pid;
    const auto token=inspectWorker(pid);
    require(!token.sandbox&&!token.elevated&&token.integrity==SECURITY_MANDATORY_MEDIUM_RID,"ordinary medium builtin worker");
    require(std::string_view(candidate->executionMode())=="builtin","builtin execution mode");
    require(candidate->builtinDeviceReused()==(reuse&&i>0),"actual device reuse telemetry");
    if(i) {
      require(active&&active->active(),"old scene remains active until candidate validated");
      require(reuse?pid==firstPid:pid!=previousPid,"worker identity matches selected reuse policy");
      // The candidate prepared with default settings must not modify old scene
      // settings or state. Both render callbacks can still be used independently.
      const auto old=frame(*active,readback,10.6);
      const auto oldId=Ids[(i-1)%Ids.size()];
      require(old==reference.at(oldId)[4],"old scene state persists while new candidate prepared");
      const auto candidateAgain=frame(*candidate,readback,9.0);
      require(candidateAgain==idle,"candidate unchanged by old scene callback");
      if(i==1) {
        // Held old and candidate can submit simultaneously from their distinct
        // channels. Each host readback owns its own queue and fence; compare
        // both against the exact serial observations, outside timed interval.
        Readback candidateConcurrent(device);
        auto pending=std::async(std::launch::async,[&] {
          return frame(*candidate,candidateConcurrent,9.0);
        });
        const auto oldConcurrent=frame(*active,readback,10.6);
        require(oldConcurrent==old && pending.get()==idle,
                "concurrent old/candidate submission preserves exact pixels");
        require(frame(*candidate,readback,9.0)==idle,"restore candidate readback baseline");
      }
      if(i==1&&reuse) {
        // Explicitly discard a successfully prepared candidate, then keep the
        // previous scene and reuse the same process on the subsequent attempt.
        candidate.reset();
        require(active->active()&&active->workerPid()==firstPid,"candidate retirement preserves old scene");
        require(frame(*active,readback,10.6)==old,"rollback preserves old pixels");
        candidate=launch(device,library/id,reuse);
        require(candidate->workerPid()==firstPid&&candidate->builtinDeviceReused(),"reuse after candidate rollback");
        require(frame(*candidate,readback,9.0)==idle,"candidate recreated clean after rollback");
      }
    }
    const auto hashes=visual(*candidate,readback,idle);
    if(!reuse) {
      if(auto found=reference.find(id);found!=reference.end())require(found->second==hashes,"rebuild deterministic pixels");
      else reference.emplace(id,hashes);
    } else require(reference.at(id)==hashes,"reused device produces exact rebuild pixels, including alpha/settings");
    active=std::move(candidate);
    require(active->active(),"candidate active after previous scene retirement");
    previousPid=pid;
    require(active->requestBuiltinMemorySample(),"request retired-state GPU memory sample");
    require(frame(*active,readback,10.6)==hashes[4],"post-commit frame unchanged");
    const auto memory=active->builtinMemorySample();
    if(i) {
      result.ms.push_back(elapsed);result.priv.push_back(privateBytes(pid));result.peakPrivate.push_back(peakPrivate);
      if(memory&&candidateMemory) {
        result.local.push_back(memory->localBytes);result.nonLocal.push_back(memory->nonLocalBytes);
        result.peakLocal.push_back(peakLocal);result.peakNonLocal.push_back(peakNonLocal);
      } else result.memorySampled=false;
    }
    std::cout<<(reuse?"reuse":"rebuild")<<","<<i<<","<<pid<<","<<workerCreated(pid)<<","<<elapsed<<","<<privateBytes(pid)<<","<<peakPrivate<<","<<(memory?memory->localBytes:0)<<","<<(memory?memory->nonLocalBytes:0)<<","<<peakLocal<<","<<peakNonLocal<<","<<hashes[0]<<","<<hashes[1]<<std::endl;
    logRetiredSceneResources(reuse,i,pid);
  }
  require(active!=nullptr,"active group");
  const auto activePid=active->workerPid();
  // Negative ordinary external route cannot enter the builtin group despite
  // identical approved module bytes. Explicit external sandbox is likewise
  // independent. User-choice origin is tested elsewhere at the manager seam.
  auto external=launch(device,library/Ids[0],true,action75::ExecutableRoute::ExternalOrdinary);
  require(external->workerPid()!=activePid&&!external->builtinDeviceReused()&&
          std::string_view(external->executionMode())=="ordinary","external ordinary isolated process");
  frame(*external,readback,9.0);external.reset();
  auto sandbox=launch(device,library/Ids[0],true,action75::ExecutableRoute::ExternalSandbox);
  require(sandbox->workerPid()!=activePid&&!sandbox->builtinDeviceReused()&&inspectWorker(sandbox->workerPid()).sandbox,
          "external confined worker never enters builtin pool");
  frame(*sandbox,readback,9.0);sandbox.reset();
  auto otherOfficial=launch(device,library/L"keycap-glow",true,action75::ExecutableRoute::OfficialOrdinary);
  require(otherOfficial->workerPid()!=activePid&&!otherOfficial->builtinDeviceReused()&&
          std::string_view(otherOfficial->executionMode())=="official","other official module cannot join Atlas pool");
  frame(*otherOfficial,readback,9.0); otherOfficial.reset();
  require(active->active(),"cross-route negative controls preserve builtin scene");
  if(reuse) {
    // Only the actual private worker just created by this test can be retired.
    // Holding the session and process handle prevents PID-reuse ambiguity.
    const auto owned=inspectWorker(activePid);
    require(fs::weakly_canonical(owned.stage.parent_path())==fs::weakly_canonical(fs::temp_directory_path()) &&
            owned.stage.filename().wstring().find(L"Action75-ordinary-worker-")==0,
            "retire only owned disposable builtin worker");
    Handle fault{OpenProcess(PROCESS_TERMINATE|SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,activePid)};
    require(fault.h&&active->active()&&active->workerPid()==GetProcessId(fault.h),"own live fault worker identity");
    require(TerminateProcess(fault.h,91)&&WaitForSingleObject(fault.h,3000)==WAIT_OBJECT_0,
            "retire own worker for recovery test");
    require(!active->active(),"group failure is visible");
    active.reset();
    auto recovered=launch(device,library/Ids[0],true);
    require(recovered->workerPid()!=activePid&&!recovered->builtinDeviceReused(),"fresh device and process after group failure");
    require(frame(*recovered,readback,9.0)==reference.at(Ids[0])[0],"recovered scene exact frame");
    Handle recoveredWait{OpenProcess(SYNCHRONIZE,FALSE,recovered->workerPid())};
    require(recoveredWait.h!=nullptr,"recovery worker wait");
    recovered.reset();
    require(WaitForSingleObject(recoveredWait.h,3000)==WAIT_OBJECT_0,"recovery cleanup");
    return result;
  }
  Handle process{OpenProcess(SYNCHRONIZE,FALSE,activePid)};
  require(process.h!=nullptr,"retain disposable process wait handle");
  active.reset();
  require(WaitForSingleObject(process.h,3000)==WAIT_OBJECT_0,"last scene tears down builtin worker");
  return result;
}
double percentile(std::vector<double> values,double f) {
  std::sort(values.begin(),values.end()); const auto i=static_cast<size_t>(ceil(f*values.size()));
  return values.at(i?i-1:0);
}
} // namespace
int wmain(int argc,wchar_t **argv) {
  if(argc<2||argc>4)return 2;
  try {
    const fs::path library=fs::absolute(argv[1]);
    unsigned rounds=argc>=3?static_cast<unsigned>(std::stoul(argv[2])):2;
    require(rounds>=1&&rounds<=40,"bounded rounds");
    const bool hardware=argc==4&&std::wstring_view(argv[3])==L"hardware";
    if(hardware) { Width=1920; Height=720; }
    ComPtr<IDXGIFactory4> factory;ComPtr<IDXGIAdapter> adapter;ComPtr<ID3D12Device> device;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"DXGI factory");
    if(hardware) {
      // Hardware only; prefer the discrete adapter on the test laptop.
      ComPtr<IDXGIFactory6> modern;check(factory.As(&modern),"high performance adapter enum");
      check(modern->EnumAdapterByGpuPreference(0,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,IID_PPV_ARGS(&adapter)),"hardware adapter");
      DXGI_ADAPTER_DESC desc{};check(adapter->GetDesc(&desc),"hardware adapter desc");
      ComPtr<IDXGIAdapter1> adapter1;check(adapter.As(&adapter1),"adapter flags interface");
      DXGI_ADAPTER_DESC1 d{};check(adapter1->GetDesc1(&d),"adapter flags");
      require(!(d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE),"hardware only");
    } else check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)),"WARP adapter");
    check(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)),"D3D12 host");
    std::map<std::wstring,Hashes> reference;
    const auto rebuild=runMode(device.Get(),library,rounds,false,reference);
    const auto reuse=runMode(device.Get(),library,rounds,true,reference);
    std::cout<<"SUMMARY samples="<<reuse.ms.size()<<" rebuild_p50_ms="<<percentile(rebuild.ms,.5)
             <<" rebuild_p95_ms="<<percentile(rebuild.ms,.95)<<" reuse_p50_ms="<<percentile(reuse.ms,.5)
             <<" reuse_p95_ms="<<percentile(reuse.ms,.95)<<" rebuild_max_private="<<*std::max_element(rebuild.priv.begin(),rebuild.priv.end())
                          <<" reuse_max_private="<<*std::max_element(reuse.priv.begin(),reuse.priv.end())
             <<" rebuild_peak_private="<<*std::max_element(rebuild.peakPrivate.begin(),rebuild.peakPrivate.end())
             <<" reuse_peak_private="<<*std::max_element(reuse.peakPrivate.begin(),reuse.peakPrivate.end())
             <<" memory_sampled="<<(rebuild.memorySampled&&reuse.memorySampled)
             <<" rebuild_max_gpu_local="<<(rebuild.local.empty()?0:*std::max_element(rebuild.local.begin(),rebuild.local.end()))
             <<" reuse_max_gpu_local="<<(reuse.local.empty()?0:*std::max_element(reuse.local.begin(),reuse.local.end()))
             <<" rebuild_peak_gpu_local="<<(rebuild.peakLocal.empty()?0:*std::max_element(rebuild.peakLocal.begin(),rebuild.peakLocal.end()))
             <<" reuse_peak_gpu_local="<<(reuse.peakLocal.empty()?0:*std::max_element(reuse.peakLocal.begin(),reuse.peakLocal.end()))<<std::endl;
    return 0;
  } catch(const std::exception &e) {std::cerr<<"FAIL: "<<e.what()<<std::endl;return 1;}
}
