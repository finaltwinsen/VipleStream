// VipleStream: Bicubic (Catmull-Rom) YUV420 -> RGB pixel shader
//
// §REVIEW-1203 #19：來源 texel 大小改用貼圖真正的尺寸（由 d3d11va.cpp 的
// bindColorConversion 以 1／解碼貼圖寬高填進 lumaTexel），不再用 ddx/ddy(uv)。
// 後者是「每個目的像素」的 UV 變化，放大時剛好讓 Catmull-Rom 的小數部分恆為 0、
// 退化成一次雙線性，CAS 的鄰點間距也只剩一個目的像素。DXVA 的對齊 padding 只影響
// UV 範圍（UV 本來就以含 padding 的貼圖正規化，色度邊界由 chromaTexMax 夾住），
// 不影響 texel 大小。不用 GetDimensions：解碼池的 SRV 是 Texture2DArray 切片、
// shader 宣告的是 Texture2D，維度不符時 resinfo 的結果沒有保證。
// 行為與 d3d11_bicubic_blit_pixel.hlsl 一致（CAS 鄰點間距＝一個來源 texel）。
//
// §UPSCALE-AUTO（2026-12-02）：ENABLE_CAS=1 時在 YUV→RGB 之後加上與
// d3d11_bicubic_blit_pixel.hlsl 相同的 CAS 0.5 對比自適應銳化。檔位由
// 執行期量到的 GPU 成本選擇，不再依顯卡類型。

#ifndef ENABLE_CAS
#define ENABLE_CAS 0
#endif

Texture2D<min16float> luminancePlane : register(t0);
Texture2D<min16float2> chrominancePlane : register(t1);
SamplerState theSampler : register(s0);

struct ShaderInput
{
    float4 pos : SV_POSITION;
    float2 tex : TEXCOORD0;
};

cbuffer CSC_CONST_BUF : register(b0)
{
    min16float3x3 cscMatrix;
    min16float3 offsets;
    float2 chromaOffset;
    float2 chromaTexMax;
    float2 lumaTexel;       // 1／亮度貼圖寬高（含對齊 padding）；其他 YUV shader 不讀這一欄
    float2 lumaTexMax;      // 最後一個有效 texel 的中心：再過去就是 padding
};

// Catmull-Rom spline weights
float4 cubicWeights(float t) {
    float t2 = t * t;
    float t3 = t2 * t;
    return float4(
        -0.5*t3 + t2 - 0.5*t,
         1.5*t3 - 2.5*t2 + 1.0,
        -1.5*t3 + 2.0*t2 + 0.5*t,
         0.5*t3 - 0.5*t2
    );
}

// Bicubic sample: 4 bilinear taps combined with Catmull-Rom weights
// texelSize = 1.0 / actual_texture_resolution (lumaTexel from the constant buffer)
// texMax：每一個取樣點都要夾住，只夾 uv 的話右邊與下面的鄰點還是會讀到對齊用的 padding
float bicubicLuma(Texture2D<min16float> tex, SamplerState samp, float2 uv, float2 texelSize, float2 texMax) {
    float2 iTc = uv / texelSize - 0.5;
    float2 f = frac(iTc);
    float2 tc = (floor(iTc) + 0.5) * texelSize;

    float4 wx = cubicWeights(f.x);
    float4 wy = cubicWeights(f.y);

    float2 s0 = float2(wx.x + wx.y, wy.x + wy.y);
    float2 s1 = float2(wx.z + wx.w, wy.z + wy.w);
    float2 f0 = float2(wx.y, wy.y) / max(s0, 0.001);
    float2 f1 = float2(wx.w, wy.w) / max(s1, 0.001);

    float2 t0 = min(tc + (f0 - 1.0) * texelSize, texMax);
    float2 t1 = min(tc + (f1 + 1.0) * texelSize, texMax);

    return (float)tex.SampleLevel(samp, float2(t0.x, t0.y), 0) * s0.x * s0.y
         + (float)tex.SampleLevel(samp, float2(t1.x, t0.y), 0) * s1.x * s0.y
         + (float)tex.SampleLevel(samp, float2(t0.x, t1.y), 0) * s0.x * s1.y
         + (float)tex.SampleLevel(samp, float2(t1.x, t1.y), 0) * s1.x * s1.y;
}

float2 bicubicChroma(Texture2D<min16float2> tex, SamplerState samp, float2 uv, float2 texelSize, float2 texMax) {
    float2 iTc = uv / texelSize - 0.5;
    float2 f = frac(iTc);
    float2 tc = (floor(iTc) + 0.5) * texelSize;

    float4 wx = cubicWeights(f.x);
    float4 wy = cubicWeights(f.y);

    float2 s0 = float2(wx.x + wx.y, wy.x + wy.y);
    float2 s1 = float2(wx.z + wx.w, wy.z + wy.w);
    float2 f0 = float2(wx.y, wy.y) / max(s0, 0.001);
    float2 f1 = float2(wx.w, wy.w) / max(s1, 0.001);

    float2 t0 = min(tc + (f0 - 1.0) * texelSize, texMax);
    float2 t1 = min(tc + (f1 + 1.0) * texelSize, texMax);

    return (float2)tex.SampleLevel(samp, float2(t0.x, t0.y), 0) * s0.x * s0.y
         + (float2)tex.SampleLevel(samp, float2(t1.x, t0.y), 0) * s1.x * s0.y
         + (float2)tex.SampleLevel(samp, float2(t0.x, t1.y), 0) * s0.x * s1.y
         + (float2)tex.SampleLevel(samp, float2(t1.x, t1.y), 0) * s1.x * s1.y;
}

#if ENABLE_CAS
// 取樣一個完整的 YUV→RGB 顏色（CAS 需要 4 個鄰居）。
float3 sampleRGB(float2 uv, float2 chromaTexel)
{
    float y = bicubicLuma(luminancePlane, theSampler, uv, lumaTexel, lumaTexMax);
    float2 c = bicubicChroma(chrominancePlane, theSampler,
                             min(uv + chromaOffset, chromaTexMax),
                             chromaTexel, chromaTexMax);
    float3 v = float3(y, c) - (float3)offsets;
    return mul(v, (float3x3)cscMatrix);
}
#endif

min16float4 main(ShaderInput input) : SV_TARGET
{
    // 來源 texel 大小＝1／貼圖尺寸；YUV420 的色度平面是半解析度
    float2 lumaTexelSize = lumaTexel;
    float2 chromaTexelSize = lumaTexelSize * 2.0;

    float lumaY = bicubicLuma(luminancePlane, theSampler, input.tex, lumaTexelSize, lumaTexMax);
    float2 chromaUV = bicubicChroma(chrominancePlane, theSampler,
                                     min(input.tex + chromaOffset, chromaTexMax),
                                     chromaTexelSize, chromaTexMax);

    min16float3 yuv = min16float3(lumaY, chromaUV);
    yuv -= offsets;
    yuv = mul(yuv, cscMatrix);

#if ENABLE_CAS
    // CAS 在 RGB 空間做；重新取樣同一組 YUV 座標的鄰居，避免在 YUV 上
    // 銳化造成色度溢色。鄰點間距＝一個來源 texel（與 d3d11_bicubic_blit_pixel 相同）。
    float2 mov = lumaTexelSize;
    float2 uvN = input.tex + float2(0.0, -mov.y);
    float2 uvS = input.tex + float2(0.0,  mov.y);
    float2 uvL = input.tex + float2(-mov.x, 0.0);
    float2 uvR = input.tex + float2( mov.x, 0.0);

    float3 centerRGB = (float3)yuv;
    float3 n = sampleRGB(uvN, chromaTexelSize);
    float3 s = sampleRGB(uvS, chromaTexelSize);
    float3 l = sampleRGB(uvL, chromaTexelSize);
    float3 r = sampleRGB(uvR, chromaTexelSize);

    float3 mnCross = min(min(n, s), min(l, r));
    float3 mxCross = max(max(n, s), max(l, r));
    float3 amp = saturate(min(mnCross, 2.0 - mxCross) / max(mxCross, 0.001));
    const float sharpness = 0.5;
    float peak = -1.0 / lerp(8.0, 5.0, sharpness);
    float3 wt = amp * peak;
    float3 sharpened = (n * wt + s * wt + l * wt + r * wt + centerRGB)
                     / (1.0 + 4.0 * wt);
    return min16float4(saturate(sharpened), 1.0);
#else
    return min16float4(yuv, 1.0);
#endif
}
