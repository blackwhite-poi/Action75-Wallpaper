#include "WallpaperExecutionPolicy.h"
#include <windows.h>
#include <objbase.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <nlohmann/json.hpp>
namespace fs=std::filesystem;
using json=nlohmann::json;
using namespace action75;
void require(bool condition,const char *error) {if(!condition)throw std::runtime_error(error);}
struct Temp {
  fs::path root;
  Temp() {
    GUID id{};
    require(SUCCEEDED(CoCreateGuid(&id)),"temporary identity");
    wchar_t name[64]{};
    require(StringFromGUID2(id,name,64)>0,"temporary name");
    root=fs::temp_directory_path()/(std::wstring(L"Action75ExecutionPolicyTest-")+name);
    require(fs::create_directory(root),"temporary directory");
  }
  ~Temp(){std::error_code ec;fs::remove_all(root,ec);}
};
bool rejected(const json &request,const fs::path &root,const fs::path &state) {
  try { (void)executionPolicyCommand(request,root,state);return false; }catch(...) {return true;}
}
json approval(const json &descriptor,const char *mode) {
  return {{"action","setPackExecutionPolicy"},{"packId",descriptor.at("packId")},
           {"revision",descriptor.at("revision")},{"revisionDigest",descriptor.at("revisionDigest")},
           {"mode",mode}};
}
int wmain(int argc,wchar_t **argv) {
 try{
  require(argc==2,"expected reviewed source library");
  const fs::path source=fs::absolute(argv[1])/"afterimage";
  Temp temp;
  const auto root=fs::canonical(temp.root), library=root/"wallpapers-native",state=root/"data";
  fs::create_directory(library);
  fs::copy(source,library/"afterimage",fs::copy_options::recursive);
  const json query={{"action","getPackExecutionPolicy"},{"packId","afterimage"}};
  const auto first=executionPolicyCommand(query,root,state);
  require(first["capability"]=="externalExecutable"&&first["decision"]=="needsDecision",
          "a copied official pack is not automatically trusted under arbitrary root");
  require(first["linkedMediaUnderlayPossible"]==false,"missing linked media config");
  fs::create_directories(state);
  const auto media=library/"test-underlay";
  fs::create_directory(media);
  fs::copy_file(source/"background.png",media/"test.png");
  std::ofstream(media/"manifest.json") << R"({"version":1,"id":"test-underlay","name":"Underlay","kind":"image","background":"test.png"})";
  const auto config=state/"interactive-backgrounds.json";
  auto configValue=[&](const std::string &value){std::ofstream(config,std::ios::binary|std::ios::trunc)<<value;};
  configValue(R"({"afterimage":"test-underlay"})");
  require(executionPolicyCommand(query,root,state)["linkedMediaUnderlayPossible"]==false,"no per-pack legacy mapping");
  configValue(R"({"*":"test-underlay"})");
  const auto linked=executionPolicyCommand(query,root,state);
  require(linked["linkedMediaUnderlayPossible"]==true && linked["decision"]=="needsDecision" &&
          linked["revisionDigest"]==first["revisionDigest"],"linked supported media is only prospective capacity hint");
  const json imageQuery={{"action","getPackExecutionPolicy"},{"packId","test-underlay"}};
  require(executionPolicyCommand(imageQuery,root,state)["linkedMediaUnderlayPossible"]==false,"data media itself cannot need underlay");
  const auto noAlpha=library/"test-native-no-alpha";
  fs::copy(source,noAlpha,fs::copy_options::recursive);
  std::ifstream noAlphaIn(noAlpha/"manifest.json");
  auto noAlphaManifest=json::parse(noAlphaIn);
  noAlphaIn.close();
  noAlphaManifest["id"]="test-native-no-alpha";
  noAlphaManifest.erase("desktopOpacityControl");
  std::ofstream(noAlpha/"manifest.json")<<noAlphaManifest.dump();
  const json noAlphaQuery={{"action","getPackExecutionPolicy"},{"packId","test-native-no-alpha"}};
  require(executionPolicyCommand(noAlphaQuery,root,state)["linkedMediaUnderlayPossible"]==false,"native without alpha cannot need underlay");
  configValue(R"({"*":"missing"})");
  require(executionPolicyCommand(query,root,state)["linkedMediaUnderlayPossible"]==false,"missing media catalog id");
  configValue(R"({"*":12})");
  require(executionPolicyCommand(query,root,state)["linkedMediaUnderlayPossible"]==false,"invalid config value");
  configValue(std::string(1024*1024+1,' '));
  require(executionPolicyCommand(query,root,state)["linkedMediaUnderlayPossible"]==false,"oversized config");
  configValue(R"({"*":"test-underlay"})");
  fs::remove(media/"test.png");
  require(executionPolicyCommand(query,root,state)["linkedMediaUnderlayPossible"]==false,"missing media source");
  fs::remove(config);
  auto invalid=approval(first,"trustAll");
  require(rejected(invalid,root,state),"unknown mode must reject");
  auto stale=approval(first,"ordinary");stale["revisionDigest"]=std::string(64,'0');
  require(rejected(stale,root,state),"stale content digest must reject");
  const auto approved=executionPolicyCommand(approval(first,"sandbox"),root,state);
  require(approved["decision"]=="sandbox","explicit ordinary-pool-excluded sandbox choice persisted");
  require(executionPolicyCommand(query,root,state)==approved,"fresh catalog query sees same exact choice");
  const std::string revision="v-0123456789abcdef0123456789abcdef01234567";
  const auto stage=library/".action75-import"/revision;
  fs::create_directories(stage/"wallpapers-native");
  fs::copy(source,stage/"wallpapers-native"/"afterimage",fs::copy_options::recursive);
  auto trial=query;trial["trialDirectory"]=stage.u8string();
  fs::copy_file(source/"background.png",media/"test.png");
  configValue(R"({"*":"test-underlay"})");
  const auto deferred=executionPolicyCommand(trial,root,state);
  require(deferred["linkedMediaUnderlayPossible"]==false,"trial never gets extra underlay capacity");
  fs::remove(config);

  require(deferred["capability"]=="externalExecutable"&&deferred["decision"]=="needsDecision"&&
          deferred["revisionDigest"]==first["revisionDigest"]&&deferred["revision"]!=first["revision"],
          "identical imported revision gets its own explicit choice");
  auto wrong=trial;wrong["trialDirectory"]=(root/"elsewhere"/revision).u8string();
  require(rejected(wrong,root,state),"unmanaged trial directory cannot borrow consent");
  auto choice=approval(deferred,"ordinary");choice["trialDirectory"]=stage.u8string();
  const auto stageApproved=executionPolicyCommand(choice,root,state);
  require(stageApproved["decision"]=="ordinary","explicit staged executable ordinary choice");
  // Simulate the real author-package publication: the exact original bytes
  // are moved into a version directory and only its public wrapper rewritten.
  fs::rename(library/"afterimage",root/"old-flat");
  const auto published=library/"afterimage";
  fs::create_directories(published/".action75-versions");
  const auto version=published/".action75-versions"/revision;
  fs::rename(stage/"wallpapers-native"/"afterimage",version);
  std::ifstream original(version/"manifest.json",std::ios::binary);
  auto wrapper=json::parse(original);
  original.close();
  wrapper["_action75Revision"]=revision;
  for(const auto *key:{"entry","preview","settings"})
    wrapper[key]=".action75-versions/"+revision+"/"+wrapper.at(key).get<std::string>();
  std::ofstream(published/"manifest.json")<<wrapper.dump();
  const auto current=executionPolicyCommand(query,root,state);
  require(current["decision"]=="ordinary"&&current["revision"]==stageApproved["revision"]&&
          current["revisionDigest"]==stageApproved["revisionDigest"],
          "staged decision survives exact publication without replaying original flat approval");
  std::ofstream(version/"background.png",std::ios::binary|std::ios::app)<<"changed";
  const auto modified=executionPolicyCommand(query,root,state);
  require(modified["decision"]=="needsDecision"&&modified["revisionDigest"]!=current["revisionDigest"],
          "tampered published asset invalidates choice");
  require(rejected(approval(current,"ordinary"),root,state),"stale prompt cannot approve modified published bytes");
  std::cout<<"PASS real catalog/trial policy preflight, source-bound publication, tamper and stale prompt denial\n";
  return 0;
 } catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
}
