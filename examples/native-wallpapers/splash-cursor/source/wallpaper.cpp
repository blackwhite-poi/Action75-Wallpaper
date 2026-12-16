// Splash Cursor - Action75 Native ABI 1 Wallpaper (D3D11)
// Faithfully ported from ReactBits SplashCursor.jsx
#include "Action75Wallpaper.h"
#include <nlohmann/json.hpp>
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <unordered_set>
#include <vector>

#include "vs_main.h"
#include "ps_clear.h"
#include "ps_splat.h"
#include "ps_burst.h"
#include "ps_crown.h"
#include "ps_advection.h"
#include "ps_divergence.h"
#include "ps_curl.h"
#include "ps_vorticity.h"
#include "ps_pressure.h"
#include "ps_gradient.h"
#include "ps_prefilter.h"
#include "ps_blur.h"
#include "ps_display.h"
#include "key_layout.hpp"

using Microsoft::WRL::ComPtr;
using json = nlohmann::json;

namespace {
constexpr float kPi = 3.14159265358979f;
constexpr int kBloomResolution = 256;
constexpr int kBloomIterations = 4;
constexpr float kBloomThreshold = 0.3f;
constexpr float kBloomKnee = 0.7f;

struct PassConstants {
    float texelSize[4];
    float pointA[4];
    float colorA[4];
    float colorB[4];
    float params0[4];
    float curve[4];
    float display[4];
    float bgColor[4];
};
static_assert(sizeof(PassConstants) % 16 == 0, "cbuffer alignment");

using RGB = std::array<float, 3>;

RGB read_color(const json &v, const char *key, RGB def) {
    auto it = v.find(key);
    if (it != v.end() && it->is_array() && it->size() == 3) {
        RGB out{};
        for (size_t i = 0; i < 3; ++i) {
            if (!(*it)[i].is_number()) return def;
            out[i] = std::clamp((*it)[i].get<float>(), 0.f, 255.f) / 255.f;
        }
        return out;
    }
    return def;
}

RGB hsv_to_rgb(float hNorm, float s, float v) {
    float h = hNorm - std::floor(hNorm);
    float i = std::floor(h * 6.f);
    float f = h * 6.f - i;
    float p = v * (1.f - s);
    float q = v * (1.f - f * s);
    float t = v * (1.f - (1.f - f) * s);
    int sector = static_cast<int>(i) % 6;
    if (sector < 0) sector += 6;
    switch (sector) {
        case 0: return {v, t, p};
        case 1: return {q, v, p};
        case 2: return {p, v, t};
        case 3: return {p, q, v};
        case 4: return {t, p, v};
        default: return {v, p, q};
    }
}

struct QualitySpec {
    int sim;
    int dye;
    int iterations;
};

QualitySpec quality_spec(int q) {
    switch (q) {
        case 0:  return {64,  360, 10}; // Low
        case 1:  return {96,  540, 16}; // Medium
        default: return {128, 720, 20}; // High (native 720p on 1920x720)
    }
}

struct Settings {
    int themeMode = 0;        // 0=Dark, 1=Light, 2=Midnight, 3=Custom
    RGB bgColor{0.02f, 0.024f, 0.04f};
    float backgroundOpacity = 1.0f;
    float backgroundBrightness = 100.f;
    int colorMode = 0;        // 0=Rainbow, 1=Preset, 2=Dual, 3=Custom4, 4=Mono, 5=Random
    int palettePreset = 0;    // 0..7
    RGB primaryColor{0.31f, 0.55f, 1.0f};
    RGB secondaryColor{0.18f, 0.83f, 0.75f};
    RGB customColors[4]{
        {0.31f, 0.55f, 1.00f},
        {0.18f, 0.83f, 0.75f},
        {1.00f, 0.82f, 0.40f},
        {0.96f, 0.36f, 0.71f}
    };
    float colorSpeed = 1.0f;
    float saturation = 1.0f;
    float intensity = 1.0f;
    float shading = 1.0f;
    float glow = 0.35f;

    int quality = 2;          // 0=Low, 1=Medium, 2=High
    float size = 1.0f;
    float force = 1.0f;
    float swirl = 3.0f;
    float trail = 1.0f;
    float momentum = 1.0f;
    bool clickSplash = true;
    bool intro = true;
    int keyInteraction = 0;   // 0=Crown Burst, 1=Sweep, 2=Pointer Only
    int fpsCap = 60;

    void read(const json &v) {
        auto num = [&](const char *n, float &t, float lo, float hi) {
            auto it = v.find(n);
            if (it != v.end() && it->is_number())
                t = std::clamp(it->get<float>(), lo, hi);
        };
        auto integer = [&](const char *n, int &t, int lo, int hi) {
            auto it = v.find(n);
            if (it != v.end() && it->is_number())
                t = std::clamp(static_cast<int>(std::lround(it->get<double>())), lo, hi);
        };
        auto toggle = [&](const char *n, bool &t) {
            auto it = v.find(n);
            if (it != v.end() && it->is_boolean()) t = it->get<bool>();
        };
        integer("themeMode", themeMode, 0, 3);
        num("backgroundOpacity", backgroundOpacity, 0.f, 1.f);
        num("backgroundBrightness", backgroundBrightness, 0.f, 200.f);
        bgColor = read_color(v, "bgColor", bgColor);
        integer("colorMode", colorMode, 0, 5);
        integer("palettePreset", palettePreset, 0, 7);
        primaryColor = read_color(v, "primaryColor", primaryColor);
        secondaryColor = read_color(v, "secondaryColor", secondaryColor);
        customColors[0] = read_color(v, "customColor1", customColors[0]);
        customColors[1] = read_color(v, "customColor2", customColors[1]);
        customColors[2] = read_color(v, "customColor3", customColors[2]);
        customColors[3] = read_color(v, "customColor4", customColors[3]);
        num("colorSpeed", colorSpeed, 0.f, 4.0f);
        num("saturation", saturation, 0.f, 1.0f);
        num("intensity", intensity, 0.1f, 3.0f);
        num("shading", shading, 0.f, 1.0f);
        num("glow", glow, 0.f, 1.0f);

        integer("quality", quality, 0, 2);
        num("size", size, 0.2f, 3.0f);
        num("force", force, 0.1f, 3.0f);
        num("swirl", swirl, 0.f, 15.0f);
        num("trail", trail, 0.2f, 3.0f);
        num("momentum", momentum, 0.2f, 3.0f);
        toggle("clickSplash", clickSplash);
        toggle("intro", intro);
        integer("keyInteraction", keyInteraction, 0, 2);
        integer("fpsCap", fpsCap, 30, 120);
    }
};

struct RenderTarget {
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;

    bool create(ID3D11Device *dev, UINT width, UINT height, DXGI_FORMAT format) {
        release();
        w = std::max(width, 1u);
        h = std::max(height, 1u);
        fmt = format;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) return false;
        if (FAILED(dev->CreateRenderTargetView(tex.Get(), nullptr, &rtv))) return false;
        if (FAILED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return false;
        return true;
    }

    void clear(ID3D11DeviceContext *ctx) {
        if (rtv) {
            const float zeros[4] = {0.f, 0.f, 0.f, 0.f};
            ctx->ClearRenderTargetView(rtv.Get(), zeros);
        }
    }

    void release() {
        srv.Reset();
        rtv.Reset();
        tex.Reset();
        w = h = 0;
    }
};

struct DoubleBuffer {
    RenderTarget a, b;
    bool flip = false;

    bool create(ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT fmt) {
        flip = false;
        return a.create(dev, w, h, fmt) && b.create(dev, w, h, fmt);
    }
    RenderTarget &read() { return flip ? b : a; }
    RenderTarget &write() { return flip ? a : b; }
    void swap() { flip = !flip; }
    void clear(ID3D11DeviceContext *ctx) {
        a.clear(ctx);
        b.clear(ctx);
    }
    void release() {
        a.release();
        b.release();
    }
};

struct SplatOp {
    float ax, ay, bx, by;
    float vx, vy;
    RGB color;
    float radius;
};

struct BurstOp {
    float x, y;
    float seed;
    RGB colorA;
    RGB colorB;
    float velRadius;
    float dyeRadius;
    float strength;
};

struct Instance {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;

    ComPtr<ID3D11VertexShader> vsMain;
    ComPtr<ID3D11PixelShader> psClear, psSplat, psBurst, psCrown;
    ComPtr<ID3D11PixelShader> psAdvection, psDivergence, psCurl, psVorticity;
    ComPtr<ID3D11PixelShader> psPressure, psGradient;
    ComPtr<ID3D11PixelShader> psPrefilter, psBlur, psDisplay;

    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> sampLinear, sampPoint;
    ComPtr<ID3D11BlendState> blendNone, blendAdditive;
    ComPtr<ID3D11RasterizerState> rast;

    DoubleBuffer dye, velocity, pressure;
    RenderTarget divergence, curl;
    RenderTarget bloomBase;
    std::vector<RenderTarget> bloomChain;

    UINT width = 1920, height = 720;
    int activeQuality = -1;
    Settings settings;

    uint32_t rngState = 0x12345678u;
    double lastRenderTime = 0.0;
    double lastActivityTime = 0.0;
    bool hasTime = false;
    bool paused = false;
    bool clearedToIdle = false;

    // Pointer tracking
    bool pointerReady = false;
    float pointerX = 0.5f, pointerY = 0.5f;
    float pointerPX = 0.5f, pointerPY = 0.5f;
    bool pointerMoved = false;
    float pointerOffset = 0.25f;

    // Intro S-curve sweep
    double introStart = -1.0;
    bool introReady = false;
    float introX = 0.2f, introY = 0.5f;
    float introPX = 0.2f, introPY = 0.5f;
    float introOffset = 0.1f;

    std::unordered_set<std::string> heldKeys;
    std::vector<SplatOp> pendingSplats;
    std::vector<BurstOp> pendingBursts;

    float rand01() {
        rngState ^= rngState << 13;
        rngState ^= rngState >> 17;
        rngState ^= rngState << 5;
        return float(rngState & 0xFFFFFFu) / float(0x1000000u);
    }

    RGB apply_saturation(RGB c, float sat) const {
        float lum = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
        return {
            std::clamp(lum + (c[0] - lum) * sat, 0.f, 1.f),
            std::clamp(lum + (c[1] - lum) * sat, 0.f, 1.f),
            std::clamp(lum + (c[2] - lum) * sat, 0.f, 1.f)
        };
    }

    RGB color_at(float offset, double nowSec) {
        const auto &s = settings;
        float phase = std::fmod(offset + float(nowSec) * s.colorSpeed * 0.6f, 1.f);
        if (phase < 0.f) phase += 1.f;

        RGB base{1.f, 1.f, 1.f};
        if (s.colorMode == 0) {
            base = hsv_to_rgb(phase, s.saturation, 1.0f);
            return base;
        }
        if (s.colorMode == 4) {
            base = s.primaryColor;
            return apply_saturation(base, s.saturation);
        }
        if (s.colorMode == 5) {
            base = hsv_to_rgb(rand01(), std::max(0.75f, s.saturation), 1.0f);
            return base;
        }

        // Palette interpolation
        static const RGB kPresets[8][4] = {
            // 0: ReactBits Default
            {{0.310f, 0.549f, 1.000f}, {0.176f, 0.831f, 0.749f}, {1.000f, 0.820f, 0.400f}, {0.310f, 0.549f, 1.000f}},
            // 1: Cyberpunk
            {{0.000f, 0.961f, 0.831f}, {0.945f, 0.357f, 0.710f}, {0.608f, 0.365f, 0.898f}, {0.996f, 0.894f, 0.251f}},
            // 2: Sunset Magma
            {{1.000f, 0.302f, 0.427f}, {1.000f, 0.459f, 0.561f}, {1.000f, 0.718f, 0.012f}, {0.984f, 0.337f, 0.027f}},
            // 3: Aurora
            {{0.220f, 0.741f, 0.973f}, {0.204f, 0.827f, 0.600f}, {0.655f, 0.545f, 0.980f}, {0.176f, 0.831f, 0.749f}},
            // 4: Sakura Pop
            {{1.000f, 0.439f, 0.651f}, {1.000f, 0.592f, 0.439f}, {1.000f, 0.839f, 0.439f}, {0.914f, 1.000f, 0.439f}},
            // 5: Abyssal Blue
            {{0.000f, 0.467f, 0.714f}, {0.000f, 0.706f, 0.847f}, {0.565f, 0.878f, 0.937f}, {0.282f, 0.792f, 0.894f}},
            // 6: Amethyst
            {{0.447f, 0.035f, 0.718f}, {0.710f, 0.090f, 0.620f}, {0.969f, 0.145f, 0.522f}, {0.298f, 0.788f, 0.941f}},
            // 7: Emerald
            {{0.063f, 0.725f, 0.506f}, {0.024f, 0.714f, 0.831f}, {0.518f, 0.800f, 0.086f}, {0.133f, 0.827f, 0.933f}},
        };

        const RGB *pal = nullptr;
        int len = 4;
        RGB dual[2];
        if (s.colorMode == 2) {
            dual[0] = s.primaryColor;
            dual[1] = s.secondaryColor;
            pal = dual;
            len = 2;
        } else if (s.colorMode == 3) {
            pal = s.customColors;
            len = 4;
        } else {
            pal = kPresets[std::clamp(s.palettePreset, 0, 7)];
            len = 4;
        }

        float pos = phase * float(len);
        int idx0 = int(std::floor(pos)) % len;
        int idx1 = (idx0 + 1) % len;
        float t = pos - std::floor(pos);
        float blend = t * t * (3.f - 2.f * t);
        base = {
            pal[idx0][0] + (pal[idx1][0] - pal[idx0][0]) * blend,
            pal[idx0][1] + (pal[idx1][1] - pal[idx0][1]) * blend,
            pal[idx0][2] + (pal[idx1][2] - pal[idx0][2]) * blend
        };
        return apply_saturation(base, s.saturation);
    }

    bool is_light_theme() const {
        return settings.themeMode == 1;
    }

    RGB ink_for(RGB c, float amount) const {
        bool light = is_light_theme();
        return {
            (light ? (1.f - c[0]) : c[0]) * amount,
            (light ? (1.f - c[1]) : c[1]) * amount,
            (light ? (1.f - c[2]) : c[2]) * amount
        };
    }

    RGB effective_bg_color() const {
        switch (settings.themeMode) {
            case 1: return {0.961f, 0.969f, 0.980f}; // Light paper
            case 2: return {0.039f, 0.055f, 0.090f}; // Midnight
            case 3: return settings.bgColor;          // Custom
            default: return {0.020f, 0.024f, 0.039f}; // Dark OLED
        }
    }

    float radius_for(float scale) const {
        float aspect = float(width) / std::max(1.f, float(height));
        return ((0.2f * settings.size * scale) / 100.f) * (aspect > 1.f ? aspect : 1.f);
    }

    void size_for_res(int res, UINT &outW, UINT &outH) const {
        float aspect = float(width) / std::max(1.f, float(height));
        if (width >= height) {
            outH = UINT(res);
            outW = UINT(std::lround(float(res) * aspect));
        } else {
            outW = UINT(res);
            outH = UINT(std::lround(float(res) / std::max(0.1f, aspect)));
        }
        outW = std::max(outW, 2u);
        outH = std::max(outH, 2u);
    }

    bool ensure_targets() {
        if (activeQuality == settings.quality && dye.a.tex) return true;
        activeQuality = settings.quality;
        QualitySpec q = quality_spec(settings.quality);

        UINT simW = 0, simH = 0, dyeW = 0, dyeH = 0;
        size_for_res(q.sim, simW, simH);
        size_for_res(q.dye, dyeW, dyeH);

        if (!dye.create(dev.Get(), dyeW, dyeH, DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
        if (!velocity.create(dev.Get(), simW, simH, DXGI_FORMAT_R16G16_FLOAT)) return false;
        if (!pressure.create(dev.Get(), simW, simH, DXGI_FORMAT_R16_FLOAT)) return false;
        if (!divergence.create(dev.Get(), simW, simH, DXGI_FORMAT_R16_FLOAT)) return false;
        if (!curl.create(dev.Get(), simW, simH, DXGI_FORMAT_R16_FLOAT)) return false;

        UINT bw = 0, bh = 0;
        size_for_res(kBloomResolution, bw, bh);
        if (!bloomBase.create(dev.Get(), bw, bh, DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
        bloomChain.clear();
        for (int i = 0; i < kBloomIterations; ++i) {
            UINT mw = bw >> (i + 1);
            UINT mh = bh >> (i + 1);
            if (mw < 2 || mh < 2) break;
            RenderTarget rt;
            if (!rt.create(dev.Get(), mw, mh, DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
            bloomChain.push_back(std::move(rt));
        }

        dye.clear(ctx.Get());
        velocity.clear(ctx.Get());
        pressure.clear(ctx.Get());
        divergence.clear(ctx.Get());
        curl.clear(ctx.Get());
        return true;
    }

    bool init_d3d() {
        auto make_ps = [&](const void *bytes, SIZE_T sz, ComPtr<ID3D11PixelShader> &out) {
            return SUCCEEDED(dev->CreatePixelShader(bytes, sz, nullptr, &out));
        };
        if (FAILED(dev->CreateVertexShader(g_vs_main, sizeof(g_vs_main), nullptr, &vsMain))) return false;
        if (!make_ps(g_ps_clear, sizeof(g_ps_clear), psClear)) return false;
        if (!make_ps(g_ps_splat, sizeof(g_ps_splat), psSplat)) return false;
        if (!make_ps(g_ps_burst, sizeof(g_ps_burst), psBurst)) return false;
        if (!make_ps(g_ps_crown, sizeof(g_ps_crown), psCrown)) return false;
        if (!make_ps(g_ps_advection, sizeof(g_ps_advection), psAdvection)) return false;
        if (!make_ps(g_ps_divergence, sizeof(g_ps_divergence), psDivergence)) return false;
        if (!make_ps(g_ps_curl, sizeof(g_ps_curl), psCurl)) return false;
        if (!make_ps(g_ps_vorticity, sizeof(g_ps_vorticity), psVorticity)) return false;
        if (!make_ps(g_ps_pressure, sizeof(g_ps_pressure), psPressure)) return false;
        if (!make_ps(g_ps_gradient, sizeof(g_ps_gradient), psGradient)) return false;
        if (!make_ps(g_ps_prefilter, sizeof(g_ps_prefilter), psPrefilter)) return false;
        if (!make_ps(g_ps_blur, sizeof(g_ps_blur), psBlur)) return false;
        if (!make_ps(g_ps_display, sizeof(g_ps_display), psDisplay)) return false;

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(PassConstants);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb))) return false;

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        if (FAILED(dev->CreateSamplerState(&sd, &sampLinear))) return false;
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (FAILED(dev->CreateSamplerState(&sd, &sampPoint))) return false;

        D3D11_BLEND_DESC bld{};
        bld.RenderTarget[0].BlendEnable = FALSE;
        bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(dev->CreateBlendState(&bld, &blendNone))) return false;

        bld.RenderTarget[0].BlendEnable = TRUE;
        bld.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bld.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        if (FAILED(dev->CreateBlendState(&bld, &blendAdditive))) return false;

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        if (FAILED(dev->CreateRasterizerState(&rd, &rast))) return false;

        return ensure_targets();
    }

    void draw_pass(
        ID3D11PixelShader *ps,
        ID3D11RenderTargetView *rtv,
        UINT w, UINT h,
        const PassConstants &pc,
        ID3D11ShaderResourceView *srv0 = nullptr,
        ID3D11ShaderResourceView *srv1 = nullptr,
        bool additive = false
    ) {
        D3D11_MAPPED_SUBRESOURCE ms{};
        if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            std::memcpy(ms.pData, &pc, sizeof(pc));
            ctx->Unmap(cb.Get(), 0);
        }

        ID3D11ShaderResourceView *nullSrvs[2] = {nullptr, nullptr};
        ctx->PSSetShaderResources(0, 2, nullSrvs);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp{0.f, 0.f, float(w), float(h), 0.f, 1.f};
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(rast.Get());
        ctx->OMSetBlendState(additive ? blendAdditive.Get() : blendNone.Get(), nullptr, 0xFFFFFFFFu);

        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vsMain.Get(), nullptr, 0);
        ID3D11Buffer *cbs[1] = {cb.Get()};
        ctx->VSSetConstantBuffers(0, 1, cbs);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ID3D11SamplerState *samps[2] = {sampLinear.Get(), sampPoint.Get()};
        ctx->PSSetSamplers(0, 2, samps);
        ID3D11ShaderResourceView *srvs[2] = {srv0, srv1};
        ctx->PSSetShaderResources(0, 2, srvs);

        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 2, nullSrvs);
    }

    void queue_pointer_splat(float ax, float ay, float bx, float by, float offset, double nowSec, float dt) {
        float aspect = float(width) / std::max(1.f, float(height));
        float len = std::hypot((bx - ax) * aspect, by - ay);
        if (len > 0.35f) return;

        float dx = bx - ax;
        float dy = by - ay;
        if (aspect < 1.f) dx *= aspect;
        else dy /= aspect;

        float radius = radius_for(1.0f);
        float spread = 1.f + len / (1.77f * std::sqrt(std::max(radius, 1e-6f)));
        float push = (6000.f * settings.force) / std::sqrt(spread);
        float amount = (0.15f * settings.intensity * std::min(dt * 60.f, 1.f)) / std::sqrt(spread);
        RGB col = ink_for(color_at(offset, nowSec), amount);

        pendingSplats.push_back({ax, ay, bx, by, dx * push, dy * push, col, radius});
    }

    void queue_burst(float x, float y, double nowSec, float scaleMult = 1.0f) {
        float seed = rand01() * 2.f * kPi;
        float offset = rand01();
        float amount = 1.6f * settings.intensity * scaleMult;
        RGB cA = ink_for(color_at(offset, nowSec), amount);
        RGB cB = ink_for(color_at(offset + 0.3f, nowSec), amount);
        pendingBursts.push_back({
            x, y, seed, cA, cB,
            radius_for(3.0f * scaleMult),
            radius_for(1.6f * scaleMult),
            1100.f * settings.force * scaleMult
        });
    }

    void execute_splat(const SplatOp &op) {
        float aspect = float(width) / std::max(1.f, float(height));
        PassConstants pc{};
        pc.pointA[0] = op.ax; pc.pointA[1] = op.ay;
        pc.pointA[2] = op.bx; pc.pointA[3] = op.by;
        pc.colorA[0] = op.vx; pc.colorA[1] = op.vy; pc.colorA[2] = 0.f;
        pc.colorA[3] = op.radius;
        pc.colorB[3] = aspect;

        draw_pass(psSplat.Get(), velocity.write().rtv.Get(), velocity.write().w, velocity.write().h,
                  pc, velocity.read().srv.Get());
        velocity.swap();

        pc.colorA[0] = op.color[0]; pc.colorA[1] = op.color[1]; pc.colorA[2] = op.color[2];
        draw_pass(psSplat.Get(), dye.write().rtv.Get(), dye.write().w, dye.write().h,
                  pc, dye.read().srv.Get());
        dye.swap();
    }

    void execute_burst(const BurstOp &op) {
        float aspect = float(width) / std::max(1.f, float(height));
        PassConstants pc{};
        pc.pointA[0] = op.x; pc.pointA[1] = op.y;
        pc.colorA[3] = op.velRadius;
        pc.colorB[3] = aspect;
        pc.params0[1] = op.strength;
        pc.params0[2] = op.seed;

        draw_pass(psBurst.Get(), velocity.write().rtv.Get(), velocity.write().w, velocity.write().h,
                  pc, velocity.read().srv.Get());
        velocity.swap();

        pc.colorA[0] = op.colorA[0]; pc.colorA[1] = op.colorA[1]; pc.colorA[2] = op.colorA[2];
        pc.colorA[3] = op.dyeRadius;
        pc.colorB[0] = op.colorB[0]; pc.colorB[1] = op.colorB[1]; pc.colorB[2] = op.colorB[2];
        draw_pass(psCrown.Get(), dye.write().rtv.Get(), dye.write().w, dye.write().h,
                  pc, dye.read().srv.Get());
        dye.swap();
    }

    void step_fluid(float dt) {
        QualitySpec q = quality_spec(settings.quality);
        float simTx = 1.f / float(velocity.read().w);
        float simTy = 1.f / float(velocity.read().h);
        PassConstants pc{};
        pc.texelSize[0] = simTx;
        pc.texelSize[1] = simTy;

        // 1. Curl
        draw_pass(psCurl.Get(), curl.rtv.Get(), curl.w, curl.h, pc, velocity.read().srv.Get());

        // 2. Vorticity confinement
        pc.params0[0] = dt;
        pc.params0[1] = settings.swirl;
        draw_pass(psVorticity.Get(), velocity.write().rtv.Get(), velocity.write().w, velocity.write().h,
                  pc, velocity.read().srv.Get(), curl.srv.Get());
        velocity.swap();

        // 3. Divergence
        draw_pass(psDivergence.Get(), divergence.rtv.Get(), divergence.w, divergence.h,
                  pc, velocity.read().srv.Get());

        // 4. Clear pressure
        pc.params0[1] = 0.1f;
        draw_pass(psClear.Get(), pressure.write().rtv.Get(), pressure.write().w, pressure.write().h,
                  pc, pressure.read().srv.Get());
        pressure.swap();

        // 5. Pressure Jacobi iterations
        for (int i = 0; i < q.iterations; ++i) {
            draw_pass(psPressure.Get(), pressure.write().rtv.Get(), pressure.write().w, pressure.write().h,
                      pc, divergence.srv.Get(), pressure.read().srv.Get());
            pressure.swap();
        }

        // 6. Gradient subtraction
        draw_pass(psGradient.Get(), velocity.write().rtv.Get(), velocity.write().w, velocity.write().h,
                  pc, pressure.read().srv.Get(), velocity.read().srv.Get());
        velocity.swap();

        // 7. Advect velocity
        pc.params0[0] = dt;
        pc.params0[1] = 2.0f / std::max(0.05f, settings.momentum);
        draw_pass(psAdvection.Get(), velocity.write().rtv.Get(), velocity.write().w, velocity.write().h,
                  pc, velocity.read().srv.Get(), velocity.read().srv.Get());
        velocity.swap();

        // 8. Advect dye
        pc.params0[1] = 3.5f / std::max(0.05f, settings.trail);
        draw_pass(psAdvection.Get(), dye.write().rtv.Get(), dye.write().w, dye.write().h,
                  pc, velocity.read().srv.Get(), dye.read().srv.Get());
        dye.swap();
    }

    void apply_bloom(float amount) {
        if (bloomChain.empty()) return;
        PassConstants pc{};
        float knee = kBloomThreshold * kBloomKnee + 0.0001f;
        pc.curve[0] = kBloomThreshold - knee;
        pc.curve[1] = knee * 2.f;
        pc.curve[2] = 0.25f / knee;
        pc.curve[3] = kBloomThreshold;

        draw_pass(psPrefilter.Get(), bloomBase.rtv.Get(), bloomBase.w, bloomBase.h,
                  pc, dye.read().srv.Get());

        pc.params0[3] = 1.0f;
        RenderTarget *last = &bloomBase;
        for (auto &t : bloomChain) {
            pc.texelSize[0] = 1.f / float(last->w);
            pc.texelSize[1] = 1.f / float(last->h);
            draw_pass(psBlur.Get(), t.rtv.Get(), t.w, t.h, pc, last->srv.Get());
            last = &t;
        }
        for (int i = int(bloomChain.size()) - 2; i >= 0; --i) {
            RenderTarget &t = bloomChain[i];
            pc.texelSize[0] = 1.f / float(last->w);
            pc.texelSize[1] = 1.f / float(last->h);
            draw_pass(psBlur.Get(), t.rtv.Get(), t.w, t.h, pc, last->srv.Get(), nullptr, true);
            last = &t;
        }
        pc.params0[3] = amount;
        pc.texelSize[0] = 1.f / float(last->w);
        pc.texelSize[1] = 1.f / float(last->h);
        draw_pass(psBlur.Get(), bloomBase.rtv.Get(), bloomBase.w, bloomBase.h, pc, last->srv.Get());
    }

    void advance_intro(double nowSec, float dt) {
        if (introStart < 0.0) return;
        double progress = (nowSec - introStart) / 1.1;
        if (progress < 0.0) return;
        float t = float(std::min(progress, 1.0));
        float eased = t * t * (3.f - 2.f * t);
        float x = 0.2f + 0.6f * eased;
        float y = 0.5f + 0.12f * std::sin(eased * kPi * 2.f);
        if (!introReady) {
            introX = introPX = x;
            introY = introPY = y;
            introReady = true;
        } else {
            introX = x;
            introY = y;
            queue_pointer_splat(introPX, introPY, introX, introY, introOffset, nowSec, dt);
            introPX = introX;
            introPY = introY;
        }
        if (t >= 1.f) introStart = -1.0;
        lastActivityTime = nowSec;
    }

    void render_display(ID3D11RenderTargetView *target, UINT w, UINT h) {
        PassConstants pc{};
        pc.texelSize[0] = 1.f / float(std::max(1u, w));
        pc.texelSize[1] = 1.f / float(std::max(1u, h));
        pc.display[0] = settings.shading;
        pc.display[1] = settings.glow > 0.001f ? 1.0f : 0.0f;
        pc.display[2] = is_light_theme() ? 1.0f : 0.0f;
        const RGB bg = effective_bg_color();
        const float gain = settings.backgroundBrightness / 100.f;
        // A custom black base has no RGB to multiply. Above 100%, lift it
        // gradually towards the dark theme's luminance instead of clipping.
        const float lift = std::max(0.f, 0.039f - std::max({bg[0], bg[1], bg[2]}));
        for (int i = 0; i < 3; ++i) {
            pc.bgColor[i] = bg[i];
            pc.colorA[i] = gain <= 1.f ? bg[i] * gain
                : bg[i] + std::min(bg[i] + lift, 1.f - bg[i]) * (gain - 1.f);
        }
        pc.bgColor[3] = settings.backgroundOpacity;

        ID3D11ShaderResourceView *bloomSrv = (settings.glow > 0.001f && bloomBase.srv) ? bloomBase.srv.Get() : dye.read().srv.Get();
        draw_pass(psDisplay.Get(), target, w, h, pc, dye.read().srv.Get(), bloomSrv);
    }
};

void *__cdecl wp_create(const A75Create *c) {
    if (!c || !c->device || !c->context) return nullptr;
    auto *inst = new (std::nothrow) Instance();
    if (!inst) return nullptr;
    inst->dev = c->device;
    inst->ctx = c->context;
    inst->width = std::max(1u, c->width);
    inst->height = std::max(1u, c->height);
    if (c->settings_json && c->settings_json[0]) {
        auto parsed = json::parse(c->settings_json, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) inst->settings.read(parsed);
    }
    if (!inst->init_d3d()) {
        delete inst;
        return nullptr;
    }
    inst->pointerOffset = inst->rand01();
    inst->introOffset = inst->rand01();
    if (inst->settings.intro) {
        inst->introStart = 0.05;
        inst->introReady = false;
    }
    return inst;
}

void __cdecl wp_on_event(void *p, const A75Event *e) {
    if (!p || !e) return;
    auto *inst = static_cast<Instance *>(p);

    if (e->type == A75_RESIZE) {
        inst->width = std::max(1u, e->width);
        inst->height = std::max(1u, e->height);
        inst->activeQuality = -1;
        inst->ensure_targets();
        inst->lastActivityTime = e->seconds;
        inst->clearedToIdle = false;
        return;
    }
    if (e->type == A75_SETTINGS) {
        if (e->settings_json && e->settings_json[0]) {
            auto parsed = json::parse(e->settings_json, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_object()) {
                int oldQ = inst->settings.quality;
                inst->settings.read(parsed);
                if (oldQ != inst->settings.quality) inst->ensure_targets();
            }
        }
        inst->lastActivityTime = e->seconds;
        inst->clearedToIdle = false;
        return;
    }
    if (e->type == A75_PAUSE) {
        inst->paused = true;
        return;
    }
    if (e->type == A75_RESUME) {
        inst->paused = false;
        inst->hasTime = false;
        inst->lastActivityTime = e->seconds;
        inst->clearedToIdle = false;
        return;
    }
    if (e->type == A75_INPUT_RESET) {
        inst->heldKeys.clear();
        inst->pointerReady = false;
        return;
    }

    if (e->type == A75_POINTER_MOVE) {
        float x = std::clamp(e->x, 0.f, 1.f);
        float y = std::clamp(e->y, 0.f, 1.f);
        if (!inst->pointerReady) {
            inst->pointerX = inst->pointerPX = x;
            inst->pointerY = inst->pointerPY = y;
            inst->pointerReady = true;
        } else {
            inst->pointerX = x;
            inst->pointerY = y;
            inst->pointerMoved = true;
        }
        inst->lastActivityTime = e->seconds;
        inst->clearedToIdle = false;
        return;
    }

    if (e->type == A75_POINTER_DOWN) {
        if (inst->settings.clickSplash) {
            float x = std::clamp(e->x, 0.f, 1.f);
            float y = std::clamp(e->y, 0.f, 1.f);
            inst->queue_burst(x, y, e->seconds);
            inst->lastActivityTime = e->seconds;
            inst->clearedToIdle = false;
        }
        return;
    }

    if (e->type == A75_KEY_DOWN && e->code) {
        if (inst->settings.keyInteraction == 2) return;
        std::string code(e->code);
        if (!inst->heldKeys.insert(code).second) return;

        const auto &rects = action75_key_rects();
        auto it = rects.find(code);
        float kx = 0.5f, ky = 0.5f;
        if (it != rects.end()) {
            kx = it->second.x;
            ky = it->second.y;
        } else {
            // Deterministic fallback hash
            uint32_t h = 2166136261u;
            for (char ch : code) { h ^= uint8_t(ch); h *= 16777619u; }
            kx = 0.1f + 0.8f * float(h & 0xFFu) / 255.f;
            ky = 0.15f + 0.7f * float((h >> 8) & 0xFFu) / 255.f;
        }

        if (inst->settings.keyInteraction == 0) {
            inst->queue_burst(kx, ky, e->seconds, 0.85f);
        } else {
            float ang = (inst->rand01() - 0.5f) * 1.4f - kPi * 0.5f;
            float dx = std::cos(ang) * 0.04f;
            float dy = std::sin(ang) * 0.04f;
            float offset = inst->rand01();
            RGB col = inst->ink_for(inst->color_at(offset, e->seconds), 0.7f * inst->settings.intensity);
            inst->pendingSplats.push_back({
                kx, ky, std::clamp(kx + dx, 0.f, 1.f), std::clamp(ky + dy, 0.f, 1.f),
                dx * 6500.f * inst->settings.force, dy * 6500.f * inst->settings.force,
                col, inst->radius_for(1.3f)
            });
        }
        inst->lastActivityTime = e->seconds;
        inst->clearedToIdle = false;
        return;
    }

    if (e->type == A75_KEY_UP && e->code) {
        inst->heldKeys.erase(std::string(e->code));
    }
}

int32_t __cdecl wp_render(void *p, const A75Frame *f) {
    if (!p || !f || !f->target) return -2;
    auto *inst = static_cast<Instance *>(p);
    if (f->width != inst->width || f->height != inst->height) {
        inst->width = std::max(1u, f->width);
        inst->height = std::max(1u, f->height);
        inst->activeQuality = -1;
        inst->ensure_targets();
    }

    double now = f->seconds;
    float dt = 1.f / 60.f;
    if (!inst->hasTime) {
        inst->hasTime = true;
        inst->lastRenderTime = now;
        if (inst->introStart >= 0.0) {
            inst->introStart = now + 0.05;
            inst->lastActivityTime = now;
        }
    } else {
        dt = std::clamp(float(now - inst->lastRenderTime), 0.f, 1.f / 60.f);
        inst->lastRenderTime = now;
    }

    if (!inst->paused) {
        inst->advance_intro(now, dt);
        if (inst->pointerMoved) {
            inst->pointerMoved = false;
            inst->queue_pointer_splat(inst->pointerPX, inst->pointerPY, inst->pointerX, inst->pointerY,
                                      inst->pointerOffset, now, dt);
            inst->pointerPX = inst->pointerX;
            inst->pointerPY = inst->pointerY;
        }
        for (const auto &s : inst->pendingSplats) inst->execute_splat(s);
        inst->pendingSplats.clear();
        for (const auto &b : inst->pendingBursts) inst->execute_burst(b);
        inst->pendingBursts.clear();

        inst->step_fluid(dt);
        if (inst->settings.glow > 0.001f) inst->apply_bloom(2.0f * inst->settings.glow);
    }

    double quiet = 2.2 * double(inst->settings.trail) + 0.4;
    bool active = (inst->introStart >= 0.0) || ((now - inst->lastActivityTime) < quiet);
    if (!active) {
        if (!inst->clearedToIdle) {
            inst->dye.clear(inst->ctx.Get());
            inst->velocity.clear(inst->ctx.Get());
            inst->clearedToIdle = true;
        }
        inst->render_display(f->target, f->width, f->height);
        return -1; // Zero idle cost!
    }

    inst->render_display(f->target, f->width, f->height);
    if (inst->paused) return -1;
    return inst->settings.fpsCap >= 60 ? 0 : int32_t(1000 / std::max(30, inst->settings.fpsCap));
}

void __cdecl wp_destroy(void *p) {
    delete static_cast<Instance *>(p);
}

int32_t __cdecl wp_hit_test(void *, float, float, uint32_t, uint32_t) {
    return 1;
}

const A75Wallpaper kTable = {
    sizeof(A75Wallpaper), ACTION75_WALLPAPER_ABI,
    wp_create, wp_on_event, wp_render, wp_destroy, wp_hit_test
};
} // namespace

extern "C" const A75Wallpaper *__cdecl Action75GetWallpaper(uint32_t abi) {
    return abi == ACTION75_WALLPAPER_ABI ? &kTable : nullptr;
}
