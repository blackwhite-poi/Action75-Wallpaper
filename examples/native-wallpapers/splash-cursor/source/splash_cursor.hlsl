// Splash Cursor - Navier-Stokes Fluid & Bloom HLSL Shaders (SM 5.0)
// Faithfully ported from ReactBits SplashCursor.jsx

cbuffer PassConstants : register(b0) {
    float4 uTexelSize;   // xy = texelSize, zw = unused
    float4 uPointA;      // xy = pointA (or point), zw = pointB
    float4 uColorA;      // rgb = colorA (or vel/color, adjusted paper in PSDisplay), w = radius
    float4 uColorB;      // rgb = colorB, w = aspectRatio
    float4 uParams0;     // x = dt, y = dissipation/value/strength/curl, z = seed, w = intensity
    float4 uCurve;       // xyz = bloom curve, w = threshold
    float4 uDisplay;     // x = shading, y = bloom, z = light, w = unused
    float4 uBgColor;     // rgb = background color, w = background opacity
};

SamplerState uLinearClamp : register(s0);
SamplerState uPointClamp  : register(s1);

Texture2D uTex0 : register(t0);
Texture2D uTex1 : register(t1);

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
    float2 vL  : TEXCOORD1;
    float2 vR  : TEXCOORD2;
    float2 vT  : TEXCOORD3;
    float2 vB  : TEXCOORD4;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    o.vL = uv - float2(uTexelSize.x, 0.0);
    o.vR = uv + float2(uTexelSize.x, 0.0);
    o.vT = uv + float2(0.0, uTexelSize.y);
    o.vB = uv - float2(0.0, uTexelSize.y);
    return o;
}

float4 PSClear(VSOut i) : SV_TARGET {
    return uParams0.y * uTex0.Sample(uLinearClamp, i.uv);
}

float4 PSSplat(VSOut i) : SV_TARGET {
    float aspectRatio = uColorB.w;
    float2 scale = float2(aspectRatio, 1.0);
    float2 pa = (i.uv - uPointA.xy) * scale;
    float2 ba = (uPointA.zw - uPointA.xy) * scale;
    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-9), 0.0, 1.0);
    float2 d = pa - ba * h;
    float3 base = uTex0.Sample(uLinearClamp, i.uv).xyz;
    float radius = max(uColorA.w, 1e-6);
    return float4(base + exp(-dot(d, d) / radius) * uColorA.xyz, 1.0);
}

float4 PSBurst(VSOut i) : SV_TARGET {
    float aspectRatio = uColorB.w;
    float2 d = (i.uv - uPointA.xy) * float2(aspectRatio, 1.0);
    float dist = length(d);
    float2 dir = d / max(dist, 0.00001);
    float angle = atan2(d.y, d.x);
    float seed = uParams0.z;
    float petals = 0.78 + 0.22 * sin(angle * 5.0 + seed) * sin(angle * 3.0 - seed * 1.7);
    float2 twist = float2(-dir.y, dir.x) * 0.3 * sin(angle * 4.0 + seed * 2.3);
    float radius = max(uColorA.w, 1e-6);
    float falloff = exp(-dot(d, d) / radius) * dist / sqrt(radius);
    float2 base = uTex0.Sample(uLinearClamp, i.uv).xy;
    return float4(base + (dir * petals + twist) * falloff * uParams0.y, 0.0, 1.0);
}

float4 PSCrown(VSOut i) : SV_TARGET {
    float aspectRatio = uColorB.w;
    float2 d = (i.uv - uPointA.xy) * float2(aspectRatio, 1.0);
    float radius = max(uColorA.w, 1e-6);
    float seed = uParams0.z;
    float3 ink = exp(-dot(d, d) / (radius * 0.45)) * uColorA.rgb;
    [unroll]
    for (int idx = 0; idx < 7; ++idx) {
        float index = (float)idx;
        float angle = seed + index * 0.8975979 + sin(seed * 3.0 + index * 1.9) * 0.35;
        float reach = sqrt(radius) * (0.75 + 0.45 * frac(sin(seed * 7.1 + index * 3.7) * 43.7));
        float drop = radius * (0.08 + 0.12 * frac(sin(seed * 2.9 + index * 5.3) * 31.9));
        float2 q = d - float2(cos(angle), sin(angle)) * reach;
        ink += exp(-dot(q, q) / max(drop, 1e-6)) * lerp(uColorA.rgb, uColorB.rgb, frac(index * 0.37 + 0.2));
    }
    float3 base = uTex0.Sample(uLinearClamp, i.uv).xyz;
    return float4(base + ink, 1.0);
}

float4 PSAdvection(VSOut i) : SV_TARGET {
    float2 vel = uTex0.Sample(uLinearClamp, i.uv).xy;
    float2 coord = i.uv - uParams0.x * vel * uTexelSize.xy;
    float4 src = uTex1.Sample(uLinearClamp, coord);
    return src / (1.0 + uParams0.y * uParams0.x);
}

float4 PSDivergence(VSOut i) : SV_TARGET {
    float L = uTex0.Sample(uLinearClamp, i.vL).x;
    float R = uTex0.Sample(uLinearClamp, i.vR).x;
    float T = uTex0.Sample(uLinearClamp, i.vT).y;
    float B = uTex0.Sample(uLinearClamp, i.vB).y;
    float2 C = uTex0.Sample(uLinearClamp, i.uv).xy;
    if (i.vL.x < 0.0) L = -C.x;
    if (i.vR.x > 1.0) R = -C.x;
    if (i.vT.y > 1.0) T = -C.y;
    if (i.vB.y < 0.0) B = -C.y;
    return float4(0.5 * (R - L + T - B), 0.0, 0.0, 1.0);
}

float4 PSCurl(VSOut i) : SV_TARGET {
    float L = uTex0.Sample(uLinearClamp, i.vL).y;
    float R = uTex0.Sample(uLinearClamp, i.vR).y;
    float T = uTex0.Sample(uLinearClamp, i.vT).x;
    float B = uTex0.Sample(uLinearClamp, i.vB).x;
    return float4(0.5 * (R - L - T + B), 0.0, 0.0, 1.0);
}

float4 PSVorticity(VSOut i) : SV_TARGET {
    float L = uTex1.Sample(uPointClamp, i.vL).x;
    float R = uTex1.Sample(uPointClamp, i.vR).x;
    float T = uTex1.Sample(uPointClamp, i.vT).x;
    float B = uTex1.Sample(uPointClamp, i.vB).x;
    float C = uTex1.Sample(uPointClamp, i.uv).x;
    float2 force = 0.5 * float2(abs(T) - abs(B), abs(R) - abs(L));
    force /= length(force) + 0.0001;
    force *= uParams0.y * C;
    force.y *= -1.0;
    float2 velocity = uTex0.Sample(uLinearClamp, i.uv).xy + force * uParams0.x;
    return float4(clamp(velocity, -1000.0, 1000.0), 0.0, 1.0);
}

float4 PSPressure(VSOut i) : SV_TARGET {
    float L = uTex1.Sample(uPointClamp, i.vL).x;
    float R = uTex1.Sample(uPointClamp, i.vR).x;
    float T = uTex1.Sample(uPointClamp, i.vT).x;
    float B = uTex1.Sample(uPointClamp, i.vB).x;
    float divergence = uTex0.Sample(uPointClamp, i.uv).x;
    return float4((L + R + B + T - divergence) * 0.25, 0.0, 0.0, 1.0);
}

float4 PSGradient(VSOut i) : SV_TARGET {
    float L = uTex0.Sample(uPointClamp, i.vL).x;
    float R = uTex0.Sample(uPointClamp, i.vR).x;
    float T = uTex0.Sample(uPointClamp, i.vT).x;
    float B = uTex0.Sample(uPointClamp, i.vB).x;
    float2 velocity = uTex1.Sample(uLinearClamp, i.uv).xy - float2(R - L, T - B);
    return float4(velocity, 0.0, 1.0);
}

float4 PSPrefilter(VSOut i) : SV_TARGET {
    float3 c = uTex0.Sample(uLinearClamp, i.uv).rgb;
    float br = max(c.r, max(c.g, c.b));
    float rq = clamp(br - uCurve.x, 0.0, uCurve.y);
    rq = uCurve.z * rq * rq;
    c *= max(rq, br - uCurve.w) / max(br, 0.0001);
    return float4(c, 0.0);
}

float4 PSBlur(VSOut i) : SV_TARGET {
    float4 sum = uTex0.Sample(uLinearClamp, i.vL)
               + uTex0.Sample(uLinearClamp, i.vR)
               + uTex0.Sample(uLinearClamp, i.vT)
               + uTex0.Sample(uLinearClamp, i.vB);
    return sum * 0.25 * uParams0.w;
}

float hash12(float2 p) {
    float3 q = frac(float3(p.xyx) * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return frac((q.x + q.y) * q.z);
}

float4 PSDisplay(VSOut i) : SV_TARGET {
    float3 c = uTex0.Sample(uLinearClamp, i.uv).rgb;
    float shading = uDisplay.x;
    float bloom = uDisplay.y;
    float light = uDisplay.z;

    if (shading > 0.0) {
        float dx = length(uTex0.Sample(uLinearClamp, i.vR).rgb) - length(uTex0.Sample(uLinearClamp, i.vL).rgb);
        float dy = length(uTex0.Sample(uLinearClamp, i.vT).rgb) - length(uTex0.Sample(uLinearClamp, i.vB).rgb);
        float3 n = normalize(float3(dx, dy, length(uTexelSize.xy)));
        c *= lerp(1.0, clamp(n.z + 0.7, 0.7, 1.0), shading);
    }
    if (bloom > 0.0) {
        c += max(uTex1.Sample(uLinearClamp, i.uv).rgb, 0.0) * bloom;
    }
    c = max(c, 0.0);
    float peak = max(c.r, max(c.g, c.b));
    float grain = (hash12(i.pos.xy) - 0.5) / 255.0 * smoothstep(0.0, 0.03, peak);

    float3 opaqueColor;
    float3 ink;
    float coverage;
    float3 bg = uBgColor.rgb;
    float3 paper = uColorA.rgb;
    if (light > 0.5) {
        float3 transmit = exp(-2.4 * c);
        // Resolve the dark ink as an alpha layer over an implicit white base.
        coverage = 1.0 - min(transmit.r, min(transmit.g, transmit.b));
        ink = clamp(transmit - (1.0 - coverage) + grain, 0.0, coverage);
        // Change only the unoccluded paper. Recoloring the transmitted ink
        // itself would make the effect disappear over a black background.
        opaqueColor = saturate(bg * transmit + grain + (paper - bg) * (1.0 - coverage));
    } else {
        opaqueColor = saturate(paper + c + grain);
        ink = saturate(c + grain);
        coverage = max(ink.r, max(ink.g, ink.b));
    }
    return lerp(float4(ink, coverage), float4(opaqueColor, 1.0), uBgColor.a);
}
