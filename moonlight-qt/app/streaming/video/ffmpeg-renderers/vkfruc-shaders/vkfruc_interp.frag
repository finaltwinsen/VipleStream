#version 450
// VipleStream §J.3.e.2.i.4.2 — fragment shader for interpRGB display path.
//
// Samples our planar fp32 RGB storage buffer (output of §J.3.e.2.h.c warp
// compute) and writes RGB to swapchain.  Buffer layout is 3 contiguous
// planes [R-plane, G-plane, B-plane] each W*H floats — same format that
// PlVkRenderer's §J.3.e.2.c shader emits and ME/Median/Warp consume.
//
// §UPSCALE-2D（2026-12-02）：串流解析度 < swapchain 時，依設定改用
// Catmull-Rom（平衡）或 Catmull-Rom + CAS（品質），取代原本的硬體雙線性。
// 等比或縮小仍走原本的雙線性，不多花成本。upscaleMode 由 push constant
// 傳入：0=關閉、1=平衡、2=品質。
layout(location = 0) in  vec2 vUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0, std430) readonly buffer InterpRGB {
    float rgb[];
};

layout(push_constant) uniform PC {
    int srcW;
    int srcH;
    int upscaleMode;
    int _pad;
} pc;

vec3 fetchRGB(int x, int y) {
    int xx = clamp(x, 0, pc.srcW - 1);
    int yy = clamp(y, 0, pc.srcH - 1);
    int planeSize = pc.srcW * pc.srcH;
    int idx = yy * pc.srcW + xx;
    return vec3(rgb[idx],
                rgb[idx + planeSize],
                rgb[idx + 2 * planeSize]);
}

// 4-tap bilinear（原路徑），也當作 Catmull-Rom 的內層取樣。
vec3 sampleBilinear(vec2 uv) {
    vec2 fp = uv * vec2(float(pc.srcW), float(pc.srcH)) - 0.5;
    int x0 = int(floor(fp.x));
    int y0 = int(floor(fp.y));
    vec2 f = fp - vec2(float(x0), float(y0));

    vec3 c00 = fetchRGB(x0,     y0);
    vec3 c10 = fetchRGB(x0 + 1, y0);
    vec3 c01 = fetchRGB(x0,     y0 + 1);
    vec3 c11 = fetchRGB(x0 + 1, y0 + 1);
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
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

// Catmull-Rom 以 4 個雙線性 tap 實作（與 d3d11_yuv420_bicubic_pixel 相同做法）。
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

// §VK2：5 次 catmullRom × 4 次軟體 bilinear = 80 次 fetchRGB（1660 Ti
// 實測 5.15 ms）。負權重讓 4-tap 塌成單次雙線性，所以這 5 次與
// sampleBilinear 像素相同。compute fast path 沒建起來時走這裡。
// 真 4×4 Catmull-Rom + CAS 在 vkfruc_upscale.comp。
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
    vec2 texel = vec2(1.0 / float(pc.srcW), 1.0 / float(pc.srcH));
    vec2 duv = fwidth(vUV);
    // 目標像素在來源上跨不到一個 texel → 正在放大（含視窗只放大單一軸）。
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
