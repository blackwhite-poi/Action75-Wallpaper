#include "BuiltInDataScene.h"
#include "OptionalGraphics.h"
#include "BuiltInDataPins.h"
#include "EffekseerBackend.h"
#include "FieldEffect.h"
#include "FireworksScene.h"
#include "GlassShatter.h"
#include "KeycapEffect.h"
#include "ProceduralBurst.h"
#include "WaterSurface.h"
#include <algorithm>
#include <cmath>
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
void require(bool ok,const char* error){if(!ok) throw std::runtime_error(error);}
fs::path dataAsset(const fs::path& root,const std::string& rel){
  if(rel.empty()) return {};
  const auto p=fs::u8path(rel);
  require(!p.has_root_path(),"Data wallpaper path must be relative");
  auto out=root;
  for(auto it=p.begin();it!=p.end();++it){
    const auto name=it->wstring();
    require(!name.empty() && name!=L"." && name!=L".." && name.back()!=L'.' &&
        name.back()!=L' ' && name.find(L':')==name.npos,"Invalid data wallpaper asset path");
    out/=*it;
  }
  return out;
}
float bounded(const json& d,const char* key,float low,float high){
  const auto v=d.at(key).get<float>(); require(std::isfinite(v)&&v>=low&&v<=high,"Invalid data scene number"); return v;
}
}
struct BuiltInDataScene::Impl {
  explicit Impl(const fs::path& root):pins(root){}
  detail::BuiltInDataPins pins;
  NativeRenderer renderer;
  EffekseerBackend effects;
  PackAppearance appearance;
  std::unique_ptr<PackSettingsStore> schema;
  std::unique_ptr<SpriteBurst> sprite;
  std::unique_ptr<KeycapEffect> keycaps;
  std::unique_ptr<FieldEffect> field;
  std::unique_ptr<ProceduralBurst> procedural;
  std::unique_ptr<WaterSurface> water;
  std::unique_ptr<FireworksScene> fireworks;
  std::unique_ptr<GlassShatter> glass;
  std::vector<int> effectIds;
  std::optional<VariantPlaybackState> playback;
  std::string id,kind;
  unsigned width=0,height=0;
  bool paused=false, clockSet=false, effectsReady=false;
  double lastFrame=0;
  std::uint64_t randomState=0xa751db925u;
  float scale=1;
  std::uint32_t evicted=0;
  bool apply(const json& values,std::string& error){
    const auto profile=schema->prepare(id,values);
    const auto next=PackSettingsStore::evaluate(profile);
    std::vector<EffekseerBackend::UniformValue> uniforms;
    for(const auto& v:next.uniforms) uniforms.push_back({v.name,v.component,v.value});
    for(int e:effectIds) if(!effects.ValidateMaterialUniforms(e,uniforms,error))return false;
    appearance=next;
    if(water)water->configure(appearance);
    if(fireworks)fireworks->configure(appearance);
    if(glass)glass->configure(appearance);
    if(procedural)procedural->configure(appearance);
    if(field)field->configure(appearance);
    if(keycaps)keycaps->configure(appearance);
    renderer.setMediaPlacement(appearance.backgroundFit,appearance.backgroundZoom,appearance.backgroundPanX,appearance.backgroundPanY);
    renderer.setBackgroundAppearance(appearance.backgroundBrightness,appearance.backgroundSaturation,appearance.backgroundHue,
      appearance.backgroundColor,appearance.backgroundStyle==1);
    if(sprite){
      sprite->setBrightness(appearance.brightness);sprite->setScale(appearance.scale);sprite->setIntensity(appearance.intensity);
      sprite->setColor(appearance.color);sprite->setDuration(appearance.spriteDuration);sprite->setSpeed(appearance.speed);
      sprite->setColorGrade(appearance.saturation,0,appearance.resolvedPaletteColors,appearance.paletteOverride);
    }
    if(effectsReady){
      effects.SetAppearance(appearance.scale,appearance.brightness,appearance.intensity,appearance.color,appearance.speed);
      effects.SetDynamicInputs(appearance.dynamicInputs);
      effects.SetColorGrade(appearance.saturation,0,appearance.resolvedPaletteColors,appearance.paletteOverride);
      for(int e:effectIds)if(!effects.SetMaterialUniforms(e,uniforms,error))return false;
      if(appearance.playback){if(!playback)playback.emplace();playback->configure(*appearance.playback);}else playback.reset();
    }
    if(appearance.intensity==0)reset();
    return true;
  }
  void reset(){
    if(water)water->clear();if(fireworks)fireworks->clear();if(glass)glass->clear();if(procedural)procedural->clear();
    if(field)field->clear();if(keycaps)keycaps->clear();if(sprite)sprite->clear();
    if(playback)playback->rewind();if(effectsReady)effects.StopAll();
  }
  void key(double now,float x,float y,const char* code){
    if(paused||appearance.intensity==0||!std::isfinite(x)||!std::isfinite(y)||x<0||x>1||y<0||y>1)return;
    if(water){water->push({x,y});return;}
    if(glass){glass->push(now,x,y);return;}
    if(fireworks){if(!code||!*code||fireworks->readyForKeyBurst())fireworks->push(now,x,y);return;}
    if(procedural){procedural->push(now,x,y);return;}
    if(field){field->push(now,x,y);return;}
    if(keycaps){keycaps->push(code?code:"",now);return;}
    if(sprite){sprite->push(now,x,y);return;}
    if(effectIds.empty())return;
    auto random=[&](std::size_t n){randomState^=randomState>>12;randomState^=randomState<<25;randomState^=randomState>>27;
      return static_cast<std::size_t>((randomState*2685821657736338717ull)%n);};
    auto pick=std::optional<std::size_t>{};
    if(playback){if(code&&*code&&!playback->readyForKeyBurst())return;
      const auto slot=playback->choose(random);if(!slot||slot>effectIds.size())return;pick=slot-1;}
    const bool idle=effects.CatchUpIdle();
    if(effects.ActiveEffectCount()>=64){if(!effects.StopOldest())return;++evicted;}
    const bool active=!idle&&effects.HasActiveEffects();
    const auto index=pick?*pick:random(effectIds.size());
    if(effects.PlayAt(effectIds[index],x*width,y*height,scale)>=0&&!active){lastFrame=now;clockSet=true;}
  }
  bool moving()const {
    return renderer.isAnimated() || (!paused&&((water&&water->hasMotion()) ||
      (fireworks&&fireworks->count())||(glass&&glass->count())||(procedural&&procedural->count())||
      (field&&field->animated())||(keycaps&&(keycaps->count()||keycaps->animated()))||(sprite&&sprite->count())||
      (effectsReady&&effects.HasVisibleEffects())));
  }
};
BuiltInDataScene::BuiltInDataScene()=default;
BuiltInDataScene::~BuiltInDataScene()=default;
bool BuiltInDataScene::load(const fs::path& root,const std::string& payload,
     ID3D11Device* device,ID3D11DeviceContext* context,unsigned width,unsigned height,std::string& error){
  try {
    require(payload.size()<128*1024,"Invalid data renderer request size");
    auto d=json::parse(payload);require(d.is_object()&&d.at("version")==1,"Unsupported data renderer request");
    auto s=std::make_unique<Impl>(root);
    s->id=d.at("id").get<std::string>();s->kind=d.at("kind").get<std::string>();
    require(PackSettingsStore::validPackId(s->id)&&supportedKind(s->kind),"Invalid data renderer selection");
    auto asset=[&](const char* k){return dataAsset(root,d.at(k).get<std::string>());};
    auto bg=asset("background"), canvas=asset("canvas"), settings=asset("settings");
    const bool media=s->kind=="image"||s->kind=="video";
    require(!media||!bg.empty(),"Missing media background");
        if(media){
      auto ext=bg.extension().wstring();std::transform(ext.begin(),ext.end(),ext.begin(),::towlower);
      const std::wstring_view formats=s->kind=="video"?L"|.mp4|.m4v|.mov|.wmv|.mkv|.webm|":L"|.png|.jpg|.jpeg|.bmp|.tif|.tiff|.webp|";
      require(!ext.empty()&&formats.find(L"|"+ext+L"|")!=formats.npos,"Unsupported data media format");
    }
    const auto mediaPin=s->pins.verifyTree(media?bg:fs::path{});
    const auto checkedAsset=[&](const fs::path& file){
      if(!file.empty())s->pins.requireFile(file);
      return file;
    };
    checkedAsset(bg);checkedAsset(canvas);checkedAsset(settings);
    require(width>0&&height>0&&width<=16384&&height<=16384,"Invalid data output size");
    s->width=width;s->height=height;s->scale=bounded(d,"scale",0.000001f,1000);
    require(s->renderer.initializeForPlugin(device,context,width,height,error),"Initialize data renderer");
    s->renderer.allowBackdropCopy(d.at("allowBackdropCopy").get<bool>());
    s->schema=std::make_unique<PackSettingsStore>(fs::current_path()/L"compiled-data-state");
    s->schema->registerPack(s->id,root,settings,s->kind);
    if (s->kind=="spriteBurst" || s->kind=="proceduralBurst" || s->kind=="effekseer")
      require(detail::shaderCompilerAvailable(), "This effect requires D3DCompile from d3dcompiler_47.dll");
    const auto& sp=d.at("sprite");
    if(s->kind=="spriteBurst"){
      SpriteBurst::Params p{sp.at("columns").get<unsigned>(),sp.at("rows").get<unsigned>(),
        bounded(sp,"duration",.12f,3),bounded(sp,"diameter",48,440),sp.at("multiply").get<bool>()};
      require(SpriteBurst::valid(p),"Invalid atlas dimensions");
      s->sprite=std::make_unique<SpriteBurst>();
      if(!s->sprite->load(device,checkedAsset(asset("effect")),p,error,!d.at("preferVolumeAtlas").get<bool>()))return false;
    }else if(s->kind=="waterSurface"){
      s->water=std::make_unique<WaterSurface>();if(!s->water->load(device,context,width,height,error))return false;
    }else if(s->kind=="fireworks"){
      s->fireworks=std::make_unique<FireworksScene>();if(!s->fireworks->load(device,width,height,error))return false;
    }else if(s->kind=="glassShatter"){
      s->glass=d.at("deterministic").get<bool>()?std::make_unique<GlassShatter>(0xa751u):std::make_unique<GlassShatter>();if(!s->glass->load(device,error))return false;
    }else if(s->kind=="proceduralBurst"){
      const auto style=d.at("proceduralStyle").get<unsigned>();require(style<=1,"Invalid procedural style");
      s->procedural=std::make_unique<ProceduralBurst>();
      if(!s->procedural->load(device,style,bounded(sp,"diameter",48,500),bounded(sp,"duration",.12f,3),error,checkedAsset(asset("filmShapes"))))return false;
    }else if(s->kind=="field"){
      const auto theme=d.at("fieldTheme").get<unsigned>();require(theme<=3,"Invalid field theme");
      auto layout=checkedAsset(asset("layout"));
      if(theme==2)s->pins.requireFile(FieldEffect::wordmarkAsset(layout));
      s->field=std::make_unique<FieldEffect>();if(!s->field->load(device,layout,theme,error))return false;
    }else if(s->kind=="keycap"){
      s->keycaps=std::make_unique<KeycapEffect>();if(!s->keycaps->load(device,checkedAsset(asset("layout")),error))return false;
    }else if(s->kind=="effekseer"){
      const auto& arr=d.at("effects");require(arr.is_array()&&!arr.empty()&&arr.size()<=32,"Invalid effect variants");
      if(!s->effects.Initialize(device,context)){error=s->effects.LastError();return false;}
      s->effectsReady=true;s->effects.Resize(width,height);
      for(std::size_t i=0;i<arr.size();++i){
        const int e=s->effects.LoadEffect(checkedAsset(dataAsset(root,arr[i].get<std::string>())),
          d.at("runtimeControls").get<bool>(),i,root,[&](const fs::path& file){s->pins.requireFile(file);});
        if(e<0){error=s->effects.LastError();return false;}s->effectIds.push_back(e);
      }
    }
    if(!canvas.empty()){require(s->kind=="effekseer"&&bg.empty(),"Invalid cached canvas");
      if(!s->renderer.loadCanvasBackground(canvas,error))return false;
    }else if(!bg.empty()&&!s->renderer.loadBackground(bg,error,s->sprite?4194304u:33554432u,media))return false;
    // The ordinary data candidate is not selectable until its first video frame decodes.
    if(!s->renderer.waitForBackgroundFrame(error))return false;
    if(!s->apply(d.at("values"),error))return false;
    if(s->effectsReady)s->effects.SetBackground(s->renderer.background());
    // Static image WIC decoding has fully copied pixels into an immutable GPU
    // texture, and all path/tree/schema validation was completed under pins.
    // No later image render reads the original asset. Retiring only its source
    // handle permits the manager's atomic replacement/recovery workflow;
    // the existing pixels stay owned by this worker until its scene retires.
    if(s->kind=="image")s->pins.release(mediaPin);
    impl_=std::move(s);return true;
  }catch(const std::exception& e){error=e.what();return false;}
}
bool BuiltInDataScene::event(const A75Event& event,std::string& error){
  if(!impl_){error="Data scene not initialized";return false;} auto& s=*impl_;
  try{
    switch(event.type){
      case A75_KEY_DOWN:s.key(event.seconds,event.x,event.y,event.code);break;
      case A75_SETTINGS:if(!s.apply(json::parse(event.settings_json),error))return false;break;
      case A75_PAUSE:s.paused=true;s.renderer.setBackgroundPaused(true);break;
      case A75_RESUME:s.paused=false;s.renderer.setBackgroundPaused(false);s.clockSet=false;break;
      case A75_INPUT_RESET:s.reset();break;
      case A75_RESIZE:if(event.width!=s.width||event.height!=s.height){error="Data scene requires a new target on resize";return false;}break;
      default:break;
    }return true;
  }catch(const std::exception& e){error=e.what();return false;}
}
bool BuiltInDataScene::render(const A75Frame& frame,int32_t& delay,std::string& error){
  if(!impl_||!impl_->renderer.setPluginTarget(frame.target)){error="Invalid compiled data target";return false;}
  auto& s=*impl_;const auto now=frame.seconds;
  const auto elapsed=s.clockSet?static_cast<float>((std::max)(0.0,now-s.lastFrame)):0.f;
  s.lastFrame=now;s.clockSet=true;
  s.renderer.beginFrame(s.water||s.fireworks||s.glass);
  auto* c=s.renderer.context();const auto w=s.width,h=s.height;
  bool drawn=true;
  if(s.water)drawn=s.water->draw(c,w,h,now,s.paused,error);
  else if(s.fireworks)drawn=s.fireworks->draw(c,w,h,now,error);
  else if(s.glass)drawn=s.glass->draw(c,w,h,now,error);
  else if(s.procedural)drawn=s.procedural->draw(c,w,h,now,s.paused,error);
  else if(s.field)drawn=s.field->draw(c,w,h,now,s.paused,error);
  else if(s.keycaps)drawn=s.keycaps->draw(c,w,h,now,error);
  else if(s.sprite&&!s.paused)drawn=s.sprite->draw(c,w,h,now,error);
  if(drawn&&!s.paused&&s.effectsReady&&s.effects.HasActiveEffects()){
    s.effects.SetBackground(s.renderer.background());
    s.effects.UpdateForFrame((std::min)(elapsed,.1f)*s.appearance.speed);
    drawn=s.effects.Draw();if(!drawn)error=s.effects.LastError();
  }
  if(drawn&&!s.renderer.backgroundError().empty()){error=s.renderer.backgroundError();drawn=false;}
  delay=s.moving()?0:-1;return drawn;
}
BuiltInDataMetrics BuiltInDataScene::metrics()const noexcept{
  if(!impl_)return {};
  const auto& s=*impl_;BuiltInDataMetrics m;
  m.effects=static_cast<std::uint32_t>(s.water?std::size_t(s.water->hasWaves()):s.fireworks?s.fireworks->count():
    s.glass?s.glass->count():s.procedural?s.procedural->count():s.field?s.field->count():
    s.keycaps?s.keycaps->count():s.sprite?s.sprite->count():s.effectsReady?s.effects.ActiveEffectCount():0);
  m.particles=static_cast<std::uint32_t>(s.fireworks?s.fireworks->particleCount():s.procedural?s.procedural->particleCount():
    s.effectsReady?s.effects.ActiveParticleCount():0);
  m.evicted=s.evicted;m.atlas=s.sprite?(s.sprite->volumeAtlas()?3u:2u):0u;
  m.backgroundCopy=s.renderer.usingBackdropCopy();return m;
}
} // namespace action75
