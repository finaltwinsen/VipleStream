#version 450
// VipleStream §J.3.e.2.i.3.c — fragment shader for VkFrucRenderer.
//
// Samples the imported AVVkFrame NV12 image via a combined image+sampler
// whose VkSamplerYcbcrConversion does the YCbCr→RGB conversion in driver
// (BT.709 narrow range, matches our DECODER_COLORSPACE = COLORSPACE_REC_709).
//
// §UPSCALE-2D（2026-12-02）：串流解析度 < swapchain 時依設定用
// Catmull-Rom（平衡）或 Catmull-Rom + CAS（品質）取代硬體雙線性；
// 等比或縮小維持原本的單次 texture()，不多花成本。
layout(location = 0) in  vec2 vUV;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D videoTex;

layout(push_constant) uniform PC {
    int srcW;
    int srcH;
    int upscaleMode;
    int _pad;
} pc;

vec3 sampleBilinear(vec2 uv) {
    return texture(videoTex, uv).rgb;
}

vec4 cubicWeights(float t) {
    float t2 = t * t;
    float t3 = t2 * t;
    return vec4(
        -0.5 * t3 + t2 - 0.5 * t,
         1.5 * t3 - 2.5 * t2 + 1.0,
        -1.5 * t3 + 2.0 * t2 + 0.5 * t,
         0.5 * t3 - 0.5 * t2);
}

vec3 catmullRom(vec2 uv, vec2 texel) {
    vec2 iTc = uv / texel - 0.5;
    vec2 f = fract(iTc);
    vec2 tc = (floor(iTc) + 0.5) * texel;

    vec4 wx = cubicWeights(f.x);
    vec4 wy = cubicWeights(f.y);

    vec2 s0 = vec2(wx.x + wx.y, wy.x + wy.y);
    vec2 s1 = vec2(wx.z + wx.w, wy.z + wy.w);
    vec2 f0 = vec2(wx.y, wy.y) / max(s0, vec2(0.001));
    vec2 f1 = vec2(wx.w, wy.w) / max(s1, vec2(0.001));

    vec2 t0 = tc + (f0 - vec2(1.0)) * texel;
    vec2 t1 = tc + (f1 + vec2(1.0)) * texel;

    vec3 outCol = sampleBilinear(vec2(t0.x, t0.y)) * s0.x * s0.y
                + sampleBilinear(vec2(t1.x, t0.y)) * s1.x * s0.y
                + sampleBilinear(vec2(t0.x, t1.y)) * s0.x * s1.y
                + sampleBilinear(vec2(t1.x, t1.y)) * s1.x * s1.y;
    return clamp(outCol, 0.0, 1.0);
}

// §VK2：5 次完整 catmullRom 是 20 次 texture()。負權重會讓 4-tap 的
// 取樣分數 > 1，硬體 bilinear 夾回後與單次 sampleBilinear 相同（合成圖
// 最大差 < 1e-14）。品質檔改發 5 次雙線性，像素與舊公式一致。
// 補幀 buffer 路徑的真 4×4 Catmull-Rom 在 app/shaders/vkfruc/upscale_rgba8.comp。
vec3 cas(vec2 uv, vec2 texel) {
    vec3 e = sampleBilinear(uv);
    vec3 n = sampleBilinear(uv + vec2(0.0, -texel.y));
    vec3 s = sampleBilinear(uv + vec2(0.0,  texel.y));
    vec3 l = sampleBilinear(uv + vec2(-texel.x, 0.0));
    vec3 r = sampleBilinear(uv + vec2( texel.x, 0.0));

    vec3 mn = min(min(n, s), min(l, min(r, e)));
    vec3 mx = max(max(n, s), max(l, max(r, e)));
    vec3 amp = clamp(min(mn, vec3(2.0) - mx) / max(mx, vec3(0.001)), 0.0, 1.0);
    float peak = -1.0 / mix(8.0, 5.0, 0.5);
    vec3 wt = amp * peak;
    vec3 res = (n * wt + s * wt + l * wt + r * wt + e) / (1.0 + 4.0 * wt);
    return clamp(res, 0.0, 1.0);
}

void main() {
    ivec2 sz = textureSize(videoTex, 0);
    vec2 texel = (pc.srcW > 0 && pc.srcH > 0)
        ? vec2(1.0 / float(pc.srcW), 1.0 / float(pc.srcH))
        : vec2(1.0 / float(sz.x), 1.0 / float(sz.y));
    vec2 duv = fwidth(vUV);
    bool upscaling = duv.x < texel.x * 0.999 || duv.y < texel.y * 0.999;

    vec3 col;
    if (pc.upscaleMode == 0 || !upscaling) {
        col = sampleBilinear(vUV);
    }
    else if (pc.upscaleMode == 1) {
        col = catmullRom(vUV, texel);
    }
    else {
        col = cas(vUV, texel);
    }
    outColor = vec4(col, 1.0);
}
