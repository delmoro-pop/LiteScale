// ============================================================================
// shaders/litescale.hlsl — D3D11 HLSL Shader Model 5.0
// Port direto do LiteScale Studio (Zero Compute Shaders — ideal para iGPUs)
// ============================================================================

cbuffer LiteScaleParams : register(b0) {
    float2 gInputSize;      // Resolucao interna do frame capturado
    float2 gOutputSize;     // Resolucao nativa do monitor
    float4 gCropRect;       // UV crop (left, top, right, bottom) para remover barra de titulo
    float  gSharpness;      // RCAS-Lite [0.0 .. 1.0] (Padrao: 0.65)
    float  gAlpha;          // Fase temporal [0.0 .. 1.0] (0.5 para Frame Gen 2x)
    int    gAlgorithm;      // 0 = Bilinear, 1 = Lite-FSR 5-Tap, 2 = FSR1 12-Tap
    int    gSearchRadius;   // 1..3 blocos (Padrao: 2)
    int    gHudProtect;     // 0/1 Mascara de protecao de HUD estatico
    float3 _pad;
};

Texture2D    gTex0 : register(t0); // Frame principal / PrevLow
Texture2D    gTex1 : register(t1); // CurrLow
Texture2D    gTex2 : register(t2); // MotionTex (grade 1/8 res)
SamplerState gSampLinear : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float GetLuma(float3 c) {
    return dot(c, float3(0.299, 0.587, 0.114));
}

// Triangulo fullscreen sem vertex buffer (zero overhead de geometria)
VSOut VS_Fullscreen(uint vid : SV_VertexID) {
    VSOut o;
    float2 pos = float2((vid & 1) ? 3.0 : -1.0, (vid & 2) ? 3.0 : -1.0);
    o.pos = float4(pos, 0.0, 1.0);
    o.uv  = float2((pos.x + 1.0) * 0.5, 1.0 - (pos.y + 1.0) * 0.5);
    return o;
}

// Pass 0: Downsample + Crop da area cliente do jogo (remove moldura da janela)
float4 PS_CropDownsample(VSOut inp) : SV_Target {
    float2 uv = lerp(gCropRect.xy, gCropRect.zw, inp.uv);
    return float4(gTex0.Sample(gSampLinear, uv).rgb, 1.0);
}

float BlockSad(float2 uvCurr, float2 uvPrev, float2 stepUv) {
    float s = 0.0;
    s += abs(GetLuma(gTex1.Sample(gSampLinear, uvCurr + float2(-stepUv.x, -stepUv.y)).rgb) -
             GetLuma(gTex0.Sample(gSampLinear, uvPrev + float2(-stepUv.x, -stepUv.y)).rgb));
    s += abs(GetLuma(gTex1.Sample(gSampLinear, uvCurr + float2( stepUv.x, -stepUv.y)).rgb) -
             GetLuma(gTex0.Sample(gSampLinear, uvPrev + float2( stepUv.x, -stepUv.y)).rgb));
    s += abs(GetLuma(gTex1.Sample(gSampLinear, uvCurr + float2(-stepUv.x,  stepUv.y)).rgb) -
             GetLuma(gTex0.Sample(gSampLinear, uvPrev + float2(-stepUv.x,  stepUv.y)).rgb));
    s += abs(GetLuma(gTex1.Sample(gSampLinear, uvCurr + float2( stepUv.x,  stepUv.y)).rgb) -
             GetLuma(gTex0.Sample(gSampLinear, uvPrev + float2( stepUv.x,  stepUv.y)).rgb));
    s += abs(GetLuma(gTex1.Sample(gSampLinear, uvCurr).rgb) -
             GetLuma(gTex0.Sample(gSampLinear, uvPrev).rgb)) * 1.5;
    return s / 5.5;
}

// Pass 1: Estimativa de Movimento por Bloco SAD (grade 1/8 resolucao)
// Saida RGBA8: RG = vetor [-0.08..+0.08], B = confianca, A = mascara HUD
float4 PS_CoarseMotion(VSOut inp) : SV_Target {
    float2 invLow     = 1.0 / max(gInputSize, 1.0);
    float2 patchStep  = invLow * 2.5;
    float2 searchStep = invLow * 4.5;

    float zeroSad = BlockSad(inp.uv, inp.uv, patchStep);

    float c0 = GetLuma(gTex1.Sample(gSampLinear, inp.uv).rgb);
    float cx = GetLuma(gTex1.Sample(gSampLinear, inp.uv + float2(invLow.x * 2.0, 0.0)).rgb);
    float cy = GetLuma(gTex1.Sample(gSampLinear, inp.uv + float2(0.0, invLow.y * 2.0)).rgb);
    float localEdge = abs(cx - c0) + abs(cy - c0);
    float hudMask = smoothstep(0.025, 0.004, zeroSad) * smoothstep(0.03, 0.14, localEdge);

    float2 bestOffset = float2(0.0, 0.0);
    float  bestSad    = zeroSad;

    [loop]
    for (int dy = -3; dy <= 3; ++dy) {
        if (abs(dy) > gSearchRadius) continue;
        [loop]
        for (int dx = -3; dx <= 3; ++dx) {
            if (abs(dx) > gSearchRadius) continue;
            if (dx == 0 && dy == 0) continue;
            float2 off = float2((float)dx, (float)dy) * searchStep;
            float sad = BlockSad(inp.uv, clamp(inp.uv - off, 0.001, 0.999), patchStep)
                      + length(float2((float)dx, (float)dy)) * 0.003;
            if (sad < bestSad) {
                bestSad    = sad;
                bestOffset = off;
            }
        }
    }

    float maxRange = 0.08;
    float2 encodedMv = saturate(bestOffset / maxRange * 0.5 + 0.5);
    float confidence = saturate(1.0 - bestSad * 4.2);
    return float4(encodedMv, confidence, hudMask);
}

// Pass 2: Sintese Bidirecional em resolucao interna (economiza ate 70% de banda)
float4 PS_FrameSynth(VSOut inp) : SV_Target {
    float2 mInv = 1.0 / max(floor(gInputSize / 8.0), float2(24.0, 16.0));
    float4 mC = gTex2.Sample(gSampLinear, inp.uv);
    float4 mL = gTex2.Sample(gSampLinear, inp.uv - float2(mInv.x, 0.0));
    float4 mR = gTex2.Sample(gSampLinear, inp.uv + float2(mInv.x, 0.0));
    float4 mU = gTex2.Sample(gSampLinear, inp.uv - float2(0.0, mInv.y));
    float4 mD = gTex2.Sample(gSampLinear, inp.uv + float2(0.0, mInv.y));
    float4 m  = (mC * 2.0 + mL + mR + mU + mD) / 6.0;

    float2 mv      = (m.xy - 0.5) * 2.0 * 0.08;
    float  conf    = m.z;
    float  hudMask = gHudProtect ? max(mC.w, m.w) : 0.0;

    mv *= (1.0 - hudMask);

    float2 uvPrev = clamp(inp.uv - mv * gAlpha, 0.001, 0.999);
    float2 uvCurr = clamp(inp.uv + mv * (1.0 - gAlpha), 0.001, 0.999);

    float3 wPrev = gTex0.Sample(gSampLinear, uvPrev).rgb;
    float3 wCurr = gTex1.Sample(gSampLinear, uvCurr).rgb;
    float3 blend = lerp(gTex0.Sample(gSampLinear, inp.uv).rgb,
                        gTex1.Sample(gSampLinear, inp.uv).rgb, gAlpha);

    float disocc = saturate(1.0 - abs(GetLuma(wPrev) - GetLuma(wCurr)) * 3.0);
    float3 result = lerp(blend, lerp(wPrev, wCurr, gAlpha), conf * disocc);

    if (gHudProtect && hudMask > 0.45) {
        result = lerp(result, gTex1.Sample(gSampLinear, inp.uv).rgb, smoothstep(0.45, 0.85, hudMask));
    }
    return float4(result, 1.0);
}

// Pass 3: Upscaler Espacial (Bilinear | Lite-FSR 5-Tap | FSR1 12-Tap)
float3 LiteFsr5Tap(float2 uv, float2 invSize) {
    float2 texelPos = uv * gInputSize - 0.5;
    float2 base     = floor(texelPos);
    float2 f        = texelPos - base;
    float2 centerUv = (base + 0.5) * invSize;

    float3 c = gTex0.Sample(gSampLinear, centerUv).rgb;
    float3 n = gTex0.Sample(gSampLinear, centerUv + float2(0.0, -invSize.y)).rgb;
    float3 s = gTex0.Sample(gSampLinear, centerUv + float2(0.0,  invSize.y)).rgb;
    float3 w = gTex0.Sample(gSampLinear, centerUv + float2(-invSize.x, 0.0)).rgb;
    float3 e = gTex0.Sample(gSampLinear, centerUv + float2( invSize.x, 0.0)).rgb;

    float lc = GetLuma(c);
    float ln = GetLuma(n), ls = GetLuma(s), lw = GetLuma(w), le = GetLuma(e);

    float2 grad = float2(le - lw, ls - ln);
    float gradMag = length(grad);
    float contrast = max(max(abs(ln - lc), abs(ls - lc)), max(abs(lw - lc), abs(le - lc)));
    float2 dir = gradMag > 0.001 ? grad / gradMag : float2(0.0, 0.0);
    float edgeStrength = saturate(contrast * 3.5);

    float2 fSteep = saturate((f - 0.5) * lerp(1.0, 1.65, edgeStrength) + 0.5);
    float2 sampleUv = (base + 0.5 + (fSteep - 0.5) * 0.85) * invSize;

    float3 bi = gTex0.Sample(gSampLinear, uv).rgb;
    float3 dirSample = gTex0.Sample(gSampLinear, sampleUv).rgb;
    float3 avgCross = (n + s + w + e) * 0.25;
    float3 detail = (c - avgCross) * (0.35 * edgeStrength);

    float3 minCol = min(c, min(min(n, s), min(w, e)));
    float3 maxCol = max(c, max(max(n, s), max(w, e)));
    float3 res = lerp(bi, dirSample, 0.65 * edgeStrength + 0.25)
               + detail * (1.0 - abs(dot(f - 0.5, dir)) * 0.5);
    return clamp(res, minCol, maxCol);
}

float FsrTapWeight(float2 off, float2 dir, float2 scale) {
    float2 rot = float2(off.x * dir.x + off.y * dir.y, -off.x * dir.y + off.y * dir.x) * scale;
    float d2 = min(dot(rot, rot), 4.0);
    float w  = (25.0 / 16.0) * pow(0.4 * d2 - 1.0, 2.0) - (25.0 / 16.0 - 1.0);
    float win = pow(0.25 * d2 - 1.0, 2.0);
    return w * win;
}

float3 Fsr12TapEasu(float2 uv, float2 invSize) {
    float2 pp = uv * gInputSize - 0.5;
    float2 fp = floor(pp);
    float2 f  = pp - fp;
    float2 bu = (fp + 0.5) * invSize;

    float3 b  = gTex0.Sample(gSampLinear, bu + float2( 0.0, -1.0) * invSize).rgb;
    float3 c  = gTex0.Sample(gSampLinear, bu + float2( 1.0, -1.0) * invSize).rgb;
    float3 e  = gTex0.Sample(gSampLinear, bu + float2(-1.0,  0.0) * invSize).rgb;
    float3 f0 = gTex0.Sample(gSampLinear, bu).rgb;
    float3 g  = gTex0.Sample(gSampLinear, bu + float2( 1.0,  0.0) * invSize).rgb;
    float3 h  = gTex0.Sample(gSampLinear, bu + float2( 2.0,  0.0) * invSize).rgb;
    float3 i  = gTex0.Sample(gSampLinear, bu + float2(-1.0,  1.0) * invSize).rgb;
    float3 j  = gTex0.Sample(gSampLinear, bu + float2( 0.0,  1.0) * invSize).rgb;
    float3 k  = gTex0.Sample(gSampLinear, bu + float2( 1.0,  1.0) * invSize).rgb;
    float3 l  = gTex0.Sample(gSampLinear, bu + float2( 2.0,  1.0) * invSize).rgb;
    float3 n  = gTex0.Sample(gSampLinear, bu + float2( 0.0,  2.0) * invSize).rgb;
    float3 o  = gTex0.Sample(gSampLinear, bu + float2( 1.0,  2.0) * invSize).rgb;

    float2 grad = float2(
        (GetLuma(g) - GetLuma(e)) + (GetLuma(k) - GetLuma(i)) + (GetLuma(h) - GetLuma(f0)) + (GetLuma(l) - GetLuma(j)),
        (GetLuma(j) - GetLuma(b)) + (GetLuma(k) - GetLuma(c)) + (GetLuma(n) - GetLuma(f0)) + (GetLuma(o) - GetLuma(g))
    ) * 0.25;

    float len2 = dot(grad, grad);
    float2 dir = len2 > 1e-6 ? grad * rsqrt(len2) : float2(1.0, 0.0);
    float aniso = saturate(sqrt(len2) * 3.0);
    float2 scale = float2(1.0 + aniso * 0.65, 1.0 - aniso * 0.25);

    float3 acc = 0.0;
    float wSum = 0.0;
    #define ACC_TAP(col, ox, oy) { float tw = FsrTapWeight(float2(ox, oy) - f, dir, scale); acc += (col) * tw; wSum += tw; }
    ACC_TAP(b,  0.0, -1.0) ACC_TAP(c,  1.0, -1.0)
    ACC_TAP(e, -1.0,  0.0) ACC_TAP(f0, 0.0,  0.0) ACC_TAP(g, 1.0, 0.0) ACC_TAP(h, 2.0, 0.0)
    ACC_TAP(i, -1.0,  1.0) ACC_TAP(j,  0.0,  1.0) ACC_TAP(k, 1.0, 1.0) ACC_TAP(l, 2.0, 1.0)
    ACC_TAP(n,  0.0,  2.0) ACC_TAP(o,  1.0,  2.0)
    #undef ACC_TAP

    float3 min4 = min(min(f0, g), min(j, k));
    float3 max4 = max(max(f0, g), max(j, k));
    return clamp(acc / max(wSum, 0.0001), min4, max4);
}

float4 PS_Upscale(VSOut inp) : SV_Target {
    float2 invSize = 1.0 / max(gInputSize, 1.0);
    float3 col;
    if (gAlgorithm == 0) {
        col = gTex0.Sample(gSampLinear, inp.uv).rgb;
    } else if (gAlgorithm == 1) {
        col = LiteFsr5Tap(inp.uv, invSize);
    } else {
        col = Fsr12TapEasu(inp.uv, invSize);
    }
    return float4(col, 1.0);
}

// Pass 4: RCAS-Lite (Nitidez adaptativa sem haloing)
float4 PS_RcasLite(VSOut inp) : SV_Target {
    float3 e = gTex0.Sample(gSampLinear, inp.uv).rgb;
    if (gSharpness <= 0.001) return float4(e, 1.0);

    float2 inv = 1.0 / max(gOutputSize, 1.0);
    float3 b = gTex0.Sample(gSampLinear, inp.uv + float2(0.0, -inv.y)).rgb;
    float3 h = gTex0.Sample(gSampLinear, inp.uv + float2(0.0,  inv.y)).rgb;
    float3 d = gTex0.Sample(gSampLinear, inp.uv + float2(-inv.x, 0.0)).rgb;
    float3 f = gTex0.Sample(gSampLinear, inp.uv + float2( inv.x, 0.0)).rgb;

    float le = GetLuma(e), lb = GetLuma(b), lh = GetLuma(h), ld = GetLuma(d), lf = GetLuma(f);
    float minL = min(le, min(min(lb, lh), min(ld, lf)));
    float maxL = max(le, max(max(lb, lh), max(ld, lf)));

    float hitMin = minL / max(4.0 * maxL, 1e-5);
    float hitMax = (1.0 - maxL) / max(4.0 * minL - 4.0, -1e-5);
    float lobe   = max(-0.1875, min(max(hitMin, hitMax), 0.0)) * gSharpness;

    float3 sharp = (e + lobe * (b + h + d + f)) / (1.0 + 4.0 * lobe);
    float3 minRGB = min(e, min(min(b, h), min(d, f)));
    float3 maxRGB = max(e, max(max(b, h), max(d, f)));
    return float4(clamp(sharp, minRGB * 0.96, maxRGB * 1.04), 1.0);
}
