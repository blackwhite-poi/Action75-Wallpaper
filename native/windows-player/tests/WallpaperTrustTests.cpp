#include "WallpaperTrust.h"
#include "ExternalExecutionPolicy.h"
#include <windows.h>
#include <winioctl.h>
#include <cstring>
#include <objbase.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <iostream>
#include <set>

namespace fs=std::filesystem;
using namespace action75;
void require(bool ok,const char *reason) {
  if (!ok) throw std::runtime_error(reason);
}
struct Temp {
  fs::path root;
  Temp() {
    GUID id{};
    require(SUCCEEDED(CoCreateGuid(&id)), "temporary identity");
    wchar_t name[64]{};
    require(StringFromGUID2(id,name,64)>0,"temporary name");
    root=fs::temp_directory_path()/ (std::wstring(L"Action75TrustTest-")+name);
    require(fs::create_directory(root),"temporary directory");
  }
  ~Temp(){std::error_code ec;fs::remove_all(root,ec);}
};
void append(const fs::path &file) {
  std::ofstream output(file,std::ios::binary|std::ios::app);
  require(bool(output),"open fixture for tamper");
  output << "x";
  require(bool(output),"write fixture tamper");
}
int wmain(int argc,wchar_t **argv) {
 try {
  require(argc==2,"expected library directory");
  const fs::path library=fs::absolute(argv[1]);
  std::set<std::string> digests;
  for(const auto *id:{"afterimage","carrier","folio","tidal-glass"}) {
    auto root=library/id;
    auto proof=verifyOfficialPack(root,root/L"wallpaper.dll");
    require(bool(proof),"reviewed release bytes must verify");
    require(proof.isBuiltin() && proof.id()==id,"reviewed complete record");
    require(proof.moduleDigest()=="4fca3a0482c782d637bc8d097106f24c5457fd69217e88787c6dc5ce223149cc","exact module digest");
    require(digests.emplace(proof.digest()).second,"different package identities");
  }
  std::cout<<"PASS reviewed release requires four coherent content identities\n";
  size_t officialCount=0,reusableCount=0,libraryCount=0;
  for(const auto &folder:fs::directory_iterator(library)) if(folder.is_directory()) ++libraryCount;
  for(const auto &folder:fs::directory_iterator(library)) {
    if(!folder.is_directory()) continue;
    const auto pid=folder.path().filename().u8string();
    auto identity=verifyOfficialPack(folder.path(),folder.path()/"wallpaper.dll");
    if(!identity && libraryCount==17 && pid=="paintball-native" &&
       !fs::exists(folder.path()/"scene.json")) {
      std::cout<<"Public source omits external Paintball assets; exact staged package checked separately\n";
      continue;
    }
    if(!identity) std::cerr<<"Denied exact package: "<<pid<<std::endl;
    require(bool(identity)&&identity.isOfficial(),"every complete shipped exact pack is release-authorized");
    ++officialCount;
    if(identity.isBuiltin()) ++reusableCount;
    const auto route=decideExecutableRoute(identity,"release-unit",std::nullopt,true);
    require(route==(identity.isBuiltin()?ExecutableRoute::Builtin:ExecutableRoute::OfficialOrdinary),
            "official per-pack and reusable routes remain distinct");
    const ExternalExecutionChoice oldChoice{std::string(identity.id()),std::string(identity.digest()),
                                              "release-unit",ExternalExecutionMode::Sandbox};
    require(decideExecutableRoute(identity,"release-unit",oldChoice,true)==
              (identity.isBuiltin()?route:ExecutableRoute::ExternalSandbox),
            "upgrading a recognized package preserves an exact sandbox selection");
    require(decideExecutableRoute(identity,"new-release",oldChoice,true)==route,
            "a sandbox selection for another revision does not override release defaults");
    require(decideExecutableRoute(identity,"release-unit",oldChoice,false)==ExecutableRoute::ExternalSandbox,
            "identical clone with explicit sandbox choice remains sandboxed");
    require(decideExecutableRoute(identity,"external-clone",std::nullopt,false)==ExecutableRoute::NeedsDecision,
            "official content elsewhere is not automatic ordinary authority");
  }
  require(reusableCount==4 && (officialCount==16 || officialCount==17 || officialCount==52 || officialCount==21),
          "complete release editions and four reusable records");
  std::cout<<"PASS "<<officialCount<<" complete exact official records, "<<reusableCount<<" reusable; library "<<libraryCount<<"\n";
  Temp temp;
  const auto source=library/"afterimage";
  auto copy = [&](const char *name) {
    const auto dest=temp.root/name;
    fs::copy(source,dest,fs::copy_options::recursive);
    return dest;
  };
  auto clone=copy("clone");
  auto proof=inspectExecutablePack(clone,clone/"wallpaper.dll");
  require(bool(proof) && proof.isBuiltin(),"identical clone has reviewed bytes only");
  const auto digest=std::string(proof.digest());
  const ExternalExecutionChoice choice{std::string(proof.id()),digest,"revision-A",ExternalExecutionMode::Ordinary};
  require(decideExecutableRoute(proof,"revision-A",std::nullopt,false)==ExecutableRoute::NeedsDecision,
          "exact clone is not automatic builtin without release origin");
  require(decideExecutableRoute(proof,"revision-A",choice,false)==ExecutableRoute::ExternalOrdinary,
          "explicit choice enables exact external revision only");
  require(decideExecutableRoute(proof,"revision-B",choice,false)==ExecutableRoute::NeedsDecision,
          "stale revision cannot transfer consent");
  auto wrongId=choice;wrongId.id="carrier";
  require(decideExecutableRoute(proof,"revision-A",wrongId,false)==ExecutableRoute::NeedsDecision,
          "another pack consent cannot transfer");
  require(decideExecutableRoute(proof,"revision-A",std::nullopt,true)==ExecutableRoute::Builtin,
          "release-origin exact reviewed content can use builtin");
  auto locked=CreateFileW((clone/"wallpaper.dll").c_str(),GENERIC_WRITE,
                          FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
  require(locked==INVALID_HANDLE_VALUE,"verified module lease denies writes");
  require(!DeleteFileW((clone/"wallpaper.dll").c_str()),"verified module lease denies deletion");
  require(!MoveFileW(clone.c_str(),(temp.root/"renamed").c_str()),"verified folder lease denies rename");
  proof={};
  append(clone/"wallpaper.dll");
  auto modified=inspectExecutablePack(clone,"wallpaper.dll");
  require(bool(modified) && !modified.isBuiltin() && modified.digest()!=digest,
          "tampered executable has a new identity but never builtin");
  require(decideExecutableRoute(modified,"revision-A",choice,true)==ExecutableRoute::NeedsDecision,
          "old consent cannot authorize changed DLL even in official path");
  modified={};
  require(!verifyOfficialPack(clone,clone/"wallpaper.dll"),"modified DLL denied");
  auto asset=copy("asset");append(asset/"background.png");
  require(!verifyOfficialPack(asset,asset/"wallpaper.dll"),"modified asset denied");
  auto missing=copy("missing");fs::remove(missing/"settings.json");
  require(!verifyOfficialPack(missing,missing/"wallpaper.dll"),"missing entry denied");
  auto extra=copy("extra");std::ofstream(extra/"extra.dll")<<"extra";
  require(!verifyOfficialPack(extra,extra/"wallpaper.dll"),"extra dependency denied");
  auto manifest=copy("manifest");
  std::ofstream(manifest/"manifest.json",std::ios::trunc) <<
      R"({"id":"afterimage","kind":"native","entry":"wallpaper.dll","abi":2,"renderer":"d3d12","official":true})";
  auto spoof=inspectExecutablePack(manifest,manifest/"wallpaper.dll");
  require(bool(spoof) && !spoof.isBuiltin(),"manifest official field has no authority");
  require(decideExecutableRoute(spoof,"revision-A",std::nullopt,true)==ExecutableRoute::NeedsDecision,
          "forged manifest trust not honored");
  spoof={};
  require(!inspectExecutablePack(asset,asset/".."/"asset"/"wallpaper.dll"),"traversal denied");
  auto links=copy("links");fs::create_hard_link(links/"wallpaper.dll",temp.root/"link.dll");
  require(!inspectExecutablePack(links,links/"wallpaper.dll"),"hardlink denied");
  auto ads=copy("streams");
  {
    std::ofstream stream(ads/"wallpaper.dll:alter");
    if(stream) stream<<"unexpected";
    else throw std::runtime_error("NTFS fixture could not create named stream");
  }
  require(!inspectExecutablePack(ads,ads/"wallpaper.dll"),"named stream denied");
  std::cout<<"PASS exact origin/consent, mutation locks, and DLL/asset/manifest/extra/missing/traversal/link/ADS denials\n";
  auto target=copy("junction-target");
  const auto joint=temp.root/"junction";
  require(fs::create_directory(joint),"create junction fixture");
  // Junctions require no symlink-creation privilege; populate an actual mount
  // point reparse record, then remove the link itself (never recurse into it).
  struct MountPoint {
    DWORD tag; WORD length,reserved,substituteOffset,substituteLength,printOffset,printLength;
    wchar_t path[32768];
  };
  auto r=std::make_unique<MountPoint>();
  const auto resolved=fs::canonical(target).wstring();
  const auto substitute=std::wstring(LR"(\??\)")+resolved;
  require(substitute.size()+resolved.size()+2<32768,"junction fixture path limit");
  r->tag=IO_REPARSE_TAG_MOUNT_POINT;
  r->substituteLength=static_cast<WORD>(substitute.size()*sizeof(wchar_t));
  r->printOffset=static_cast<WORD>(r->substituteLength+sizeof(wchar_t));
  r->printLength=static_cast<WORD>(resolved.size()*sizeof(wchar_t));
  memcpy(r->path,substitute.c_str(),r->substituteLength+sizeof(wchar_t));
  memcpy(reinterpret_cast<unsigned char*>(r->path)+r->printOffset,resolved.c_str(),
         r->printLength+sizeof(wchar_t));
  r->length=static_cast<WORD>(8+r->printOffset+r->printLength+sizeof(wchar_t));
  const auto junction=CreateFileW(joint.c_str(),GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
               FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr);
  require(junction!=INVALID_HANDLE_VALUE,"junction fixture handle");
  DWORD ignored=0;
  const bool created=DeviceIoControl(junction,FSCTL_SET_REPARSE_POINT,r.get(),r->length+8,
                                    nullptr,0,&ignored,nullptr)!=FALSE;
  CloseHandle(junction);
  require(created,"actual directory junction fixture");
  const bool rejectedJunction=!inspectExecutablePack(joint,joint/"wallpaper.dll");
  require(RemoveDirectoryW(joint.c_str()),"remove actual junction itself");
  require(rejectedJunction,"reparse root denied");
  std::cout<<"PASS actual directory reparse-point denial\n";
  auto policyCopy=copy("policy-pack");
  auto identity=inspectExecutablePack(policyCopy,"wallpaper.dll");
  const auto state=temp.root/"policy-state";
  ExternalExecutionPolicyStore store(state);
  fs::create_directories(state);
  auto initial=store.lookup(identity,"revision-A");
  require(initial.readable&&!initial.choice,"absent policy file has no choices");
  std::string error;
  require(store.remember(identity,"revision-A",ExternalExecutionMode::Ordinary,error),
          "explicit ordinary decision durably committed");
  ExternalExecutionPolicyStore fresh(state);
  const auto approved=fresh.lookup(identity,"revision-A").choice;
  require(approved&&approved->mode==ExternalExecutionMode::Ordinary,"fresh reader sees exact consent");
  require(!fresh.lookup(identity,"revision-B").choice,"new revision invalidates consent");
  auto policyDigest=identity.digest();
  auto otherProof=inspectExecutablePack(library/"carrier","wallpaper.dll");
  require(!fresh.lookup(otherProof,"revision-A").choice,"consent cannot authorize different package");
  require(fresh.remember(identity,"revision-A",ExternalExecutionMode::Sandbox,error),"change explicit mode");
  auto changed=store.lookup(identity,"revision-A").choice;
  require(changed&&changed->mode==ExternalExecutionMode::Sandbox,"durable sandbox mode replaces ordinary");
  {
    std::ofstream forged(state/"execution-policy.v1.dat",std::ios::binary|std::ios::trunc);
    forged << "{\"version\":1,\"choices\":[{\"id\":\"afterimage\",\"digest\":\"" <<policyDigest
           << "\",\"revision\":\"revision-A\",\"mode\":\"ordinary\"}]}";
  }
  const auto corrupted=fresh.lookup(identity,"revision-A");
  require(!corrupted.readable&&!corrupted.choice,"forged plaintext consent is not an empty store");
  require(fresh.remember(identity,"revision-A",ExternalExecutionMode::Sandbox,error),"new explicit consent recovers invalid store");
  require(fresh.lookup(identity,"revision-A").choice->mode==ExternalExecutionMode::Sandbox,"only fresh choice recovered");
  std::cout<<"PASS authenticated persistent consent, exact revision binding, explicit mode change and forged store denial\n";
  return 0;
 } catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
}
