#include "NativePluginSession.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <windows.h>
#include "sddl.h"
#include <userenv.h>
#include <winioctl.h>
#include <objbase.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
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
struct TemporaryTree {
  fs::path root;
  ~TemporaryTree() { std::error_code ignored; fs::remove_all(root, ignored); }
};
fs::path fixtureDirectory() {
  GUID guid{}; wchar_t text[64]{};
  check(CoCreateGuid(&guid), "fixture GUID"); require(StringFromGUID2(guid,text,64)>0, "fixture name");
  return fs::temp_directory_path() / (std::wstring(L"Action75OrdinaryQA-")+text);
}
#ifndef ACTION75_OLD_BASELINE
void createJunction(const fs::path &link, const fs::path &target) {
  const auto substitute = LR"(\??\)" + target.native();
  struct Junction {
    DWORD tag=IO_REPARSE_TAG_MOUNT_POINT;
    WORD length{}, reserved{}, substituteOffset{}, substituteLength{}, printOffset{}, printLength{};
    wchar_t paths[2*MAX_PATH+8]{};
  } data;
  require(substitute.size()+target.native().size()+2 <= std::size(data.paths),"junction size");
  data.substituteLength=static_cast<WORD>(substitute.size()*sizeof(wchar_t));
  data.printOffset=data.substituteLength+sizeof(wchar_t);
  data.printLength=static_cast<WORD>(target.native().size()*sizeof(wchar_t));
  data.length=static_cast<WORD>(8+data.printOffset+data.printLength+sizeof(wchar_t));
  std::copy(substitute.begin(),substitute.end(),data.paths);
  std::copy(target.native().begin(),target.native().end(),data.paths+substitute.size()+1);
  require(fs::create_directory(link),"junction directory");
  Handle h{CreateFileW(link.c_str(),GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
                      FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr)};
  require(h.h!=INVALID_HANDLE_VALUE,"open junction");
  DWORD bytes=0;
  require(DeviceIoControl(h.h,FSCTL_SET_REPARSE_POINT,&data,data.length+8,
                          nullptr,0,&bytes,nullptr)!=FALSE,"set junction");
}
unsigned profileDeletes=0;
HRESULT WINAPI fakeProfileDelete(PCWSTR) {++profileDeletes;return S_OK;}
void testOrdinaryStageCleanup() {
  TemporaryTree fixture{fixtureDirectory()};
  require(fs::create_directory(fixture.root),"ordinary cleanup fixture");
  const auto outside=fixture.root/L"outside";
  require(fs::create_directory(outside),"outside sentinel directory");
  const auto sentinel=outside/L"outside-sentinel.txt";
  std::ofstream(sentinel)<<"retain me";
  GUID guid{};wchar_t text[64]{};
  check(CoCreateGuid(&guid),"cleanup GUID");
  require(StringFromGUID2(guid,text,64)>0,"cleanup GUID name");
  const auto stage=fixture.root/(L"Action75-ordinary-worker-"+std::wstring(text+1,36));
  const auto acl=action75::detail::workerStageSddl(nullptr);
  PSECURITY_DESCRIPTOR descriptor=nullptr;
  require(ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(),SDDL_REVISION_1,
            &descriptor,nullptr)!=FALSE,"ordinary private ACL");
  SECURITY_ATTRIBUTES security{sizeof(security),descriptor,FALSE};
  const auto created=CreateDirectoryW(stage.c_str(),&security);LocalFree(descriptor);
  require(created!=FALSE,"ordinary stage");
  std::ofstream(stage/L"Action75WallpaperWorker.exe")<<"fixture image";
  require(fs::create_directories(stage/L"pack"/L"nested"),"nested fixture pack");
  createJunction(stage/L"pack"/L"nested"/L"junction",outside);
  auto marker=stage;marker+=L".cleanup";
  std::ofstream(marker)<<"Action75WorkerCleanupV1";
  action75::detail::retryWorkerCleanup(fixture.root,fakeProfileDelete);
  require(fs::is_regular_file(sentinel)&&!fs::exists(stage)&&!fs::exists(marker)&&profileDeletes==0,
          "ordinary no-follow cleanup removes link, not outside target or profile");
  std::cout<<"Ordinary stage nested junction cleanup preserved outside sentinel\n";
}
#endif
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
      for(UINT y=0;y<rows;++y) {
        const BYTE *row=static_cast<const BYTE*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch;
        for(UINT64 x=0;x<rowBytes;++x) {next=(next^row[x])*1099511628211ull;if(x%4!=3&&row[x])color=true;}
      }
      const D3D12_RANGE written{};readback->Unmap(0,&written);
      hash=next;nonBlack=color;++replies;return FrameHandoff::Completed;
    }catch(const std::exception& e){error=e.what();return FrameHandoff::Failed;}
  }
};
}
int wmain(int argc,wchar_t **argv) {
  if(argc!=2)return 2;
  try {
#ifndef ACTION75_OLD_BASELINE
    testOrdinaryStageCleanup();
#endif
    const fs::path pack=fs::absolute(argv[1]);
    ComPtr<IDXGIFactory4> factory;ComPtr<IDXGIAdapter> warp;ComPtr<ID3D12Device> device;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"WARP factory");
    check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)),"WARP adapter");
    check(D3D12CreateDevice(warp.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)),"WARP D3D12");
    NativePluginSession session;std::string error;const fs::path module=L"wallpaper.dll";
#ifdef ACTION75_OLD_BASELINE
    if(!session.start12(device.Get(),pack,module,192,72,"{}",error,15000))throw std::runtime_error(error);
#else
    const auto original=action75::inspectExecutablePack(pack,module);
    require(original && original.isBuiltin(),"exact reviewed fixture");
    using action75::ExecutableRoute;
    using action75::ExecutableLaunchPolicy;
    const auto digest=std::string(original.digest());
    const auto launch=[&](const fs::path& root,ExecutableRoute route,const std::string& id){
      error.clear();return session.start12(device.Get(),root,module,192,72,"{}",error,15000,nullptr,0,{route,id});};
    if(!launch(pack,ExecutableRoute::Builtin,digest))throw std::runtime_error(error);
#endif
    const auto token=inspectWorker(session.workerPid());
    std::cout << "builtin worker_pid=" << session.workerPid() << " appcontainer=" << token.sandbox
              << " elevated=" << token.elevated << " integrity=" << token.integrity << "\n";
    require(!token.sandbox&&!token.elevated&&token.integrity==SECURITY_MANDATORY_MEDIUM_RID,
            "bundled reviewed worker should use ordinary medium token, not AppContainer");
    require(session.diagnosticSummary().find("execution=builtin-ordinary")!=std::string::npos,"reviewed built-in route");
    Readback copy(device.Get());int32_t delay=0;
    auto handoff=[&](auto* texture,auto* fence,UINT64 done,std::string& e){return copy.copy(texture,fence,done,e);};
    if(!session.render12(1.0,delay,handoff,error))throw std::runtime_error("built-in render: "+error);
    require(copy.nonBlack,"built-in first nonblack frame");
    const auto idle=copy.hash;
    A75Event key{sizeof(A75Event),A75_KEY_DOWN,192,72,1.01,.5f,.5f,"Space","{}"};
    if(!session.event(key,error)||!session.render12(1.10,delay,handoff,error))
      throw std::runtime_error("built-in key render: "+error);
    require(copy.nonBlack&&copy.hash!=idle,
            "built-in real key changes texture");
    const auto trustedPid=session.workerPid();
    // Authorization must remain attached to the verified bytes until teardown.
    Handle mutate{CreateFileW((token.stage/L"pack"/L"scene.json").c_str(),GENERIC_WRITE,
                              FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
    require(mutate.h==INVALID_HANDLE_VALUE,"ordinary staged scene write denied while running");
    session.stop();
    require(!session.active()&&!fs::exists(token.stage),"ordinary worker stage cleanup");
#ifndef ACTION75_OLD_BASELINE
    TemporaryTree clone{fixtureDirectory()};
    fs::copy(pack,clone.root,fs::copy_options::recursive);
    // Valid JSON semantics remain unchanged; revision bytes differ.
    std::ofstream(clone.root/L"scene.json",std::ios::app)<<"\n";
    const auto modified=action75::inspectExecutablePack(clone.root,module);
    require(modified&&!modified.isBuiltin()&&modified.digest()!=digest,"edited clone needs new consent");
    const auto cloneDigest=std::string(modified.digest());
    require(!launch(clone.root,ExecutableRoute::NeedsDecision,cloneDigest)&&!session.active(),"no decision cannot launch");
    require(!launch(clone.root,ExecutableRoute::Builtin,digest)&&!session.active(),"modified clone not builtin");
    require(!launch(clone.root,ExecutableRoute::ExternalOrdinary,digest)&&!session.active(),"old consent cannot launch changed bytes");
    if(!launch(clone.root,ExecutableRoute::ExternalSandbox,cloneDigest))throw std::runtime_error(error);
    const auto confined=inspectWorker(session.workerPid());
    std::cout<<"external sandbox worker_pid="<<session.workerPid()<<" appcontainer="<<confined.sandbox
             <<" elevated="<<confined.elevated<<" integrity="<<confined.integrity<<"\n";
    require(confined.sandbox&&!confined.elevated&&session.diagnosticSummary().find("execution=appcontainer")!=std::string::npos,
            "explicit sandbox route genuinely confined");
    require(session.render12(1,delay,handoff,error),"sandbox first frame");
    session.stop();require(!fs::exists(confined.stage),"sandbox cleanup");
    if(!launch(clone.root,ExecutableRoute::ExternalOrdinary,cloneDigest))throw std::runtime_error(error);
    const auto external=inspectWorker(session.workerPid());
    std::cout<<"external ordinary worker_pid="<<session.workerPid()<<" appcontainer="<<external.sandbox
             <<" elevated="<<external.elevated<<" integrity="<<external.integrity<<"\n";
    require(!external.sandbox&&!external.elevated&&external.integrity==SECURITY_MANDATORY_MEDIUM_RID&&
        session.workerPid()!=trustedPid&&session.diagnosticSummary().find("execution=external-ordinary")!=std::string::npos,
        "external ordinary is separate non-elevated worker");
    require(session.render12(1,delay,handoff,error),"external ordinary first frame");
    session.stop();require(!fs::exists(external.stage),"external ordinary cleanup");
    // Another official released module has ordinary permission, but cannot
    // participate in the audited Atlas reusable process group.
    const auto other=pack.parent_path()/L"keycap-glow";
    const auto otherProof=action75::inspectExecutablePack(other,module);
    require(otherProof&&otherProof.isOfficial()&&!otherProof.isBuiltin(),"non-reusable official release proof");
    const auto officialDigest=std::string(otherProof.digest());
    require(!launch(other,ExecutableRoute::Builtin,officialDigest)&&!session.active(),
            "ordinary official cannot masquerade as reusable Atlas");
    if(!launch(other,ExecutableRoute::OfficialOrdinary,officialDigest))throw std::runtime_error(error);
    const auto official=inspectWorker(session.workerPid());
    std::cout<<"official nonreuse worker_pid="<<session.workerPid()<<" appcontainer="<<official.sandbox
             <<" elevated="<<official.elevated<<" integrity="<<official.integrity<<"\n";
    require(!official.sandbox&&!official.elevated&&official.integrity==SECURITY_MANDATORY_MEDIUM_RID&&
            session.workerPid()!=trustedPid&&std::string(session.executionMode())=="official",
            "official per-pack worker is ordinary but separate");
    const auto beforeReplies=copy.replies;
    require(session.render12(1,delay,handoff,error)&&copy.replies==beforeReplies+1,
            "official nonreuse first frame");
    session.stop();require(!fs::exists(official.stage),"official nonreuse cleanup");
#endif
    std::cout<<"Actual token/job, staged identity, frame/readback, no-decision and cleanup checks PASS\n";
    return 0;
  }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
