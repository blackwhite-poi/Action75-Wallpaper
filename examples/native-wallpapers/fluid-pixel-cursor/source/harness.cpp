// Offscreen WARP harness for Fluid Pixel Cursor wallpaper.
#include "Action75Wallpaper.h"
#include <wincodec.h>
#include <wrl/client.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

static bool save_png(const wchar_t *path, const unsigned char *rgba, UINT w, UINT h, UINT pitch) {
    ComPtr<IWICImagingFactory> f;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    if (FAILED(hr)) { std::printf("wic factory hr=0x%lx\n", hr); return false; }
    ComPtr<IWICStream> st;
    if (FAILED(hr = f->CreateStream(&st))) { std::printf("stream hr=0x%lx\n", hr); return false; }
    if (FAILED(hr = st->InitializeFromFilename(path, GENERIC_WRITE))) { std::printf("initfile hr=0x%lx\n", hr); return false; }
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(hr = f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) { std::printf("enc hr=0x%lx\n", hr); return false; }
    if (FAILED(hr = enc->Initialize(st.Get(), WICBitmapEncoderNoCache))) { std::printf("enc init hr=0x%lx\n", hr); return false; }
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(hr = enc->CreateNewFrame(&fr, nullptr))) { std::printf("frame hr=0x%lx\n", hr); return false; }
    if (FAILED(hr = fr->Initialize(nullptr))) { std::printf("fr init hr=0x%lx\n", hr); return false; }
    if (FAILED(hr = fr->SetSize(w, h))) { std::printf("size hr=0x%lx\n", hr); return false; }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppRGBA;
    if (FAILED(hr = fr->SetPixelFormat(&fmt))) { std::printf("fmt hr=0x%lx\n", hr); return false; }
    std::vector<unsigned char> buf(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y) memcpy(&buf[size_t(y) * w * 4], rgba + size_t(y) * pitch, w * 4);
    if (fmt == GUID_WICPixelFormat32bppBGRA) {
        for (size_t i = 0; i < buf.size(); i += 4) std::swap(buf[i], buf[i + 2]);
    }
    if (FAILED(hr = fr->WritePixels(h, w * 4, UINT(buf.size()), buf.data()))) { std::printf("write hr=0x%lx\n", hr); return false; }
    fr->Commit();
    enc->Commit();
    return true;
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 4) { std::puts("usage: harness <dll> <packdir> <outprefix> [width height] [settingsjson]"); return 1; }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    UINT W = argc > 5 ? _wtoi(argv[4]) : 1920, H = argc > 5 ? _wtoi(argv[5]) : 720;
    std::string settings = "{}";
    if (argc > 6) { std::wstring ws = argv[6]; settings.assign(ws.begin(), ws.end()); }

    HMODULE mod = LoadLibraryW(argv[1]);
    if (!mod) { std::puts("load dll failed"); return 1; }
    auto get = (A75GetWallpaper)GetProcAddress(mod, "Action75GetWallpaper");
    if (!get || get(0)) { std::puts("bad export"); return 1; }
    auto api = get(ACTION75_WALLPAPER_ABI);
    if (!api) { std::puts("bad abi"); return 1; }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        std::puts("d3d11 warp failed"); return 1;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rt, stage;
    dev->CreateTexture2D(&td, nullptr, &rt);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &stage);
    ComPtr<ID3D11RenderTargetView> rtv;
    dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);

    A75Create cfg{sizeof(A75Create), W, H, dev.Get(), ctx.Get(), argv[2], settings.c_str(), nullptr, nullptr};
    void *inst = api->create(&cfg);
    if (!inst) { std::puts("create failed"); return 1; }

    auto snap = [&](double t, const wchar_t *suffix) {
        A75Frame f{sizeof(A75Frame), W, H, t, rtv.Get()};
        int32_t rc = api->render(inst, &f);
        ctx->CopyResource(stage.Get(), rt.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m);
        std::wstring p = std::wstring(argv[3]) + suffix + L".png";
        save_png(p.c_str(), (const unsigned char *)m.pData, W, H, m.RowPitch);
        ctx->Unmap(stage.Get(), 0);
        return rc;
    };

    int32_t rc0 = snap(0.0, L"-0idle");
    std::printf("initial render -> %d\n", rc0);

    const char *keys[] = {"Space", "Backspace", "CapsLock", "ShiftLeft", "ShiftRight", "Backslash", "KeyE", "KeyA", "Enter", "Tab"};
    double t = 0.0;
    auto t0 = std::chrono::steady_clock::now();
    int32_t rc = 0;
    for (int i = 0; i < 60; ++i) {
        if (i % 6 == 0) {
            A75Event e{sizeof(A75Event), A75_KEY_DOWN, W, H, t, 0.f, 0.f, keys[(i / 6) % 10], nullptr};
            api->on_event(inst, &e);
        }
        A75Frame f{sizeof(A75Frame), W, H, t, rtv.Get()};
        rc = api->render(inst, &f);
        t += 1.0 / 60.0;
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / 60.0;
    std::printf("typing frames=90 last=%d  avg WARP ms/frame=%.2f\n", rc, ms);
    snap(t, L"-1typing");

    int coast = 0;
    while (rc >= 0 && coast < 600) {
        t += 1.0 / 60.0;
        A75Frame f{sizeof(A75Frame), W, H, t, rtv.Get()};
        rc = api->render(inst, &f);
        ++coast;
    }
    std::printf("frames until rest=%d (%.2fs) last=%d\n", coast, coast / 60.0, rc);
    int32_t rcRest = snap(t + 0.02, L"-2rest");
    std::printf("render at rest -> %d\n", rcRest);

    api->destroy(inst);
    return 0;
}
