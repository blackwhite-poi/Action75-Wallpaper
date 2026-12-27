#pragma once
#include "PixelFluid.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace action75::detail {
struct ProceduralPixel {FluidParticle body;float size,shade,opacity,lifeRand,fadeRand,tx,ty;};
struct ProceduralInstance {float center[4],shape[4],motion[4],color[4],data[4];};
static_assert(sizeof(ProceduralInstance)==80);

// Write the CPU staging record directly in the reserved upload array. Every
// GPU attribute uses the same expression and ordering as the original path.
inline void appendProceduralFluidInstances(std::vector<ProceduralInstance>& upload,
    const ProceduralInstance& base,const std::vector<ProceduralPixel>& pixels,
    float t,float fraction,float spread,float stretch,float thinning,float diameterScale) {
  for(const auto& p:pixels){
    if(t>=.70f+.30f*p.lifeRand)continue;
    const auto& body=p.body;auto& i=upload.emplace_back(base);
    i.center[0]=(body.previousX+(body.x-body.previousX)*fraction)/1920;
    i.center[1]=(body.previousY+(body.y-body.previousY)*fraction)/720;
    float vx=body.vx,vy=body.vy,speed=std::hypot(vx,vy),tx=p.tx,ty=p.ty;
    if(speed>1){float sign=tx*vx+ty*vy<0?-1.f:1.f;tx=tx*.7f+sign*vx/speed*.3f;ty=ty*.7f+sign*vy/speed*.3f;}
    float length=std::max(std::hypot(tx,ty),.001f);i.shape[0]=tx/length;i.shape[1]=ty/length;
    i.shape[2]=p.size*spread*2*thinning/diameterScale;i.shape[3]=1+std::min(.8f,speed/250)*.55f*stretch;
    i.motion[2]=p.shade;i.motion[3]=p.opacity;
    i.data[0]=p.lifeRand;i.data[1]=p.fadeRand;i.data[2]=std::clamp((-.6f*body.nx-.8f*body.ny)*.55f,0.f,.55f);
  }
}
} // namespace action75::detail
