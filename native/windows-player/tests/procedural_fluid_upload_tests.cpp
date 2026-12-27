#include "ProceduralFluidUpload.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <random>
#include <vector>
using namespace action75;
using namespace action75::detail;
float smooth(float x){x=std::clamp(x,0.f,1.f);return x*x*(3-2*x);}
void oldAppend(std::vector<ProceduralInstance>& upload,const ProceduralInstance& base,
    const std::vector<ProceduralPixel>& pixels,float t,float fraction,float spread,
    float stretch,float tear,float diameter,float scale) {
  for(const auto& p:pixels){
   if(t>=.70f+.30f*p.lifeRand)continue;const auto& body=p.body;ProceduralInstance i=base;
   i.center[0]=(body.previousX+(body.x-body.previousX)*fraction)/1920;
   i.center[1]=(body.previousY+(body.y-body.previousY)*fraction)/720;
   float vx=body.vx,vy=body.vy,speed=std::hypot(vx,vy),tx=p.tx,ty=p.ty;
   if(speed>1){float sign=tx*vx+ty*vy<0?-1.f:1.f;tx=tx*.7f+sign*vx/speed*.3f;ty=ty*.7f+sign*vy/speed*.3f;}
   float length=std::max(std::hypot(tx,ty),.001f);i.shape[0]=tx/length;i.shape[1]=ty/length;
   const float thinning=1-tear*.45f*smooth((t-.42f)/.55f);
   i.shape[2]=p.size*spread*2*thinning/(diameter*scale);i.shape[3]=1+std::min(.8f,speed/250)*.55f*stretch;
   i.motion[2]=p.shade;i.motion[3]=p.opacity;
   i.data[0]=p.lifeRand;i.data[1]=p.fadeRand;i.data[2]=std::clamp((-.6f*body.nx-.8f*body.ny)*.55f,0.f,.55f);
   upload.push_back(i);
  }
}
struct Hit{std::vector<ProceduralPixel> pixels;ProceduralInstance base{};};
std::vector<Hit> build(unsigned n,unsigned groupSize){
 std::mt19937 rng(987654+n);auto r=[&]{return float(rng()&0xffffff)/16777216.f;};
 std::vector<Hit> result((n+groupSize-1)/groupSize);
 std::vector<FluidParticle*> bodies;
 for(unsigned hit=0;hit<result.size();++hit){
   auto& h=result[hit];h.pixels.resize(std::min(groupSize,n-hit*groupSize));
   h.base.center[0]=r();h.base.center[1]=r();h.base.center[3]=r();
   h.base.color[0]=r();h.base.color[1]=r();h.base.color[2]=r();h.base.data[3]=.8f;
   for(auto& p:h.pixels){
     p.body.x=h.base.center[0]*1800+60+(r()-.5f)*80;p.body.y=h.base.center[1]*600+60+(r()-.5f)*80;
     p.body.previousX=p.body.x;p.body.previousY=p.body.y;
     p.body.vx=(r()-.5f)*300;p.body.vy=(r()-.5f)*300;
     p.body.spacing=3+r()*4;p.body.mass=p.body.spacing*p.body.spacing;
     p.size=p.body.spacing;p.shade=r()*1.3f;p.opacity=.85f+r()*.15f;p.lifeRand=r();p.fadeRand=r();p.tx=r()-.5f;p.ty=r()-.5f;
     bodies.push_back(&p.body);
   }
 }
 // Actual solver produces the input bodies outside the upload timing.
 PixelFluid fluid;for(unsigned i=0;i<3;++i)fluid.step(bodies,1.f/120,{});
 return result;
}
void frame(bool old,const std::vector<Hit>& hits,unsigned tick,std::vector<ProceduralInstance>& out){
 out.clear();
 const float fraction=float(tick%13)/13,spread=.75f+float(tick%7)*.35f,stretch=.3f+float(tick%11)*.17f,
       tear=float(tick%9)*.1f,diameter=48.f+float(tick%9)*48,scale=.5f+float(tick%6)*.4f;
 for(unsigned h=0;h<hits.size();++h){
   const float age=float((tick+h*3)%61)/60;
   auto base=hits[h].base;base.center[2]=age;
   if(old)oldAppend(out,base,hits[h].pixels,age,fraction,spread,stretch,tear,diameter,scale);
   else appendProceduralFluidInstances(out,base,hits[h].pixels,age,fraction,spread,stretch,
       1-tear*.45f*smooth((age-.42f)/.55f),diameter*scale);
 }
}
template<class A,class B> bool equal(const A& a,const B& b){
 return a.size()==b.size()&&(a.empty()||!std::memcmp(a.data(),b.data(),a.size()*sizeof(ProceduralInstance)));
}
int main(){
 for(auto n:{128u,1024u,4096u}){
   auto hits=build(n,256);
   std::vector<ProceduralInstance> old,now;old.reserve(24*256);now.reserve(24*256);
   const auto oldCap=old.capacity(),newCap=now.capacity();
   for(unsigned tick=0;tick<123;++tick){
     frame(true,hits,tick,old);frame(false,hits,tick,now);
     if(!equal(old,now)){std::cerr<<"bitwise upload parity failed at "<<n<<" particles, step "<<tick<<'\n';return 1;}
   }
   if(old.capacity()!=oldCap||now.capacity()!=newCap)return 2;
 }
 std::cout<<"PASS exact 80-byte fluid instance upload and stable reserved capacity (369 frames)\n";
}
