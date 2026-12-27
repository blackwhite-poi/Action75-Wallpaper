// Generate a tiny original silent H.264 fixture using the installed Windows
// Media Foundation encoder; no extra dependency or user media.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
using Microsoft::WRL::ComPtr;
int wmain(int argc,wchar_t** argv){
  if(argc!=2)return 2;
  const auto com=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
  if(FAILED(com))return 3;
  auto finish=[](HRESULT hr){if(FAILED(hr))std::printf("fixture HRESULT 0x%08lX\n",hr);return FAILED(hr)?1:0;};
  HRESULT hr=MFStartup(MF_VERSION);
  if(FAILED(hr)){CoUninitialize();return finish(hr);}
  HRESULT result=[&]()->HRESULT{
    constexpr UINT32 w=64,h=64,fps=30;
    ComPtr<IMFSinkWriter> sink;
    HRESULT r=MFCreateSinkWriterFromURL(argv[1],nullptr,nullptr,&sink);
    if(FAILED(r))return r;
    ComPtr<IMFMediaType> output,input;
    auto common=[&](IMFMediaType* t,REFGUID subtype)->HRESULT{
      HRESULT x=S_OK;
      if(FAILED(x=t->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video))||
         FAILED(x=t->SetGUID(MF_MT_SUBTYPE,subtype))||
         FAILED(x=t->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive))||
         FAILED(x=MFSetAttributeSize(t,MF_MT_FRAME_SIZE,w,h))||
         FAILED(x=MFSetAttributeRatio(t,MF_MT_FRAME_RATE,fps,1))||
         FAILED(x=MFSetAttributeRatio(t,MF_MT_PIXEL_ASPECT_RATIO,1,1)))return x;
      return S_OK;
    };
    if(FAILED(r=MFCreateMediaType(&output))||FAILED(r=common(output.Get(),MFVideoFormat_H264))||
       FAILED(r=output->SetUINT32(MF_MT_AVG_BITRATE,128000)))return r;
    DWORD index=0;if(FAILED(r=sink->AddStream(output.Get(),&index)))return r;
    if(FAILED(r=MFCreateMediaType(&input))||FAILED(r=common(input.Get(),MFVideoFormat_NV12))||
       FAILED(r=input->SetUINT32(MF_MT_DEFAULT_STRIDE,w))||
       FAILED(r=sink->SetInputMediaType(index,input.Get(),nullptr))||
       FAILED(r=sink->BeginWriting()))return r;
    constexpr LONGLONG duration=10000000/fps;
    constexpr DWORD bytes=w*h*3/2;
    for(unsigned i=0;i<30;++i){
      ComPtr<IMFMediaBuffer> buffer;ComPtr<IMFSample> sample;BYTE* p=nullptr;DWORD cap=0;
      if(FAILED(r=MFCreateMemoryBuffer(bytes,&buffer))||
         FAILED(r=buffer->Lock(&p,&cap,nullptr)))return r;
      std::memset(p,i<15?64:180,w*h);std::memset(p+w*h,128,w*h/2);buffer->Unlock();
      if(FAILED(r=buffer->SetCurrentLength(bytes))||FAILED(r=MFCreateSample(&sample))||
         FAILED(r=sample->AddBuffer(buffer.Get()))||FAILED(r=sample->SetSampleTime(i*duration))||
         FAILED(r=sample->SetSampleDuration(duration))||FAILED(r=sink->WriteSample(index,sample.Get())))return r;
    }
    return sink->Finalize();
  }();
  MFShutdown();CoUninitialize();return finish(result);
}
