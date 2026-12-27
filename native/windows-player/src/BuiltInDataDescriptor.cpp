#include "BuiltInDataScene.h"
#include "NativePath.h"
#include <stdexcept>
namespace action75 {
namespace fs=std::filesystem;
using json=nlohmann::json;
namespace {
bool supportedKind(const std::string& k) {
  return k=="image" || k=="video" || k=="effekseer" || k=="spriteBurst" ||
      k=="fireworks" || k=="waterSurface" || k=="glassShatter" ||
      k=="proceduralBurst" || k=="field" || k=="keycap";
}
void require(bool ok,const char* error){if(!ok)throw std::runtime_error(error);}
std::string relativeData(const fs::path& root,const fs::path& source){
  if(source.empty())return {};
  const auto relative=comparisonPath(source).lexically_relative(comparisonPath(root));
  require(!relative.empty()&&!relative.has_root_path(),"Data wallpaper asset outside package");
  for(const auto& part:relative){
    const auto name=part.wstring();
    require(!name.empty()&&name!=L"."&&name!=L".."&&name.back()!=L'.'&&name.back()!=L' '&&
      name.find(L':')==name.npos,"Invalid data wallpaper asset path");
  }
  return relative.generic_u8string();
}
}
BuiltInDataRequest makeBuiltInDataRequest(const Pack& pack,const json& values,
                                            bool preferVolumeAtlas,bool allowBackdropCopy,bool deterministic){
  require(pack.supported && supportedKind(pack.kind) && !pack.usesD3D12 && pack.nativeModule.empty(),"Unsupported compiled data wallpaper");
  const auto root=pack.importedRevision.empty()?pack.directory:
      pack.directory/L".action75-versions"/fs::u8path(pack.importedRevision);
  auto path=[&](const fs::path& f){return relativeData(root,f);};
  json effects=json::array();for(const auto& effect:pack.effects)effects.push_back(path(effect));
  auto payload=json{{"version",1},{"id",pack.id},{"kind",pack.kind},{"background",path(pack.background)},
    {"canvas",path(pack.canvasEffect)},{"settings",path(pack.settings)},{"effect",path(pack.effect)},
    {"effects",effects},{"layout",path(pack.layout)},{"filmShapes",path(pack.filmShapes)},
    {"scale",pack.scale},{"runtimeControls",pack.runtimeControls},{"fieldTheme",pack.fieldTheme},
    {"proceduralStyle",pack.proceduralStyle},{"sprite",{{"columns",pack.sprite.columns},{"rows",pack.sprite.rows},
      {"diameter",pack.sprite.diameter},{"duration",pack.sprite.duration},{"multiply",pack.sprite.multiply}}},
    {"preferVolumeAtlas",preferVolumeAtlas},{"allowBackdropCopy",allowBackdropCopy},{"deterministic",deterministic},{"values",values}};
  auto encoded=payload.dump(); require(encoded.size()<128*1024,"Data scene description exceeds mailbox");
  return {root,std::move(encoded)};
}

} // namespace action75
