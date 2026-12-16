// Fluid Pixel Cursor - Action75 Interactive Wallpaper (D3D11)
// Pass 1 (PSSim): 192x72 ping-pong fluid advection + vorticity + dye mixing.
// Pass 2 (PSDisplay): Crisp quantized pixel-matrix grid with SDF shapes & themes.

Texture2D<float4> SimTex : register(t0);
Texture2D<float4> DyeTex : register(t1);
SamplerState Lin : register(s0);

#define MAX_IMPULSES 16
#define MAX_WAVES 12

struct Impulse {
    float4 posVel;   // x, y (0..1), vx, vy
    float4 colorRad; // r, g, b, feather (normalized Y units)
    float4 halfBox;  // halfW, halfH (normalized UV), 0, 0
};

struct WaveRing {
    float4 posAge;   // x, y, ageSec, halfW
    float4 colStr;   // r, g, b, strength
};

cbuffer Globals : register(b0) {
    float4 gScreen;    // w, h, 1/w, 1/h
    float4 gSim;       // simW, simH, 1/simW, 1/simH
    float4 gGrid;      // cols, rows, cellGap, pixelShape (0..7)
    float4 gPhys;      // dt, viscosity, turbulence, impulseCount
    float4 gLook;      // themeMode (0..2), colorMode (0..4), glowIntensity, gridLineOpacity
    float4 gBgColor;   // rgb, background opacity
    float4 gGridColor; // rgb, background brightness
    float4 gPrimColor; // rgb, unused
    float4 gSecColor;  // rgb, unused
    float4 gFx;        // motionStyle (0..10), timeSec, sizePulse (0..1), waveCount
    float4 gFxParam;   // per-mode dedicated parameters (p0, p1, p2, p3)
    Impulse gImp[MAX_IMPULSES];
    WaveRing gWaves[MAX_WAVES];
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

struct SimOut {
    float4 sim : SV_Target0; // vx, vy, energy, 0
    float4 dye : SV_Target1; // r, g, b, weight
};

SimOut PSSim(VSOut i) {
    float2 uv = i.uv;
    float2 texel = gSim.zw;
    float dt = gPhys.x;
    float visc = gPhys.y;
    float turb = gPhys.z;

    float4 curSim = SimTex.SampleLevel(Lin, uv, 0);
    // Semi-Lagrangian backtrace
    float2 prevUV = clamp(uv - curSim.xy * dt * 0.45, texel * 0.5, 1.0 - texel * 0.5);
    float4 advSim = SimTex.SampleLevel(Lin, prevUV, 0);
    float4 advDye = DyeTex.SampleLevel(Lin, prevUV, 0);

    // Subtle curl / vorticity confinement
    float4 sL = SimTex.SampleLevel(Lin, uv - float2(texel.x, 0), 0);
    float4 sR = SimTex.SampleLevel(Lin, uv + float2(texel.x, 0), 0);
    float4 sD = SimTex.SampleLevel(Lin, uv - float2(0, texel.y), 0);
    float4 sU = SimTex.SampleLevel(Lin, uv + float2(0, texel.y), 0);

    float curl = (sR.y - sL.y) - (sU.x - sD.x);
    float2 grad = float2(abs(sR.z) - abs(sL.z), abs(sU.z) - abs(sD.z));
    float glen = length(grad) + 1e-4;
    float2 swirl = float2(grad.y, -grad.x) / glen * curl * turb * dt * 0.35;

    // Gentle neighbor diffusion for smooth pixel bleed
    float4 blurSim = 0.25 * (sL + sR + sD + sU);
    float2 vel = lerp(advSim.xy, blurSim.xy, saturate(dt * 4.0)) + swirl;
    int motionStyle = (int)gFx.x;
    if (motionStyle == 4) {
        // Gravity Rain / Cascade: pull active fluid downward
        vel.y += gFxParam.x * dt * saturate(advSim.z * 2.0);
    } else if (motionStyle == 5) {
        // Reactor Surge: no thermal drift, stay anchored for clean regular lattice dimming
        vel *= 0.25;
    }
    float energy = lerp(advSim.z, blurSim.z, saturate(dt * 3.0));

    float decayVel = exp(-dt * (1.2 + visc * 0.9));
    float decayEnergy = exp(-dt * (motionStyle == 5 ? visc * 0.8 : visc));
    vel *= decayVel;
    energy *= decayEnergy;
    advDye *= decayEnergy;

    // Aspect-corrected keycap-box distance so wide keys (Space, Backspace, Shift, Caps, \) fill their full keycap
    float aspect = gScreen.x * gScreen.w;
    int count = (int)gPhys.w;
    [loop] for (int k = 0; k < count; ++k) {
        float2 p = gImp[k].posVel.xy;
        float2 iv = gImp[k].posVel.zw;
        float3 ic = gImp[k].colorRad.rgb;
        float rad = max(gImp[k].colorRad.w, 0.008);
        float2 hb = gImp[k].halfBox.xy;

        float2 d = abs(uv - p) - hb;
        float2 outside = max(d, 0.0);
        outside.x *= aspect;
        float dist2 = dot(outside, outside);
        float w = exp(-dist2 / (rad * rad));
        if (w > 0.002) {
            vel += iv * w;
            energy = min(energy + w * 1.15, 2.2);
            advDye.rgb += ic * w * 1.25;
            advDye.a += w * 1.25;
        }
    }

    if (energy < 0.002) {
        energy = 0.0;
        vel = 0.0;
        advDye = 0.0;
    }

    SimOut o;
    o.sim = float4(clamp(vel, -4.0, 4.0), energy, 0.0);
    o.dye = max(advDye, 0.0);
    return o;
}

float sdBox(float2 p, float2 b) {
    float2 d = abs(p) - b;
    return length(max(d, 0.0)) + min(max(d.x, d.y), 0.0);
}

float sdCross(float2 p, float halfLen, float thick) {
    float d1 = sdBox(p, float2(halfLen, thick));
    float d2 = sdBox(p, float2(thick, halfLen));
    return min(d1, d2);
}

float sdEquilateralTriangle(float2 p, float r) {
    const float k = 1.7320508;
    p.x = abs(p.x) - r;
    p.y = p.y + r / k;
    if (p.x + k * p.y > 0.0) p = float2(p.x - k * p.y, -k * p.x - p.y) / 2.0;
    p.x -= clamp(p.x, -2.0 * r, 0.0);
    return -length(p) * sign(p.y);
}

float sdDiamond(float2 p, float r) {
    return (abs(p.x) + abs(p.y) - r) * 0.70710678;
}

float sdHexagon(float2 p, float r) {
    const float3 k = float3(-0.8660254, 0.5, 0.57735027);
    p = abs(p);
    p -= 2.0 * min(dot(k.xy, p), 0.0) * k.xy;
    p -= float2(clamp(p.x, -k.z * r, k.z * r), r);
    return length(p) * sign(p.y);
}

float evalShape(int shape, float2 p, float halfSize) {
    if (shape == 0) return sdBox(p, float2(halfSize, halfSize));
    if (shape == 1) {
        float r = halfSize * 0.35;
        return sdBox(p, float2(halfSize - r, halfSize - r)) - r;
    }
    if (shape == 2) return length(p) - halfSize;
    if (shape == 3) return sdCross(p, halfSize, halfSize * 0.32);
    if (shape == 4) return sdEquilateralTriangle(float2(p.x, -p.y), halfSize * 0.92);
    if (shape == 5) return sdDiamond(p, halfSize * 1.08);
    return sdHexagon(p, halfSize * 0.92);
}

float hash12(float2 p) {
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float4 PSDisplay(VSOut i) : SV_Target {
    float2 uv = i.uv;
    float2 dims = gGrid.xy;
    float gap = gGrid.z;
    int shape = (int)gGrid.w;
    int motionStyle = (int)gFx.x;
    float timeSec = gFx.y;
    float sizePulse = gFx.z;
    float aspect = gScreen.x * gScreen.w;

    float2 gridUV = uv * dims;
    float2 cellIdx = floor(gridUV);
    float2 cellUV = (cellIdx + 0.5) / dims;
    float2 f = frac(gridUV) - 0.5; // -0.5 .. 0.5 inside each cell

    // Motion Style 2: Cyber Glitch horizontal row shift
    float2 sampleUV = cellUV;
    float rowGlitch = 0.0;
    if (motionStyle == 2) {
        float tBucket = floor(timeSec * max(gFxParam.y, 1.0));
        float rnd = hash12(float2(cellIdx.y, tBucket));
        if (rnd > 0.78) {
            rowGlitch = (rnd - 0.78) * 4.5 * ((hash12(float2(tBucket, cellIdx.y)) > 0.5) ? 1.0 : -1.0);
            sampleUV.x = saturate(sampleUV.x + rowGlitch * 0.035 * gFxParam.x);
        }
    }

    float4 sim = SimTex.SampleLevel(Lin, sampleUV, 0);
    float4 dye = DyeTex.SampleLevel(Lin, sampleUV, 0);

    float energy = saturate(sim.z);
    float speed = length(sim.xy);
    float3 waveColAccum = 0.0;
    float waveWeightAccum = 0.0;

    // Motion Style 10: True concentric radial Water Ripple from recent keystrokes
    if (motionStyle == 10) {
        int wCount = (int)gFx.w;
        float rippleEnergy = 0.0;
        float wSpeed = max(gFxParam.x, 0.05);
        float wFreq = max(gFxParam.y, 4.0);
        float wBand = max(gFxParam.z, 0.01);
        [loop] for (int w = 0; w < wCount; ++w) {
            float2 wp = gWaves[w].posAge.xy;
            float age = gWaves[w].posAge.z;
            float str = gWaves[w].colStr.w;
            float2 d = cellUV - wp;
            d.x *= aspect;
            float dist = length(d);
            float radius = age * wSpeed;
            float band = exp(-pow((dist - radius) / wBand, 2.0));
            float ring = 0.5 + 0.5 * cos((dist - radius) * wFreq);
            float fade = exp(-age * gPhys.y * 0.85) * str;
            float hit = band * (0.45 + 0.55 * ring) * fade;
            rippleEnergy += hit;
            waveColAccum += gWaves[w].colStr.rgb * hit;
            waveWeightAccum += hit;
        }
        energy = saturate(max(energy * 0.45, rippleEnergy * 1.15));
    }

    // Motion Style 1: Shockwave Ring modulation
    if (motionStyle == 1 && energy > 0.01) {
        float wave = 0.55 + 0.45 * sin(energy * gFxParam.x - timeSec * gFxParam.y + speed * 4.0);
        energy = saturate(energy * (0.65 + 0.65 * wave));
    }

    // Motion Style 3: Kinetic Sparkle / Digital Flicker
    if (motionStyle == 3 && energy > 0.01) {
        float tStep = floor(timeSec * max(gFxParam.x, 1.0));
        float blink = hash12(cellIdx + tStep * 0.37);
        float keep = smoothstep(0.05, 0.45, energy);
        if (blink > keep + (0.75 - gFxParam.y)) energy *= 0.25;
        else energy = min(energy * 1.25, 1.0);
    }

    // Motion Style 5: Reactor Surge (regular spaced bright/dark control-rod bands, dimming together)
    if (motionStyle == 5 && energy > 0.004) {
        float period = max(gFxParam.x, 1.0);
        float band = 0.5 + 0.5 * cos(cellIdx.x * (3.14159265 / period));
        float minG = clamp(gFxParam.z, 0.0, 0.85);
        float pulse = minG + (1.0 - minG) * (0.5 + 0.5 * sin(timeSec * gFxParam.y));
        energy = saturate(energy * (0.20 + 0.80 * band) * pulse);
    }

    // Motion Style 7: Pattern Waves (travelling silk wave folds across dot radius & brightness)
    float waveSizeScale = 1.0;
    if (motionStyle == 7 && energy > 0.004) {
        float fold = 0.5 + 0.5 * sin((cellIdx.x + cellIdx.y * 0.7) * gFxParam.x - timeSec * gFxParam.y);
        waveSizeScale = 0.45 + 0.70 * fold;
        energy = saturate(energy * (0.40 + 0.75 * fold));
    }

    // Motion Style 6: Dot Grid (elastic deflection away from velocity + spring-back)
    if (motionStyle == 6) {
        f -= clamp(sim.xy * gFxParam.x, -0.38, 0.38);
    }

    // Motion Style 9: Dot Field (local lens magnification/pinch)
    if (motionStyle == 9 && energy > 0.004) {
        float pinch = 1.0 + energy * gFxParam.x;
        f /= pinch;
        waveSizeScale = 0.65 + 0.55 * energy;
    }

    // Dynamic cell size pop (active pixels swell/shrink crisply)
    float baseHalf = max(0.5 - gap * 0.5, 0.08);
    float halfSize = lerp(baseHalf * (1.0 - 0.28 * sizePulse), min(0.49, baseHalf * (1.0 + 0.22 * sizePulse)), saturate(energy));
    halfSize = clamp(halfSize * waveSizeScale, 0.04, 0.49);

    int cellShape = shape;
    float2 shapeP = f;
    if (shape == 7) {
        // Shape Grid Mix: alternating geometric shapes + subtle rotation on energy
        cellShape = ((int)cellIdx.x + (int)cellIdx.y * 2) % 4;
        if (cellShape == 0) cellShape = 0;      // Square
        else if (cellShape == 1) cellShape = 4; // Triangle
        else if (cellShape == 2) cellShape = 5; // Diamond
        else cellShape = 6;                     // Hexagon
        float rot = energy * 0.785398;
        float ca = cos(rot), sa = sin(rot);
        shapeP = float2(ca * f.x - sa * f.y, sa * f.x + ca * f.y);
    }

    float d = evalShape(cellShape, shapeP, halfSize);
    float cellPx = gScreen.x / dims.x;
    float aa = max(1.2 / cellPx, 0.015);
    float cellMask = saturate(0.5 - d / aa);

    // Motion Style 8: Ripple Grid (luminous undulating grid lines + cell highlights)
    if (motionStyle == 8) {
        float2 warp = sim.xy * gFxParam.x * energy;
        float2 gf = abs(frac(gridUV + warp) - 0.5);
        float lineDist = min(0.5 - gf.x, 0.5 - gf.y);
        float lineMask = saturate(1.0 - lineDist / (aa * max(gFxParam.y, 0.4)));
        cellMask = max(cellMask * 0.75, lineMask * (0.25 + 0.75 * energy));
    }

    // Base background & subtle resting matrix
    float3 bg = gBgColor.rgb;
    float3 resting = lerp(bg, gGridColor.rgb, gLook.w);
    float3 col = lerp(bg, resting, cellMask);
    // Only the resting grid changes. Keep the paper tint used by active
    // cells untouched and spread the light theme's headroom over 100..200%.
    float gain = gGridColor.a;
    col = gain <= 1.0 ? col * gain : col + min(col, 1.0 - col) * (gain - 1.0);

    float3 foreground = 0.0;
    float coverage = 0.0;
    if (energy > 0.002) {
        int colorMode = (int)gLook.y;
        float3 pixCol;
        if (colorMode == 0) {
            pixCol = gPrimColor.rgb;
        } else if (colorMode == 1) {
            pixCol = lerp(gPrimColor.rgb, gSecColor.rgb, saturate(energy * 0.85 + speed * 0.25));
        } else if (motionStyle == 10 && waveWeightAccum > 1e-4) {
            pixCol = waveColAccum / waveWeightAccum;
        } else {
            pixCol = dye.a > 1e-4 ? (dye.rgb / dye.a) : gPrimColor.rgb;
        }

        // Cyber Glitch subtle chromatic shift on glitched rows
        if (motionStyle == 2 && abs(rowGlitch) > 0.01) {
            pixCol = lerp(pixCol, pixCol.brg, gFxParam.z);
        }

        // Crisp velocity/energy luminance boost
        float glow = gLook.z;
        float pop = saturate(energy * 1.15);
        float3 lit = pixCol * (0.45 + 0.85 * pop) * glow;
        float core = pow(saturate(energy * 0.75 + speed * 0.25), 2.5) * 0.35 * glow;
        int theme = (int)gLook.x;
        if (theme == 1) {
            lit = pixCol * (0.65 + 0.45 * glow);
        } else {
            lit = lit + core;
        }

        coverage = smoothstep(0.01, 0.22, energy) * cellMask;
        foreground = saturate(lit) * coverage;
        col = lerp(col, theme == 1 ? lerp(bg, lit, pop) : lit, coverage);
    }

    // The resting matrix is part of the background. Keep the excited cells
    // as a premultiplied layer, independent of the background slider.
    return lerp(float4(foreground, coverage), float4(saturate(col), 1.0), gBgColor.a);
}
