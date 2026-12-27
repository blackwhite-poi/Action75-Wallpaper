// Fluid Pixel Cursor - Action75 Native ABI 1 Wallpaper (D3D11)
#include "Action75Wallpaper.h"
#include <nlohmann/json.hpp>
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>
#include "vs_main.h"
#include "ps_sim.h"
#include "ps_display.h"
#include "key_layout.hpp"

using Microsoft::WRL::ComPtr;
using json = nlohmann::json;

namespace {
constexpr int kMaxImpulses = 16;
constexpr int kMaxWaves = 12;
constexpr UINT kSimW = 192;
constexpr UINT kSimH = 72;
constexpr float kPi = 3.14159265358979f;

struct ImpulseGPU {
    float posVel[4];
    float colorRad[4];
    float halfBox[4];
};

struct WaveRingGPU {
    float posAge[4];
    float colStr[4];
};

struct WaveRingCPU {
    float x, y, age, halfW;
    float r, g, b, strength;
};

struct Globals {
    float screen[4];
    float sim[4];
    float grid[4];
    float phys[4];
    float look[4];
    float bgColor[4];
    float gridColor[4];
    float primColor[4];
    float secColor[4];
    float fx[4];
    float fxParam[4];
    ImpulseGPU imp[kMaxImpulses];
    WaveRingGPU waves[kMaxWaves];
};
static_assert(sizeof(Globals) % 16 == 0, "cbuffer alignment");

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

RGB hsv_to_rgb(float hDeg, float s, float v) {
    float h = std::fmod(hDeg, 360.f);
    if (h < 0) h += 360.f;
    float c = v * s;
    float x = c * (1.f - std::fabs(std::fmod(h / 60.f, 2.f) - 1.f));
    float m = v - c;
    float r = 0, g = 0, b = 0;
    if (h < 60) { r = c; g = x; }
    else if (h < 120) { r = x; g = c; }
    else if (h < 180) { g = c; b = x; }
    else if (h < 240) { g = x; b = c; }
    else if (h < 300) { r = x; b = c; }
    else { r = c; b = x; }
    return {r + m, g + m, b + m};
}

struct Settings {
    int themeMode = 0;        // 0=Dark, 1=Light, 2=Slate
    int colorMode = 2;        // 0=Mono, 1=Dual, 2=PresetPalette, 3=Custom4, 4=Random
    int palettePreset = 0;    // 0..4
    RGB primaryColor{0.22f, 0.78f, 1.0f};
    RGB secondaryColor{0.85f, 0.25f, 1.0f};
    RGB customColors[4]{
        {0.18f, 0.85f, 1.00f},
        {1.00f, 0.42f, 0.18f},
        {0.62f, 0.30f, 1.00f},
        {0.20f, 0.96f, 0.65f},
    };
    float gridDensity = 80.f; // columns across width (20..160)
    int pixelShape = 0;       // 0=Square, 1=Rounded, 2=Dot, 3=Crosshair
    float cellGap = 0.16f;
    float fluidViscosity = 1.55f;
    float turbulence = 1.15f;
    float keyScale = 1.00f;
    float edgeFeather = 1.00f;
    float burstStrength = 1.20f;
    float glowIntensity = 1.05f;
    float gridLineOpacity = 0.08f;
    float backgroundOpacity = 1.0f;
    float backgroundBrightness = 100.f;
    int motionStyle = 0;      // 0..10
    float sizePulse = 0.35f;
    // Per-mode dedicated parameters
    float shockFreq = 14.0f, shockSpeed = 14.0f;
    float glitchStrength = 1.0f, glitchRate = 18.0f, glitchRgb = 0.45f;
    float sparkleRate = 20.0f, sparkleDensity = 0.5f;
    float rainGravity = 1.65f;
    float reactorSpacing = 2.0f, reactorSpeed = 4.5f, reactorMinGlow = 0.32f;
    float dotPush = 0.32f;
    float patternFreq = 0.35f, patternSpeed = 5.0f;
    float rippleWarp = 0.18f, rippleLineWidth = 1.4f;
    float lensPower = 0.55f;
    float waterSpeed = 0.85f, waterFreq = 48.0f, waterBand = 0.065f;
    bool pointerInteract = true;
    int fpsCap = 60;

    void read(const json &v) {
        auto num = [&](const char *n, float &t, float lo, float hi) {
            auto i = v.find(n);
            if (i != v.end() && i->is_number()) t = std::clamp(i->get<float>(), lo, hi);
        };
        auto flag = [&](const char *n, bool &t) {
            auto i = v.find(n);
            if (i != v.end() && i->is_boolean()) t = i->get<bool>();
        };
        auto sel = [&](const char *n, int &t, int lo, int hi) {
            float f = float(t);
            num(n, f, float(lo), float(hi));
            t = int(std::round(f));
        };
        sel("themeMode", themeMode, 0, 2);
        num("backgroundOpacity", backgroundOpacity, 0.f, 1.f);
        num("backgroundBrightness", backgroundBrightness, 0.f, 200.f);
        sel("colorMode", colorMode, 0, 4);
        sel("palettePreset", palettePreset, 0, 4);
        primaryColor = read_color(v, "primaryColor", primaryColor);
        secondaryColor = read_color(v, "secondaryColor", secondaryColor);
        customColors[0] = read_color(v, "customColor1", customColors[0]);
        customColors[1] = read_color(v, "customColor2", customColors[1]);
        customColors[2] = read_color(v, "customColor3", customColors[2]);
        customColors[3] = read_color(v, "customColor4", customColors[3]);
        num("gridDensity", gridDensity, 20.f, 160.f);
        sel("pixelShape", pixelShape, 0, 7);
        num("cellGap", cellGap, 0.0f, 0.45f);
        num("fluidViscosity", fluidViscosity, 0.5f, 5.0f);
        num("turbulence", turbulence, 0.0f, 2.5f);
        num("keyScale", keyScale, 0.3f, 2.0f);
        num("edgeFeather", edgeFeather, 0.05f, 2.5f);
        num("burstStrength", burstStrength, 0.3f, 2.5f);
        num("glowIntensity", glowIntensity, 0.2f, 2.0f);
        num("gridLineOpacity", gridLineOpacity, 0.0f, 0.4f);
        sel("motionStyle", motionStyle, 0, 10);
        num("sizePulse", sizePulse, 0.0f, 1.0f);
        num("shockFreq", shockFreq, 6.0f, 24.0f);
        num("shockSpeed", shockSpeed, 4.0f, 24.0f);
        num("glitchStrength", glitchStrength, 0.0f, 3.0f);
        num("glitchRate", glitchRate, 4.0f, 36.0f);
        num("glitchRgb", glitchRgb, 0.0f, 1.0f);
        num("sparkleRate", sparkleRate, 4.0f, 36.0f);
        num("sparkleDensity", sparkleDensity, 0.1f, 1.0f);
        num("rainGravity", rainGravity, 0.3f, 4.0f);
        num("reactorSpacing", reactorSpacing, 1.0f, 6.0f);
        num("reactorSpeed", reactorSpeed, 1.0f, 10.0f);
        num("reactorMinGlow", reactorMinGlow, 0.0f, 0.8f);
        num("dotPush", dotPush, 0.05f, 1.0f);
        num("patternFreq", patternFreq, 0.1f, 1.0f);
        num("patternSpeed", patternSpeed, 1.0f, 12.0f);
        num("rippleWarp", rippleWarp, 0.0f, 0.6f);
        num("rippleLineWidth", rippleLineWidth, 0.4f, 3.0f);
        num("lensPower", lensPower, 0.1f, 1.5f);
        num("waterSpeed", waterSpeed, 0.2f, 2.0f);
        num("waterFreq", waterFreq, 16.0f, 96.0f);
        num("waterBand", waterBand, 0.02f, 0.18f);
        flag("pointerInteract", pointerInteract);
        sel("fpsCap", fpsCap, 0, 240);
    }
};

std::pair<float, float> fallback_key_pos(const char *code, uint32_t seq) {
    static const std::unordered_map<std::string, std::pair<float, float>> map = {
        {"Escape", {0.04f, 0.14f}}, {"F1", {0.11f, 0.14f}}, {"F2", {0.17f, 0.14f}}, {"F3", {0.23f, 0.14f}},
        {"F4", {0.29f, 0.14f}}, {"F5", {0.36f, 0.14f}}, {"F6", {0.42f, 0.14f}}, {"F7", {0.48f, 0.14f}},
        {"F8", {0.54f, 0.14f}}, {"F9", {0.61f, 0.14f}}, {"F10", {0.67f, 0.14f}}, {"F11", {0.73f, 0.14f}},
        {"F12", {0.79f, 0.14f}}, {"Delete", {0.93f, 0.14f}},
        {"Backquote", {0.04f, 0.30f}}, {"Digit1", {0.10f, 0.30f}}, {"Digit2", {0.16f, 0.30f}},
        {"Digit3", {0.22f, 0.30f}}, {"Digit4", {0.28f, 0.30f}}, {"Digit5", {0.34f, 0.30f}},
        {"Digit6", {0.40f, 0.30f}}, {"Digit7", {0.46f, 0.30f}}, {"Digit8", {0.52f, 0.30f}},
        {"Digit9", {0.58f, 0.30f}}, {"Digit0", {0.64f, 0.30f}}, {"Minus", {0.70f, 0.30f}},
        {"Equal", {0.76f, 0.30f}}, {"Backspace", {0.85f, 0.30f}}, {"Home", {0.95f, 0.30f}},
        {"Tab", {0.06f, 0.46f}}, {"KeyQ", {0.13f, 0.46f}}, {"KeyW", {0.19f, 0.46f}},
        {"KeyE", {0.25f, 0.46f}}, {"KeyR", {0.31f, 0.46f}}, {"KeyT", {0.37f, 0.46f}},
        {"KeyY", {0.43f, 0.46f}}, {"KeyU", {0.49f, 0.46f}}, {"KeyI", {0.55f, 0.46f}},
        {"KeyO", {0.61f, 0.46f}}, {"KeyP", {0.67f, 0.46f}}, {"BracketLeft", {0.73f, 0.46f}},
        {"BracketRight", {0.79f, 0.46f}}, {"Backslash", {0.86f, 0.46f}}, {"PageUp", {0.95f, 0.46f}},
        {"CapsLock", {0.07f, 0.62f}}, {"KeyA", {0.15f, 0.62f}}, {"KeyS", {0.21f, 0.62f}},
        {"KeyD", {0.27f, 0.62f}}, {"KeyF", {0.33f, 0.62f}}, {"KeyG", {0.39f, 0.62f}},
        {"KeyH", {0.45f, 0.62f}}, {"KeyJ", {0.51f, 0.62f}}, {"KeyK", {0.57f, 0.62f}},
        {"KeyL", {0.63f, 0.62f}}, {"Semicolon", {0.69f, 0.62f}}, {"Quote", {0.75f, 0.62f}},
        {"Enter", {0.84f, 0.62f}}, {"PageDown", {0.95f, 0.62f}},
        {"ShiftLeft", {0.08f, 0.78f}}, {"KeyZ", {0.18f, 0.78f}}, {"KeyX", {0.24f, 0.78f}},
        {"KeyC", {0.30f, 0.78f}}, {"KeyV", {0.36f, 0.78f}}, {"KeyB", {0.42f, 0.78f}},
        {"KeyN", {0.48f, 0.78f}}, {"KeyM", {0.54f, 0.78f}}, {"Comma", {0.60f, 0.78f}},
        {"Period", {0.66f, 0.78f}}, {"Slash", {0.72f, 0.78f}}, {"ShiftRight", {0.80f, 0.78f}},
        {"ArrowUp", {0.88f, 0.78f}}, {"End", {0.95f, 0.78f}},
        {"ControlLeft", {0.05f, 0.90f}}, {"MetaLeft", {0.12f, 0.90f}}, {"AltLeft", {0.18f, 0.90f}},
        {"Space", {0.42f, 0.90f}}, {"AltRight", {0.66f, 0.90f}}, {"ControlRight", {0.73f, 0.90f}},
        {"ArrowLeft", {0.82f, 0.90f}}, {"ArrowDown", {0.88f, 0.90f}}, {"ArrowRight", {0.95f, 0.90f}},
    };
    if (code) {
        auto it = map.find(code);
        if (it != map.end()) return it->second;
    }
    float fx = std::fmod(0.15f + 0.6180339f * float(seq), 0.78f) + 0.11f;
    float fy = std::fmod(0.20f + 0.3819660f * float(seq), 0.65f) + 0.17f;
    return {fx, fy};
}

struct Scene {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> psSim, psDisplay;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11DepthStencilState> depth;

    ComPtr<ID3D11Texture2D> simTex[2], dyeTex[2];
    ComPtr<ID3D11RenderTargetView> simRTV[2], dyeRTV[2];
    ComPtr<ID3D11ShaderResourceView> simSRV[2], dyeSRV[2];
    int ping = 0;

    json values = json::object();
    Settings set;
    std::vector<ImpulseGPU> pending;
    std::vector<WaveRingCPU> activeWaves;
    uint32_t rngSeq = 1;
    double previous = -1;
    float idleRemaining = 0.f;
    bool dirty = true;
    float lastPtrX = -1.f, lastPtrY = -1.f;

    bool create_sim_targets() {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kSimW; td.Height = kSimH;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(device->CreateTexture2D(&td, nullptr, &simTex[i]))) return false;
            if (FAILED(device->CreateRenderTargetView(simTex[i].Get(), nullptr, &simRTV[i]))) return false;
            if (FAILED(device->CreateShaderResourceView(simTex[i].Get(), nullptr, &simSRV[i]))) return false;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &dyeTex[i]))) return false;
            if (FAILED(device->CreateRenderTargetView(dyeTex[i].Get(), nullptr, &dyeRTV[i]))) return false;
            if (FAILED(device->CreateShaderResourceView(dyeTex[i].Get(), nullptr, &dyeSRV[i]))) return false;
        }
        clear_sim();
        return true;
    }

    void clear_sim() {
        const float zero[4]{0, 0, 0, 0};
        for (int i = 0; i < 2; ++i) {
            if (simRTV[i]) ctx->ClearRenderTargetView(simRTV[i].Get(), zero);
            if (dyeRTV[i]) ctx->ClearRenderTargetView(dyeRTV[i].Get(), zero);
        }
        idleRemaining = 0.f;
        pending.clear();
        activeWaves.clear();
        dirty = true;
    }

    bool init_pipeline() {
        if (FAILED(device->CreateVertexShader(g_vs_main, sizeof(g_vs_main), nullptr, &vs))) return false;
        if (FAILED(device->CreatePixelShader(g_ps_sim, sizeof(g_ps_sim), nullptr, &psSim))) return false;
        if (FAILED(device->CreatePixelShader(g_ps_display, sizeof(g_ps_display), nullptr, &psDisplay))) return false;
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = sizeof(Globals); b.Usage = D3D11_USAGE_DYNAMIC;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER; b.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&b, nullptr, &cb))) return false;
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&s, &sampler))) return false;
        D3D11_RASTERIZER_DESC r{};
        r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; r.DepthClipEnable = TRUE;
        if (FAILED(device->CreateRasterizerState(&r, &raster))) return false;
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&bd, &blend))) return false;
        D3D11_DEPTH_STENCIL_DESC dd{};
        if (FAILED(device->CreateDepthStencilState(&dd, &depth))) return false;
        return create_sim_targets();
    }

    RGB pick_impulse_color(uint32_t seq) const {
        static constexpr RGB kPalettes[5][4] = {
            // 0: 赛博青紫 Cyber Cyan-Violet
            {{0.10f, 0.85f, 1.00f}, {0.35f, 0.50f, 1.00f}, {0.82f, 0.25f, 1.00f}, {0.15f, 0.98f, 0.82f}},
            // 1: 莱茵琥珀 Rhine Amber & Slate
            {{1.00f, 0.62f, 0.12f}, {1.00f, 0.36f, 0.10f}, {0.96f, 0.84f, 0.42f}, {0.25f, 0.76f, 0.92f}},
            // 2: 冰川极光 Glacial Aurora
            {{0.15f, 0.95f, 0.70f}, {0.12f, 0.72f, 1.00f}, {0.55f, 0.42f, 1.00f}, {0.65f, 0.98f, 0.92f}},
            // 3: 烈焰熔岩 Molten Lava
            {{1.00f, 0.22f, 0.10f}, {1.00f, 0.55f, 0.08f}, {1.00f, 0.86f, 0.24f}, {0.85f, 0.12f, 0.28f}},
            // 4: 樱花幻彩 Sakura Pastel
            {{1.00f, 0.45f, 0.70f}, {0.98f, 0.72f, 0.86f}, {0.65f, 0.55f, 1.00f}, {0.42f, 0.88f, 0.96f}},
        };
        if (set.colorMode == 0) return set.primaryColor;
        if (set.colorMode == 1) return (seq & 1u) ? set.secondaryColor : set.primaryColor;
        if (set.colorMode == 2) return kPalettes[set.palettePreset][seq & 3u];
        if (set.colorMode == 3) return set.customColors[seq & 3u];
        // 4: Random vivid hue per keystroke (golden-angle dispersion + slight jitter)
        float h = std::fmod(float(seq) * 137.507764f + float((seq * 2654435761u) & 63u), 360.f);
        return hsv_to_rgb(h, 0.86f, 1.0f);
    }

    void push_impulse(float x, float y, float halfW, float halfH, float vx, float vy, float feather) {
        if (pending.size() >= kMaxImpulses) pending.erase(pending.begin());
        uint32_t seq = rngSeq++;
        RGB c = pick_impulse_color(seq);
        ImpulseGPU im{};
        im.posVel[0] = std::clamp(x, 0.f, 1.f);
        im.posVel[1] = std::clamp(y, 0.f, 1.f);
        im.posVel[2] = vx * set.burstStrength;
        im.posVel[3] = vy * set.burstStrength;
        im.colorRad[0] = c[0];
        im.colorRad[1] = c[1];
        im.colorRad[2] = c[2];
        im.colorRad[3] = feather * set.edgeFeather;
        im.halfBox[0] = halfW * set.keyScale;
        im.halfBox[1] = halfH * set.keyScale;
        pending.push_back(im);
        if (activeWaves.size() >= kMaxWaves) activeWaves.erase(activeWaves.begin());
        activeWaves.push_back({im.posVel[0], im.posVel[1], 0.f, halfW * set.keyScale, c[0], c[1], c[2], set.burstStrength});
        float visc = std::max(set.fluidViscosity, 0.5f);
        idleRemaining = std::max(idleRemaining, (set.motionStyle == 5 ? 7.2f : 5.5f) / visc);
        dirty = true;
    }

    void on_key(const A75Event *e) {
        float x = e->x, y = e->y;
        float halfW = 0.029288f, halfH = 0.078459f; // 1U default from fm-calibration
        const auto &kmap = action75_key_rects();
        if (e->code) {
            auto it = kmap.find(e->code);
            if (it != kmap.end()) {
                halfW = it->second.halfW;
                halfH = it->second.halfH;
                if (x <= 0.0001f && y <= 0.0001f) {
                    x = it->second.x;
                    y = it->second.y;
                }
            }
        }
        if (x <= 0.0001f && y <= 0.0001f) {
            auto p = fallback_key_pos(e->code, rngSeq);
            x = p.first; y = p.second;
        }
        float ang = float((rngSeq * 2654435761u) & 1023u) / 1024.f * 2.f * kPi;
        float speed = 0.85f;
        push_impulse(x, y, halfW, halfH, std::cos(ang) * speed, std::sin(ang) * speed, 0.042f);
    }

    void on_pointer(const A75Event *e) {
        if (!set.pointerInteract) return;
        float vx = 0.f, vy = 0.f;
        if (lastPtrX >= 0.f && e->type == A75_POINTER_MOVE) {
            vx = std::clamp((e->x - lastPtrX) * 18.f, -2.2f, 2.2f);
            vy = std::clamp((e->y - lastPtrY) * 18.f, -2.2f, 2.2f);
        } else {
            float ang = float((rngSeq * 2654435761u) & 1023u) / 1024.f * 2.f * kPi;
            vx = std::cos(ang) * 0.7f; vy = std::sin(ang) * 0.7f;
        }
        lastPtrX = e->x; lastPtrY = e->y;
        push_impulse(e->x, e->y, 0.f, 0.f, vx, vy, e->type == A75_POINTER_DOWN ? 0.075f : 0.055f);
    }

    void settings(const char *payload) {
        json j = json::parse(payload ? payload : "{}", nullptr, false);
        if (j.is_object()) for (auto it = j.begin(); it != j.end(); ++it) values[it.key()] = it.value();
        set = Settings{};
        set.read(values);
        dirty = true;
    }

    void fill_globals(Globals &g, UINT w, UINT h, float dt, double timeSec) {
        std::memset(&g, 0, sizeof(g));
        g.screen[0] = float(w); g.screen[1] = float(h); g.screen[2] = 1.f / w; g.screen[3] = 1.f / h;
        g.sim[0] = float(kSimW); g.sim[1] = float(kSimH); g.sim[2] = 1.f / kSimW; g.sim[3] = 1.f / kSimH;
        float cols = std::round(set.gridDensity);
        float rows = std::max(4.f, std::round(cols * float(h) / float(w)));
        g.grid[0] = cols; g.grid[1] = rows; g.grid[2] = set.cellGap; g.grid[3] = float(set.pixelShape);
        g.phys[0] = dt; g.phys[1] = set.fluidViscosity; g.phys[2] = set.turbulence; g.phys[3] = float(pending.size());
        g.look[0] = float(set.themeMode); g.look[1] = float(set.colorMode);
        g.look[2] = set.glowIntensity; g.look[3] = set.gridLineOpacity;
        g.bgColor[3] = set.backgroundOpacity;
        g.gridColor[3] = set.backgroundBrightness / 100.f;

        if (set.themeMode == 0) {
            g.bgColor[0] = 0.035f; g.bgColor[1] = 0.039f; g.bgColor[2] = 0.051f;
            g.gridColor[0] = 0.22f; g.gridColor[1] = 0.26f; g.gridColor[2] = 0.34f;
        } else if (set.themeMode == 1) {
            g.bgColor[0] = 0.945f; g.bgColor[1] = 0.941f; g.bgColor[2] = 0.922f;
            g.gridColor[0] = 0.68f; g.gridColor[1] = 0.67f; g.gridColor[2] = 0.63f;
        } else {
            g.bgColor[0] = 0.075f; g.bgColor[1] = 0.090f; g.bgColor[2] = 0.118f;
            g.gridColor[0] = 0.32f; g.gridColor[1] = 0.38f; g.gridColor[2] = 0.48f;
        }
        for (int k = 0; k < 3; ++k) {
            g.primColor[k] = set.primaryColor[k];
            g.secColor[k] = set.secondaryColor[k];
        }
        g.fx[0] = float(set.motionStyle);
        g.fx[1] = float(std::fmod(timeSec, 1000.0));
        g.fx[2] = set.sizePulse;
        g.fx[3] = float(std::min<size_t>(activeWaves.size(), kMaxWaves));
        switch (set.motionStyle) {
        case 1: g.fxParam[0] = set.shockFreq; g.fxParam[1] = set.shockSpeed; break;
        case 2: g.fxParam[0] = set.glitchStrength; g.fxParam[1] = set.glitchRate; g.fxParam[2] = set.glitchRgb; break;
        case 3: g.fxParam[0] = set.sparkleRate; g.fxParam[1] = set.sparkleDensity; break;
        case 4: g.fxParam[0] = set.rainGravity; break;
        case 5: g.fxParam[0] = set.reactorSpacing; g.fxParam[1] = set.reactorSpeed; g.fxParam[2] = set.reactorMinGlow; break;
        case 6: g.fxParam[0] = set.dotPush; break;
        case 7: g.fxParam[0] = set.patternFreq; g.fxParam[1] = set.patternSpeed; break;
        case 8: g.fxParam[0] = set.rippleWarp; g.fxParam[1] = set.rippleLineWidth; break;
        case 9: g.fxParam[0] = set.lensPower; break;
        case 10: g.fxParam[0] = set.waterSpeed; g.fxParam[1] = set.waterFreq; g.fxParam[2] = set.waterBand; break;
        default: break;
        }
        for (size_t i = 0; i < pending.size() && i < kMaxImpulses; ++i) g.imp[i] = pending[i];
        for (size_t i = 0; i < activeWaves.size() && i < kMaxWaves; ++i) {
            g.waves[i].posAge[0] = activeWaves[i].x;
            g.waves[i].posAge[1] = activeWaves[i].y;
            g.waves[i].posAge[2] = activeWaves[i].age;
            g.waves[i].posAge[3] = activeWaves[i].halfW;
            g.waves[i].colStr[0] = activeWaves[i].r;
            g.waves[i].colStr[1] = activeWaves[i].g;
            g.waves[i].colStr[2] = activeWaves[i].b;
            g.waves[i].colStr[3] = activeWaves[i].strength;
        }
    }

    int32_t render(const A75Frame *f) {
        double dtD = previous < 0 ? 0.0 : std::clamp(f->seconds - previous, 0.0, 0.05);
        float dt = float(dtD);
        for (auto &w : activeWaves) w.age += dt;
        float maxWaveAge = 4.5f / std::max(set.fluidViscosity, 0.5f);
        activeWaves.erase(
            std::remove_if(activeWaves.begin(), activeWaves.end(), [&](const WaveRingCPU &w) { return w.age > maxWaveAge; }),
            activeWaves.end());
        bool active = idleRemaining > 0.f || !pending.empty() || !activeWaves.empty();

        if (active) {
            Globals g;
            fill_globals(g, f->width, f->height, dt > 0 ? dt : 0.016f, f->seconds);
            D3D11_MAPPED_SUBRESOURCE map{};
            if (FAILED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return -2;
            std::memcpy(map.pData, &g, sizeof(g));
            ctx->Unmap(cb.Get(), 0);

            int dst = 1 - ping;
            ID3D11RenderTargetView *simRtvs[2] = {simRTV[dst].Get(), dyeRTV[dst].Get()};
            ctx->OMSetRenderTargets(2, simRtvs, nullptr);
            float bf[4]{};
            ctx->OMSetBlendState(blend.Get(), bf, 0xffffffff);
            ctx->OMSetDepthStencilState(depth.Get(), 0);
            D3D11_VIEWPORT svp{0, 0, float(kSimW), float(kSimH), 0, 1};
            ctx->RSSetViewports(1, &svp);
            ctx->RSSetState(raster.Get());
            ctx->IASetInputLayout(nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(psSim.Get(), nullptr, 0);
            ID3D11Buffer *cbs[] = {cb.Get()};
            ctx->PSSetConstantBuffers(0, 1, cbs);
            ID3D11ShaderResourceView *inSrvs[2] = {simSRV[ping].Get(), dyeSRV[ping].Get()};
            ctx->PSSetShaderResources(0, 2, inSrvs);
            ID3D11SamplerState *ss[] = {sampler.Get()};
            ctx->PSSetSamplers(0, 1, ss);
            ctx->Draw(3, 0);

            ID3D11ShaderResourceView *none[2] = {};
            ctx->PSSetShaderResources(0, 2, none);
            ping = dst;
            pending.clear();
            idleRemaining = std::max(0.f, idleRemaining - dt);
        }

        // Display pass
        {
            Globals g;
            fill_globals(g, f->width, f->height, dt, f->seconds);
            D3D11_MAPPED_SUBRESOURCE map{};
            if (FAILED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return -2;
            std::memcpy(map.pData, &g, sizeof(g));
            ctx->Unmap(cb.Get(), 0);

            ID3D11RenderTargetView *rtv = f->target;
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            float bf[4]{};
            ctx->OMSetBlendState(blend.Get(), bf, 0xffffffff);
            ctx->OMSetDepthStencilState(depth.Get(), 0);
            D3D11_VIEWPORT vp{0, 0, float(f->width), float(f->height), 0, 1};
            ctx->RSSetViewports(1, &vp);
            ctx->RSSetState(raster.Get());
            ctx->IASetInputLayout(nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(psDisplay.Get(), nullptr, 0);
            ID3D11Buffer *cbs[] = {cb.Get()};
            ctx->PSSetConstantBuffers(0, 1, cbs);
            ID3D11ShaderResourceView *srvs[2] = {simSRV[ping].Get(), dyeSRV[ping].Get()};
            ctx->PSSetShaderResources(0, 2, srvs);
            ID3D11SamplerState *ss[] = {sampler.Get()};
            ctx->PSSetSamplers(0, 1, ss);
            ctx->Draw(3, 0);

            ID3D11ShaderResourceView *none[2] = {};
            ctx->PSSetShaderResources(0, 2, none);
        }

        dirty = false;
        if (idleRemaining > 0.f || !activeWaves.empty()) {
            previous = f->seconds;
            if (set.fpsCap > 0 && set.fpsCap < 60) return int32_t(1000 / set.fpsCap);
            return 0;
        }
        previous = -1;
        return -1;
    }
};

void *__cdecl create(const A75Create *cfg) {
    if (!cfg || cfg->size < sizeof(A75Create) || !cfg->device || !cfg->context) return nullptr;
    auto *s = new (std::nothrow) Scene;
    if (!s) return nullptr;
    try {
        s->device = cfg->device;
        s->ctx = cfg->context;
        if (!s->init_pipeline()) {
            delete s;
            return nullptr;
        }
        s->settings(cfg->settings_json);
    } catch (...) {
        delete s;
        return nullptr;
    }
    return s;
}

void __cdecl on_event(void *inst, const A75Event *e) {
    if (!inst || !e || e->size < sizeof(A75Event)) return;
    auto &s = *static_cast<Scene *>(inst);
    try {
        switch (e->type) {
        case A75_SETTINGS: s.settings(e->settings_json); break;
        case A75_KEY_DOWN: s.on_key(e); break;
        case A75_POINTER_DOWN:
        case A75_POINTER_MOVE: s.on_pointer(e); break;
        case A75_PAUSE: s.clear_sim(); s.previous = -1; break;
        case A75_RESUME:
        case A75_RESIZE: s.previous = -1; s.dirty = true; break;
        case A75_INPUT_RESET: s.lastPtrX = -1.f; s.lastPtrY = -1.f; break;
        default: break;
        }
    } catch (...) {
    }
}

int32_t __cdecl render(void *inst, const A75Frame *f) {
    if (!inst || !f || f->size < sizeof(A75Frame) || !f->target || !f->width || !f->height) return -2;
    try {
        return static_cast<Scene *>(inst)->render(f);
    } catch (...) {
        return -2;
    }
}

void __cdecl destroy(void *inst) {
    delete static_cast<Scene *>(inst);
}
}  // namespace

extern "C" const A75Wallpaper *__cdecl Action75GetWallpaper(uint32_t abi) {
    static const A75Wallpaper api = {sizeof(A75Wallpaper), ACTION75_WALLPAPER_ABI, create, on_event, render, destroy, nullptr};
    return abi == api.abi ? &api : nullptr;
}
