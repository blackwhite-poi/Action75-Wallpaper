#pragma once
#include <vector>
#include <algorithm>
#include "Dx12Output.h"

namespace action75 {
// On the monitor DirectComposition blends the two targets. Only the preview
// stream and diagnostic snapshots need the equivalent premultiplied CPU blend.
struct CompositedFrame {
  PlayerOutput &front;
  PlayerOutput *back;
  unsigned width() const { return front.width(); }
  unsigned height() const { return front.height(); }
  bool readFrame(const FrameReader &read, std::string &error) {
    if (!back || back->width()!=width() || back->height()!=height() || !back->hasRenderTarget())
      return front.readFrame(read,error);
    const unsigned stride=width()*4;
    std::vector<BYTE> rgba(size_t(stride)*height());
    return front.readFrame([&](UINT pitch,BYTE *fg) {
      return back->readFrame([&](UINT bgPitch,BYTE *bg) {
        for(unsigned y=0;y<height();++y){
          const auto *f=fg+y*pitch,*b=bg+y*bgPitch;
          auto *dst=rgba.data()+y*stride;
          for(unsigned i=0;i<stride;i+=4){
            const unsigned a=255-f[i+3];
            for(unsigned c=0;c<4;++c)
              dst[i+c]=BYTE(std::min(255u,f[i+c]+(b[i+c]*a+127)/255));
          }
        }
        return read(stride,rgba.data());
      },error);
    },error);
  }
  bool saveFrame(const std::filesystem::path &path,std::string &error){
    return readFrame([&](UINT pitch,BYTE *px){
      return saveRgbaFrame(path,width(),height(),pitch,px,error);
    },error);
  }
};
}
