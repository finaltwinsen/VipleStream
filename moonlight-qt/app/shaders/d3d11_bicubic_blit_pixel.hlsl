// VipleStream §UPSCALE-2D（2026-12-02）：BGRA 全螢幕放大。
// 把原本 blitFRUCTexture 的單次雙線性取樣，換成 Catmull-Rom（4 個雙線性
// tap）＋可選的 AMD CAS 對比自適應銳化。只在來源比目標小時使用；等比或
// 縮小仍走原本的 d3d11_overlay_pixel.fxc。
//
// ENABLE_CAS 由 build-tools/compile_d3d11_shaders.ps1 以巨集提供：
//   0 = 只做 Catmull-Rom（平衡模式）
//   1 = Catmull-Rom + CAS 0.5（品質模式；避免文字振鈴採用中等強度）

#ifndef ENABLE_CAS
#define ENABLE_CAS 0
#endif

Texture2D<float4> srcTex : register(t0);
SamplerState linearSampler : register(s0);

struct PSInput
{
    float4 pos : SV_POSITION;
    float2 tex : TEXCOORD0;
};

// Catmull-Rom 權重
float4 cubicWeights(float t)
{
    float t2 = t * t;
    float t3 = t2 * t;
    return float4(
        -0.5 * t3 + t2 - 0.5 * t,
         1.5 * t3 - 2.5 * t2 + 1.0,
        -1.5 * t3 + 2.0 * t2 + 0.5 * t,
         0.5 * t3 - 0.5 * t2);
}

// 4 個雙線性 tap 組成的 Catmull-Rom 取樣（與 d3d11_yuv420_bicubic_pixel 相同做法）
float4 catmullRom(float2 uv, float2 texelSize)
{
    float2 iTc = uv / texelSize - 0.5;
    float2 f = frac(iTc);
    float2 tc = (floor(iTc) + 0.5) * texelSize;

    float4 wx = cubicWeights(f.x);
    float4 wy = cubicWeights(f.y);

    float2 s0 = float2(wx.x + wx.y, wy.x + wy.y);
    float2 s1 = float2(wx.z + wx.w, wy.z + wy.w);
    float2 f0 = float2(wx.y, wy.y) / max(s0, 0.001);
    float2 f1 = float2(wx.w, wy.w) / max(s1, 0.001);

    float2 t0 = tc + (f0 - 1.0) * texelSize;
    float2 t1 = tc + (f1 + 1.0) * texelSize;

    return srcTex.SampleLevel(linearSampler, float2(t0.x, t0.y), 0) * s0.x * s0.y
         + srcTex.SampleLevel(linearSampler, float2(t1.x, t0.y), 0) * s1.x * s0.y
         + srcTex.SampleLevel(linearSampler, float2(t0.x, t1.y), 0) * s0.x * s1.y
         + srcTex.SampleLevel(linearSampler, float2(t1.x, t1.y), 0) * s1.x * s1.y;
}

float4 main(PSInput input) : SV_TARGET
{
    float w, h;
    srcTex.GetDimensions(w, h);
    float2 texel = float2(1.0 / w, 1.0 / h);

    float4 center = catmullRom(input.tex, texel);

#if ENABLE_CAS
    // AMD FidelityFX CAS（MIT），對比自適應、低對比區才加強，避免文字邊緣
    // 出現白邊/黑邊。強度 0.5 是「有銳利感但不振鈴」的折衷。
    float4 n = catmullRom(input.tex + float2(0.0, -texel.y), texel);
    float4 s = catmullRom(input.tex + float2(0.0,  texel.y), texel);
    float4 l = catmullRom(input.tex + float2(-texel.x, 0.0), texel);
    float4 r = catmullRom(input.tex + float2( texel.x, 0.0), texel);

    float3 mnCross = min(min(n.rgb, s.rgb), min(l.rgb, r.rgb));
    float3 mxCross = max(max(n.rgb, s.rgb), max(l.rgb, r.rgb));
    float3 amp = saturate(min(mnCross, 2.0 - mxCross) / max(mxCross, 0.001));

    const float sharpness = 0.5;
    float peak = -1.0 / lerp(8.0, 5.0, sharpness);
    float3 wt = amp * peak;
    float3 sharpened = (n.rgb * wt + s.rgb * wt + l.rgb * wt + r.rgb * wt + center.rgb)
                     / (1.0 + 4.0 * wt);
    center.rgb = saturate(sharpened);
#endif

    return center;
}
