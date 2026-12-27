#include "WallpaperExecutionPolicy.h"
#include "ExternalExecutionPolicy.h"
#include "NativePath.h"
#include "AsciiIdentifier.h"
#include <windows.h>
#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace action75 {
namespace fs=std::filesystem;
using json=nlohmann::json;
namespace {
void require(bool valid,const char *error) {
  if(!valid) throw std::runtime_error(error);
}
fs::path normalized(const fs::path &path) {
  return nativeAbsolutePath(path);
}
std::string scopeHash(const fs::path &path) {
  return sha256Text(normalized(fs::canonical(path)).generic_u8string());
}
bool samePath(const fs::path &left,const fs::path &right) {
  return !left.empty()&&!right.empty()&&comparisonPath(left)==comparisonPath(right);
}
bool sameExistingPath(const fs::path &left,const fs::path &right) {
  std::error_code a,b;
  const auto canonicalLeft=fs::canonical(left,a), canonicalRight=fs::canonical(right,b);
  return !a&&!b&&samePath(canonicalLeft,canonicalRight);
}
bool actualInstall(const fs::path &root) {
  if(root.empty()) return false;
  wchar_t module[32768]{};
  const auto size=GetModuleFileNameW(nullptr,module,32768);
  return size&&size<32768&&sameExistingPath(fs::path(std::wstring(module,size)),
                                root/L"dist/Action75Native/Action75Native.exe");
}
bool releaseOrigin(const Pack &pack,const VerifiedExecutablePack &identity,
                   const fs::path &root,std::string_view trialRevision) {
  // Only the original installation tree can receive a release route.
  return identity.isOfficial() && trialRevision.empty() && pack.importedRevision.empty() &&
         actualInstall(root) && sameExistingPath(pack.directory,root/L"wallpapers-native"/fs::u8path(pack.id)) &&
         sameExistingPath(identity.root(),pack.directory) && pack.id==identity.id();
}
std::string revisionFor(const Pack &pack,const VerifiedExecutablePack &identity,
                        const fs::path &root,std::string_view trialRevision) {
  if(!trialRevision.empty()) {
    require(validImportedRevision(trialRevision),"Invalid executable import revision");
    const auto stage=pack.directory.parent_path().parent_path();
    require(validateExecutionTrialDirectory(root,stage)==trialRevision &&
            samePath(identity.root(),stage/L"wallpapers-native"/fs::u8path(pack.id)),
            "Executable trial package changed");
    const auto library=stage.parent_path().parent_path();
    return std::string(trialRevision)+"@"+scopeHash(library);
  }
  if(!pack.importedRevision.empty()) {
    require(validImportedRevision(pack.importedRevision)&&
            samePath(identity.root(),pack.directory/L".action75-versions"/fs::u8path(pack.importedRevision)),
            "Executable import revision changed");
    return pack.importedRevision+"@"+scopeHash(pack.directory.parent_path());
  }
  return "flat@"+scopeHash(identity.root());
}
// Merely a prospective preview Job capacity hint, never execution authority.
bool linkedMediaUnderlayPossible(const Pack &pack, const std::vector<Pack> &catalog,
                                 const fs::path &root) noexcept {
  if(!pack.supported || pack.kind!="native" || pack.desktopOpacityControl.empty())
    return false;
  try {
    // Match Player::syncMedia's validated catalog and bounded global config.
    const auto config=root/L"data/interactive-backgrounds.json";
    WIN32_FILE_ATTRIBUTE_DATA stamp{};
    if(!GetFileAttributesExW(config.c_str(),GetFileExInfoStandard,&stamp) ||
       (stamp.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) || stamp.nFileSizeHigh ||
       stamp.nFileSizeLow>1024*1024) return false;
    std::ifstream input(config,std::ios::binary);
    if(!input) return false;
    input.seekg(0,std::ios::end);
    const auto size=input.tellg();
    if(size<0 || size>1024*1024) return false;
    input.seekg(0);
    const auto id=json::parse(input).value("*",std::string{});
    if(id.empty()) return false;
    const auto media=std::find_if(catalog.begin(),catalog.end(),[&](const Pack &p) {
      return p.id==id && p.supported && (p.kind=="image" || p.kind=="video");
    });
    WIN32_FILE_ATTRIBUTE_DATA source{};
    return media!=catalog.end() &&
           GetFileAttributesExW(media->background.c_str(),GetFileExInfoStandard,&source) &&
           !(source.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY);
  } catch(...) { return false; }
}
ExecutableLaunch launch(const Pack &pack,const fs::path &root,const fs::path &state,
                        std::string_view trialRevision, const VerifiedExecutablePack *candidate=nullptr) {
  ExecutableLaunch result;
  result.packId=pack.id;
  if(pack.kind!="native" && pack.nativeModule.empty()) {
    result.route=ExecutableRoute::DataOnly;
    return result;
  }
  try {
    require(pack.kind=="native"&&pack.supported&&!pack.nativeModule.empty(),
            "Executable wallpaper is not supported");
    require(!root.empty()&&!state.empty(),"Executable wallpaper requires an explicit execution policy root");
    auto local=candidate?VerifiedExecutablePack{}:inspectExecutablePack(pack.resourceDirectory,pack.nativeModule);
    const auto &identity=candidate?*candidate:local;
    require(bool(identity)&&samePackId(pack.id,identity.id())&&
            samePath(identity.root(),pack.resourceDirectory),"Cannot verify executable wallpaper contents");
    result.digest=identity.digest();
    result.revision=revisionFor(pack,identity,root,trialRevision);
    const bool released=releaseOrigin(pack,identity,root,trialRevision);
    // Fixed built-ins never had a user-selectable execution mode. For other
    // packs, an upgrade may newly recognize an already sandboxed version.
    if(released && identity.isBuiltin()) {
      result.route=ExecutableRoute::Builtin;
      return result;
    }
    const auto [choice,readable]=ExternalExecutionPolicyStore(state).lookup(identity,result.revision);
    result.route=decideExecutableRoute(identity,result.revision,choice,released && readable);
    // Only the installed player may apply a distribution default in the
    // configured library or its verified import stage. User choices win.
    // Legacy override directories cannot silently displace a shipped pack.
    if(result.route==ExecutableRoute::NeedsDecision && readable && !choice &&
       identity.hasOrdinaryDefault() && actualInstall(root) &&
       (!trialRevision.empty() ||
        sameExistingPath(pack.directory,wallpaperDirectories(root).front()/fs::u8path(pack.id))))
      result.route=ExecutableRoute::ExternalOrdinary;
    if(result.route==ExecutableRoute::NeedsDecision)
      result.error="This executable wallpaper revision requires an explicit sandbox or ordinary-worker choice";
    else if(result.route==ExecutableRoute::Reject)
      result.error="Executable wallpaper policy rejected";
  } catch(const std::exception &e) {
    result.route=ExecutableRoute::Reject;
    result.error=e.what();
  }
  return result;
}
} // namespace
std::string validateExecutionTrialDirectory(const fs::path &root,const fs::path &stage) {
  require(!root.empty()&&stage.is_absolute(),"Executable trial requires a managed staging directory");
  for(const auto &part:stage)
    require(part!=L"..","Executable trial path traversal");
  const auto revision=stage.filename().u8string();
  require(validImportedRevision(revision),"Invalid executable trial revision");
  const auto library=wallpaperDirectories(root).front();
  require(samePath(stage,library/L".action75-import"/fs::u8path(revision)),
          "Executable trial is outside the configured import stage");
  const auto plain=fs::canonical(stage);
  require(samePath(stage,plain),"Executable trial directory is redirected");
  return revision;
}
ExecutableLaunch resolveExecutableLaunch(const Pack &pack,const fs::path &root,const fs::path &state,
                                         std::string_view trialRevision) {
  return launch(pack,root,state,trialRevision);
}
json executionPolicyDescriptor(const ExecutableLaunch &result) {
  if(result.route==ExecutableRoute::Reject)
    throw std::runtime_error(result.error.empty()?"Executable wallpaper rejected":result.error);
  const char *capability="externalExecutable",*decision="needsDecision";
  switch(result.route) {
    case ExecutableRoute::DataOnly: capability="dataOnly";decision="ordinary";break;
    case ExecutableRoute::Builtin: capability="builtin";decision="ordinary";break;
    case ExecutableRoute::OfficialOrdinary: capability="official";decision="ordinary";break;
    case ExecutableRoute::ExternalOrdinary: decision="ordinary";break;
    case ExecutableRoute::ExternalSandbox: decision="sandbox";break;
    case ExecutableRoute::NeedsDecision: break;
    default: throw std::runtime_error("Invalid execution policy route");
  }
  return {{"packId",result.packId},{"revisionDigest",result.digest},{"revision",result.revision},
          {"capability",capability},{"decision",decision},{"reason",result.error}};
}
json executionPolicyCommand(const json &request,const fs::path &root,const fs::path &state) {
  const auto action=request.at("action").get<std::string>();
  require(action=="getPackExecutionPolicy"||action=="setPackExecutionPolicy","Invalid execution policy action");
  const auto id=request.at("packId").get<std::string>();
  require(validAsciiIdentifier(id,128),"Invalid execution policy wallpaper ID");
  std::string trialRevision;
  auto directory=root;
  if(request.contains("trialDirectory")) {
    directory=fs::u8path(request.at("trialDirectory").get<std::string>());
    trialRevision=validateExecutionTrialDirectory(root,directory);
  }
  auto current=packs(directory);
  if(!trialRevision.empty()) require(current.size()==1,"Invalid executable trial catalog");
  const auto found=std::find_if(current.begin(),current.end(),[&](const Pack &pack){return pack.id==id;});
  require(found!=current.end()&&found->supported,"Wallpaper is unavailable for execution policy");
  if(!trialRevision.empty())
    require(samePath(found->directory,directory/L"wallpapers-native"/fs::u8path(id)),
            "Executable trial catalog did not select the staged candidate");
  VerifiedExecutablePack proof;
  if(found->kind=="native")
    proof=inspectExecutablePack(found->resourceDirectory,found->nativeModule);
  auto result=launch(*found,root,state,trialRevision,&proof);
  if(action=="setPackExecutionPolicy") {
    require(result.route==ExecutableRoute::NeedsDecision ||
            result.route==ExecutableRoute::ExternalSandbox ||
            result.route==ExecutableRoute::ExternalOrdinary,"Only an external executable needs a user choice");
    require(request.at("revisionDigest")==result.digest && request.at("revision")==result.revision,
            "Executable wallpaper changed; choose its execution mode again");
    const auto chosen=request.at("mode").get<std::string>();
    require(chosen=="sandbox"||chosen=="ordinary","Choose sandbox or ordinary mode explicitly");
    const auto mode=chosen=="ordinary"?ExternalExecutionMode::Ordinary:ExternalExecutionMode::Sandbox;
    std::string error;
    if(!ExternalExecutionPolicyStore(state).remember(proof,result.revision,mode,error))
      throw std::runtime_error(error);
    // Don't re-open mutable paths on ACK. The pin is held through this durable
    // commit. The actual launch will independently inspect source+stage again.
    result.route=mode==ExternalExecutionMode::Ordinary?ExecutableRoute::ExternalOrdinary:ExecutableRoute::ExternalSandbox;
    result.error.clear();
  }
  auto descriptor=executionPolicyDescriptor(result);
  descriptor["linkedMediaUnderlayPossible"]=trialRevision.empty() &&
      linkedMediaUnderlayPossible(*found,current,root);
  return descriptor;
}
} // namespace action75
