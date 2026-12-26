// VipleStream §VR-FRUC-SRV：VR server 協力動態向量計算著色器（D3D11 SM5.0）
// 輸出語意與 moonlight-qt xrvideo.cpp (kFlowBody / kExtFlowBody) 及 vr_mv_codec 完全一致：
// - 向量定義：mv = uv_prev - uv_cur（反向追蹤上一張位置 − 這一張位置），已扣除已知頭部旋轉 g
// - 座標單位：均勻（線性算圖）空間整張 SBS UV（左眼 x ∈ [0, 0.5)、右眼 x ∈ [0.5, 1.0]、y ∈ [0, 1.0]）
// - 量化輸出：int16 = clamp(round(uv_sbs * 4096.0), -32767, 32767)，±1 deadzone 歸零提升 LZ4 壓縮率

cbuffer VrMvCb : register(b0) {
    uint  src_w;
    uint  src_h;
    uint  roi_h;   // tiles 模式為 tile_h（僅上排全視野），非 tiles 為 src_h
    uint  l2_w;

    uint  l2_h;
    uint  l3_w;
    uint  l3_h;
    uint  l4_w;

    uint  l4_h;
    uint  flags;   // bit0: hdr_fp16, bit1: have_prev, bit2: foveated
    uint  pad0;
    uint  pad1;

    float4 fv;     // (a = 100/fovea, cxL, cxR, cyL)
    float  cyR;
    float  fu;     // inset u0 (0..0.9, 0 = 三次曲線)
    float  tan_w;  // 一眼水平視角 tan(|L|)+tan(|R|)
    float  tan_h;  // 一眼垂直視角 tan(|D|)+tan(|U|)

    float4 wvec;   // (wx, wy, wz, 0) = 2 * (q_prev^-1 * q_cur).xyz
    float4 eye_move[2];  // §VR-MV-PARALLAX：左、右眼從上一張到這一張移動了多少（公尺，上一張的頭部座標；全 0＝不知道）
};

SamplerState samp_linear : register(s0);

// Pass 1: src_tex -> L2 (W/4 x roi_h/4) 灰階亮度，嚴格左右眼隔離
Texture2D<float4>               src_tex  : register(t0);
RWTexture2D<float>              l2_uav   : register(u0);

// Pass 2: down2 (L2 -> L3 -> L4)
Texture2D<float>                down_src : register(t0);
RWTexture2D<float>              down_dst : register(u0);

// Pass 3: search L4 (1/16) -> raw L4 flow (x_px, y_px, c_zero, c_best)
Texture2D<float>                cur_l4   : register(t0);
Texture2D<float>                prev_l4  : register(t1);
RWTexture2D<float4>             flow_l4  : register(u0);

// Pass 4: refine L3 (1/8) -> refined L3 flow (x_px_L3, y_px_L3, c_zero, c_best)
Texture2D<float>                cur_l3   : register(t0);
Texture2D<float>                prev_l3  : register(t1);
Texture2D<float4>             coarse_l4: register(t2);
RWTexture2D<float4>             flow_l3  : register(u0);

// Pass 5: filter & pack on L4 grid -> packed int16 (vx | (vy << 16)) + stats[4]
Texture2D<float4>             fine_l3  : register(t0);
RWStructuredBuffer<uint>        out_mv   : register(u0);
// stats[0] = active_cells, stats[1] = low_conf_cells, stats[2] = sum_resid_q8, stats[3] = sum_speed_q8
RWStructuredBuffer<uint>        out_stat : register(u1);

float rgb_to_luma(float3 c) {
    if ((flags & 1u) != 0u) {
        // 線性 FP16 → tone-map 後轉 gamma 空間再取亮度，避免亮部過飽和影響 SAD
        c = max(c, 0.0f);
        c = c / (1.0f + c);
        c = pow(c, 1.0f / 2.2f);
    }
    return dot(c, float3(0.299f, 0.587f, 0.114f));
}

// 注視點壓縮座標 uv (整張 SBS 0..1) 對應視線方向 (tx, ty) 與當地斜率 slope
void fovea_ray_and_slope(float2 uv, out float2 txy, out float2 slope) {
    bool is_right = (uv.x >= 0.5f);
    float ex = (is_right ? (uv.x - 0.5f) : uv.x) * 2.0f;
    float cx = is_right ? fv.z : fv.y;
    float cy = is_right ? cyR : fv.w;
    float extx = (ex < cx) ? max(cx, 1e-4f) : max(1.0f - cx, 1e-4f);
    float exty = (uv.y < cy) ? max(cy, 1e-4f) : max(1.0f - cy, 1e-4f);
    float ux = (ex - cx) / extx;
    float uy = (uv.y - cy) / exty;

    if ((flags & 4u) == 0u || fv.x >= 0.9999f) {
        txy   = float2(ux * extx * tan_w, -uy * exty * tan_h);
        slope = float2(1.0f, 1.0f);
        return;
    }

    float fb = 1.0f - fv.x;
    if (fu > 0.0f) {
        float ik2 = (1.0f - fv.x * fu) / max(1.0f - fu, 1e-4f);
        float fx = (abs(ux) <= fu) ? fv.x * abs(ux) : fv.x * fu + ik2 * (abs(ux) - fu);
        float fy = (abs(uy) <= fu) ? fv.x * abs(uy) : fv.x * fu + ik2 * (abs(uy) - fu);
        txy = float2(
            ((ux >= 0.0f) ? fx : -fx) * extx * tan_w,
            -((uy >= 0.0f) ? fy : -fy) * exty * tan_h
        );
        slope = float2(
            (abs(ux) <= fu) ? fv.x : ik2,
            (abs(uy) <= fu) ? fv.x : ik2
        );
    } else {
        txy = float2(
            (fv.x * ux + fb * ux * ux * ux) * extx * tan_w,
            -(fv.x * uy + fb * uy * uy * uy) * exty * tan_h
        );
        slope = float2(
            fv.x + 3.0f * fb * ux * ux,
            fv.x + 3.0f * fb * uy * uy
        );
    }
    slope = max(slope, float2(0.05f, 0.05f));
}

// 均勻空間 (0..1) -> 壓縮空間 (0..1)，單軸反函數（對應 xrvideo.cpp vs_inv1s）
float fovea_inv1(float x, float c, float a, float u0) {
    float ext = (x < c) ? max(c, 1e-4f) : max(1.0f - c, 1e-4f);
    float t = (x - c) / ext;
    if (u0 > 0.0f) {
        float at = abs(t);
        float t0 = a * u0;
        float k2 = (1.0f - t0) / max(1.0f - u0, 1e-4f);
        float ae = (at <= t0) ? (at / max(a, 1e-4f)) : (u0 + (at - t0) / max(k2, 1e-4f));
        float sg = (t >= 0.0f) ? 1.0f : -1.0f;
        return c + sg * clamp(ae, 0.0f, 1.0f) * ext;
    }
    float b = 1.0f - a;
    if (abs(b) < 1e-5f) return x;
    float p = a / b;
    float q = t / b;
    float d = sqrt(max(0.0f, q * q * 0.25f + p * p * p / 27.0f));
    float u = q * 0.5f + d;
    float v = q * 0.5f - d;
    float s_u = (u >= 0.0f) ? 1.0f : -1.0f;
    float s_v = (v >= 0.0f) ? 1.0f : -1.0f;
    float e = s_u * pow(abs(u), 1.0f / 3.0f) + s_v * pow(abs(v), 1.0f / 3.0f);
    e -= (b * e * e * e + a * e - t) / max(3.0f * b * e * e + a, 1e-5f);
    return c + clamp(e, -1.0f, 1.0f) * ext;
}

float2 fovea_unwarp_uv(float2 po_uv) {
    if ((flags & 4u) == 0u || fv.x >= 0.9999f) return po_uv;
    bool is_right = (po_uv.x >= 0.5f);
    float ex = (is_right ? (po_uv.x - 0.5f) : po_uv.x) * 2.0f;
    float cx = is_right ? fv.z : fv.y;
    float cy = is_right ? cyR : fv.w;
    float ix = fovea_inv1(ex, cx, fv.x, fu);
    float iy = fovea_inv1(po_uv.y, cy, fv.x, fu);
    return float2((is_right ? 0.5f : 0.0f) + 0.5f * ix, iy);
}

// 計算該 UV 位置因頭部轉動造成的「壓縮空間像素位移」；out_ray＝上一張裡的視線方向。
// 照四元數精確地轉，不用小角度近似（同 vr_mv_est_core.h 的 viple_mv_head_rot）
float2 head_rot_ray_px(float2 uv, float2 grid_sz, out float2 out_slope, out float2 out_ray) {
    float2 txy;
    fovea_ray_and_slope(uv, txy, out_slope);
    float3 a = 0.5f * wvec.xyz;
    float aw = sqrt(1.0f - min(dot(a, a), 1.0f));
    float3 v = float3(txy, -1.0f);
    float3 t = 2.0f * cross(a, v);
    float3 r = v + aw * t + cross(a, t);
    out_ray = r.xy / max(-r.z, 0.1f);
    float2 d = out_ray - txy;
    return float2(0.5f * d.x / tan_w, -d.y / tan_h) / out_slope * grid_sz;
}

float2 head_rot_px(float2 uv, float2 grid_sz, out float2 out_slope) {
    float2 ray;
    return head_rot_ray_px(uv, grid_sz, out_slope, ray);
}

// §VR-SYNTH-EDGE：扣掉頭部轉動之後，這一格在上一張裡的位置（uv + g）落在這一眼的影像外面＝頭轉動時從邊緣轉進來的
// 那一條，上一張沒有這塊內容；比對只會對到被夾住的邊緣像素、得到假的位移（頭盔上是視野邊緣整條被拉歪）。這種格子不估。
// 邊界往內縮 min(|g|, 1.5) 格（3x3 稀疏區塊的半徑）；頭不動時 g = 0，邊緣的格子照舊可以估。與 xrvideo.cpp kFlowBody 相同。
bool head_rot_ref_outside(float2 uv, float2 g, float2 px) {
    float2 gm = min(abs(g), float2(1.5f, 1.5f)) * px;
    float2 rp = uv + g * px;
    float e0 = (uv.x >= 0.5f) ? 0.5f : 0.0f;
    return rp.x < e0 + gm.x || rp.x > e0 + 0.5f - gm.x || rp.y < gm.y || rp.y > 1.0f - gm.y;
}

float cost_3x3(Texture2D<float> prev_tex, float cur_patch[9], float2 uv, float2 off_px, float2 px, float xmin, float xmax, float ymin, float ymax) {
    float c = 0.0f;
    [unroll]
    for (int j = -1; j <= 1; j++) {
        [unroll]
        for (int i = -1; i <= 1; i++) {
            float2 p = uv + (float2((float)i, (float)j) * 1.5f + off_px) * px;
            p.x = clamp(p.x, xmin, xmax);
            p.y = clamp(p.y, ymin, ymax);
            c += abs(cur_patch[(j + 1) * 3 + (i + 1)] - prev_tex.SampleLevel(samp_linear, p, 0).r);
        }
    }
    return c;
}

// 這一格所屬眼睛的 L3 水平邊界，與 pass5 的 eye_l3_min／eye_l3_max 相同；左右眼不可互相取樣
void l3_eye_bounds(int x, out int xmin, out int xmax) {
    bool is_right = (x >= (int)(l3_w / 2u));
    xmin = is_right ? (int)(l3_w / 2u) : 0;
    xmax = is_right ? (int)(l3_w - 1u) : (int)(l3_w / 2u - 1u);
}

// 以 texel 中心直接讀 L3 亮度（細線候選格用），水平和垂直都夾在該眼內
float l3_cell_in_eye(int x, int y, int xmin, int xmax) {
    x = clamp(x, xmin, xmax);
    y = clamp(y, 0, (int)l3_h - 1);
    return cur_l3.Load(int3(x, y, 0));
}

float l3_cell(int x, int y) {
    int xmin, xmax;
    l3_eye_bounds(x, xmin, xmax);
    return l3_cell_in_eye(x, y, xmin, xmax);
}

float l3_hp(int x, int y) {
    int xmin, xmax;
    l3_eye_bounds(x, xmin, xmax);
    return l3_cell_in_eye(x, y, xmin, xmax) - 0.25f * (l3_cell_in_eye(x, y - 1, xmin, xmax) + l3_cell_in_eye(x, y + 1, xmin, xmax) + l3_cell_in_eye(x - 1, y, xmin, xmax) + l3_cell_in_eye(x + 1, y, xmin, xmax));
}

// 近乎水平（0～10 度）的亮細線：沿 ±2 格平均垂直方向的亮脊，背景紋理與雜訊被壓低
float line_ridge(int x, int y) {
    int xmin, xmax;
    l3_eye_bounds(x, xmin, xmax);
    float s = 0.0f;
    for (int i = -2; i <= 2; i++) {
        int xx = clamp(x + i, xmin, xmax);
        s += l3_cell_in_eye(xx, y, xmin, xmax) - 0.5f * (l3_cell_in_eye(xx, y - 1, xmin, xmax) + l3_cell_in_eye(xx, y + 1, xmin, xmax));
    }
    return s / 5.0f;
}

// 上下各 2 格的 |高通|；高通半徑 1 格，碰不到只有 1 格高的細線
float local_noise(int x, int y) {
    int xmin, xmax;
    l3_eye_bounds(x, xmin, xmax);
    float s = 0.0f;
    for (int dx = -2; dx <= 2; dx += 2) {
        int xx = clamp(x + dx, xmin, xmax);
        s += abs(l3_hp(xx, y - 2)) + abs(l3_hp(xx, y + 2));
    }
    return s * (1.0f / 6.0f);
}

bool line_candidate(int x, int y) {
    float r = line_ridge(x, y);
    if (!(r > 0.008f)) return false;
    float n = local_noise(x, y);
    return n <= 0.02f && r >= 2.0f * n;
}

// 以 hstep 為兩側取樣距的拋物線次像素細化
void parabola_refine(Texture2D<float> prev_tex, float cur_patch[9], float2 uv, float2 g, float2 px, float xmin, float xmax, float ymin, float ymax, inout float2 bd, float hstep) {
    float2 d = g + bd;
    float cxm = cost_3x3(prev_tex, cur_patch, uv, d + float2(-hstep, 0.0f), px, xmin, xmax, ymin, ymax);
    float cxp = cost_3x3(prev_tex, cur_patch, uv, d + float2( hstep, 0.0f), px, xmin, xmax, ymin, ymax);
    float cym = cost_3x3(prev_tex, cur_patch, uv, d + float2(0.0f, -hstep), px, xmin, xmax, ymin, ymax);
    float cyp = cost_3x3(prev_tex, cur_patch, uv, d + float2(0.0f,  hstep), px, xmin, xmax, ymin, ymax);
    float bc  = cost_3x3(prev_tex, cur_patch, uv, d, px, xmin, xmax, ymin, ymax);
    float denx = cxm - 2.0f * bc + cxp;
    float deny = cym - 2.0f * bc + cyp;
    if (denx > 1e-5f) bd.x += clamp(0.5f * (cxm - cxp) / denx, -0.5f, 0.5f) * hstep;
    if (deny > 1e-5f) bd.y += clamp(0.5f * (cym - cyp) / deny, -0.5f, 0.5f) * hstep;
}

[numthreads(16, 16, 1)]
void cs_luma_down4(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= l2_w || tid.y >= l2_h) return;
    bool is_right = (tid.x >= l2_w / 2u);
    float eye_w = (float)(src_w / 2u);
    float eye_x0 = is_right ? eye_w : 0.0f;
    float eye_x1 = eye_x0 + eye_w - 0.5f;
    float max_y = (float)roi_h - 0.5f;

    float bx = (float)tid.x * 4.0f;
    float by = (float)tid.y * 4.0f;
    float2 inv_src = float2(1.0f / (float)src_w, 1.0f / (float)src_h);

    float sum = 0.0f;
    float2 offs[4] = { float2(1.0f, 1.0f), float2(3.0f, 1.0f), float2(1.0f, 3.0f), float2(3.0f, 3.0f) };
    [unroll]
    for (int k = 0; k < 4; k++) {
        float sx = clamp(bx + offs[k].x, eye_x0 + 0.5f, eye_x1);
        float sy = clamp(by + offs[k].y, 0.5f, max_y);
        sum += rgb_to_luma(src_tex.SampleLevel(samp_linear, float2(sx, sy) * inv_src, 0).rgb);
    }
    l2_uav[tid.xy] = sum * 0.25f;
}

// 通用 2x2 降採樣（嚴格隔離左右眼）
cbuffer Down2Cb : register(b1) {
    uint d_src_w;
    uint d_src_h;
    uint d_dst_w;
    uint d_dst_h;
};

[numthreads(16, 16, 1)]
void cs_down2(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= d_dst_w || tid.y >= d_dst_h) return;
    uint half_src_w = d_src_w / 2u;
    bool is_right = (tid.x >= d_dst_w / 2u);
    uint min_x = is_right ? half_src_w : 0u;
    uint max_x = is_right ? (d_src_w - 1u) : (half_src_w - 1u);
    uint max_y = d_src_h - 1u;

    uint x0 = clamp(tid.x * 2u, min_x, max_x);
    uint x1 = clamp(tid.x * 2u + 1u, min_x, max_x);
    uint y0 = clamp(tid.y * 2u, 0u, max_y);
    uint y1 = clamp(tid.y * 2u + 1u, 0u, max_y);

    float s = down_src[uint2(x0, y0)] + down_src[uint2(x1, y0)]
            + down_src[uint2(x0, y1)] + down_src[uint2(x1, y1)];
    down_dst[tid.xy] = s * 0.25f;
}

[numthreads(16, 16, 1)]
void cs_search_l4(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= l4_w || tid.y >= l4_h) return;
    if ((flags & 2u) == 0u) {
        flow_l4[tid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float2 sz = float2((float)l4_w, (float)l4_h);
    float2 px = 1.0f / sz;
    float2 uv = (float2(tid.xy) + 0.5f) * px;
    bool is_right = (tid.x >= l4_w / 2u);
    float xmin = (is_right ? 0.5f : 0.0f) + 0.5f * px.x;
    float xmax = (is_right ? 1.0f : 0.5f) - 0.5f * px.x;
    float ymin = 0.5f * px.y;
    float ymax = 1.0f - 0.5f * px.y;

    float cur_patch[9];
    [unroll]
    for (int j = -1; j <= 1; j++) {
        [unroll]
        for (int i = -1; i <= 1; i++) {
            float2 p = uv + float2((float)i, (float)j) * 1.5f * px;
            p.x = clamp(p.x, xmin, xmax);
            p.y = clamp(p.y, ymin, ymax);
            cur_patch[(j + 1) * 3 + (i + 1)] = cur_l4.SampleLevel(samp_linear, p, 0).r;
        }
    }

    float2 slope;
    float2 g = head_rot_px(uv, sz, slope);

    float c_zero = cost_3x3(prev_l4, cur_patch, uv, g, px, xmin, xmax, ymin, ymax);
    float best = c_zero;
    float2 bd = float2(0.0f, 0.0f);

    // 靜止區早停：抑制無損圖上微弱雜訊，保留真正前景運動；§VR-SYNTH-EDGE：上一張沒有內容的邊緣格不估
    if (c_zero > 0.125f && !head_rot_ref_outside(uv, g, px)) {
        // HUD 保護：頭部明顯轉動時，若完全不動於螢幕位置(off=0)反而高度吻合 → 固定 HUD 歸零
        bool is_hud = false;
        if (dot(g, g) > 0.25f) {
            float c_still = cost_3x3(prev_l4, cur_patch, uv, float2(0.0f, 0.0f), px, xmin, xmax, ymin, ymax);
            if (c_still < 0.025f && c_still * 2.0f < c_zero) {
                is_hud = true;
            }
        }

        if (!is_hud) {
            // 第一段粗掃：步長 2、半徑 6 (±96 全圖像素)
            float2 cbest_d = float2(0.0f, 0.0f);
            float cbest = c_zero;
            for (int dy = -6; dy <= 6; dy += 2) {
                for (int dx = -6; dx <= 6; dx += 2) {
                    if (dx == 0 && dy == 0) continue;
                    float2 d = float2((float)dx, (float)dy);
                    float c = cost_3x3(prev_l4, cur_patch, uv, g + d, px, xmin, xmax, ymin, ymax) + 0.0038f * length(d);
                    if (c < cbest) {
                        cbest = c;
                        cbest_d = d;
                    }
                }
            }
            best = cbest;
            bd = cbest_d;

            // 第二段局部微調：圍繞粗掃勝出點 ±1 格，並對小移動半徑 ±3 全搜避免細球拍跳格漏網
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    float2 d = cbest_d + float2((float)dx, (float)dy);
                    float c = cost_3x3(prev_l4, cur_patch, uv, g + d, px, xmin, xmax, ymin, ymax) + 0.0038f * length(d);
                    if (c < best) {
                        best = c;
                        bd = d;
                    }
                }
            }
            for (int dy = -3; dy <= 3; dy++) {
                for (int dx = -3; dx <= 3; dx++) {
                    if (dx == 0 && dy == 0) continue;
                    float2 d = float2((float)dx, (float)dy);
                    float c = cost_3x3(prev_l4, cur_patch, uv, g + d, px, xmin, xmax, ymin, ymax) + 0.0038f * length(d);
                    if (c < best) {
                        best = c;
                        bd = d;
                    }
                }
            }

            if (c_zero - best > max(0.40f * c_zero + 0.08f, 0.08f)) {
                // 亞像素拋物線細化
                float cxm = cost_3x3(prev_l4, cur_patch, uv, g + bd + float2(-1.0f, 0.0f), px, xmin, xmax, ymin, ymax);
                float cxp = cost_3x3(prev_l4, cur_patch, uv, g + bd + float2( 1.0f, 0.0f), px, xmin, xmax, ymin, ymax);
                float cym = cost_3x3(prev_l4, cur_patch, uv, g + bd + float2( 0.0f,-1.0f), px, xmin, xmax, ymin, ymax);
                float cyp = cost_3x3(prev_l4, cur_patch, uv, g + bd + float2( 0.0f, 1.0f), px, xmin, xmax, ymin, ymax);
                float bc  = cost_3x3(prev_l4, cur_patch, uv, g + bd, px, xmin, xmax, ymin, ymax);
                float denx = cxm - 2.0f * bc + cxp;
                float deny = cym - 2.0f * bc + cyp;
                float2 sub = float2(0.0f, 0.0f);
                if (denx > 1e-5f) sub.x = clamp(0.5f * (cxm - cxp) / denx, -0.5f, 0.5f);
                if (deny > 1e-5f) sub.y = clamp(0.5f * (cym - cyp) / deny, -0.5f, 0.5f);
                bd += sub;
            } else {
                bd = float2(0.0f, 0.0f);
                best = c_zero;
            }
        }
    }

    flow_l4[tid.xy] = float4(bd.x, bd.y, c_zero, best);
}

// §VR-MV-PARALLAX：不到一格的位移。演算法、門檻與原因同 vr_mv_est_core.h 的 viple_mv_subcell，兩邊要一起改。
struct sums_t {
    float3 h;   // 梯度的平方與交叉項（xx, xy, yy）
    float2 r;   // 梯度 × 差
    float  rr;  // 差的平方（加權平均）
};

// 7×7（中間重）窗。a、b＝轉動往右、往下一格的變化。這一張的亮度與梯度每次直接讀：先存進暫存陣列反而慢一倍（GPU 的區域記憶體）
sums_t sub_window(int2 c, int xmin, int xmax, float2 g, float2 a, float2 b, float2 d) {
    sums_t s;
    s.h = float3(0.0f, 0.0f, 0.0f);
    s.r = float2(0.0f, 0.0f);
    s.rr = 0.0f;
    float sw = 0.0f;
    float2 lo = float2((float)xmin, 0.0f);
    float2 hi = float2((float)xmax, (float)(l3_h - 1u));
    float2 inv = 1.0f / float2((float)l3_w, (float)l3_h);
    [loop]
    for (uint k = 0u; k < 49u; k++) {
        int2 q = c + int2((int)(k % 7u) - 3, (int)(k / 7u) - 3);
        if (q.x < xmin || q.x > xmax || q.y < 0 || q.y >= (int)l3_h) continue;
        float2 o = float2((float)(k % 7u) - 3.0f, (float)(k / 7u) - 3.0f);
        float2 p = float2(c) + o + g + o.x * a + o.y * b + d;
        if (any(p < lo) || any(p > hi)) continue;  // 上一張沒拍到的地方不能比
        float wt = (4.0f - abs(o.x)) * (4.0f - abs(o.y));
        float r = cur_l3.Load(int3(q, 0)) - prev_l3.SampleLevel(samp_linear, (p + 0.5f) * inv, 0).r;
        float2 e = 0.5f * float2(l3_cell_in_eye(q.x + 1, q.y, xmin, xmax) - l3_cell_in_eye(q.x - 1, q.y, xmin, xmax),
                                 l3_cell_in_eye(q.x, q.y + 1, xmin, xmax) - l3_cell_in_eye(q.x, q.y - 1, xmin, xmax));
        s.h += wt * float3(e.x * e.x, e.x * e.y, e.y * e.y);
        s.r += wt * r * e;
        s.rr += wt * r * r;
        sw += wt;
    }
    s.rr = (sw >= 64.0f) ? s.rr / sw : 9.0f;
    return s;
}

// f＝(x, y, c_zero, c_best)
float4 subcell(int2 c, float2 uv, float2 sz, float4 f) {
    const float damp = 6e-4f;
    const float quiet = 1e-6f;
    bool is_right = (c.x >= (int)(l3_w / 2u));
    int xmin, xmax;
    l3_eye_bounds(c.x, xmin, xmax);
    float2 slope, sl, ray, rx;
    float2 g = head_rot_ray_px(uv, sz, slope, ray);
    if (head_rot_ref_outside(uv, g, 1.0f / sz)) return f;
    // 往另一邊取差，免得在兩眼的交界跨過去
    float sx = (c.x < xmax) ? 1.0f : -1.0f;
    float2 a = (head_rot_ray_px(uv + float2(sx, 0.0f) / sz, sz, sl, rx) - g) * sx;
    float2 b = head_rot_ray_px(uv + float2(0.0f, 1.0f) / sz, sz, sl, rx) - g;

    sums_t zero = sub_window(c, xmin, xmax, g, a, b, float2(0.0f, 0.0f));
    bool found = any(f.xy != 0.0f);
    if (!found && zero.rr <= quiet + 0.005f * (zero.h.x + zero.h.z) / 256.0f) {
        f.w = min(9.0f * 0.8f * sqrt(zero.rr), 9.0f);
        return f;
    }

    // 1. parallax：靜止的場景，只解 1／距離
    sums_t s = zero;
    float2 still = float2(0.0f, 0.0f);
    float still_rr = 9.0f;
    float3 m = eye_move[is_right ? 1 : 0].xyz;
    if (dot(m, m) > 1e-7f) {
        float2 jt = m.xy + ray * m.z;
        float2 j = float2(0.5f * jt.x / tan_w, -jt.y / tan_h) / slope * sz;
        float rho = 0.0f;
        still_rr = zero.rr;
        [loop]
        for (int n = 0; n < 3; n++) {
            float den = j.x * j.x * (s.h.x + 0.05f * damp) + 2.0f * j.x * j.y * s.h.y + j.y * j.y * (s.h.z + 0.05f * damp) + 1e-9f;
            rho = clamp(rho + dot(j, s.r) / den, 0.0f, 5.0f);
            float2 at = j * (rho / max(1.0f - rho * m.z, 0.2f));
            s = sub_window(c, xmin, xmax, g, a, b, at);
            if (!(s.rr < still_rr)) break;
            bool done = s.rr > 0.9f * still_rr;
            still_rr = s.rr;
            still = at;
            if (done) break;
        }
    }

    // 2. free：會動的東西。靜止場景說得夠準就不必算
    float2 v = still;
    float out_rr = still_rr;
    [branch]
    if (still_rr > 4e-6f) {
        s = zero;
        if (found) s = sub_window(c, xmin, xmax, g, a, b, f.xy);
        float free_rr = s.rr;
        float2 d = f.xy;
        float2 w = f.xy;
        [loop]
        for (int it = 0; it < 3; it++) {
            float edge = damp + 0.03f * (s.h.x + s.h.z);
            float ha = s.h.x + edge;
            float hc = s.h.z + edge;
            float det = ha * hc - s.h.y * s.h.y;
            d += float2(hc * s.r.x - s.h.y * s.r.y, ha * s.r.y - s.h.y * s.r.x) / det;
            if (!(dot(d - f.xy, d - f.xy) <= 9.0f)) break;
            s = sub_window(c, xmin, xmax, g, a, b, d);
            if (!(s.rr < free_rr)) break;
            bool done = s.rr > 0.9f * free_rr;
            free_rr = s.rr;
            w = d;
            if (done) break;
        }
        if (!found && !(free_rr < 0.81f * zero.rr)) {
            w = float2(0.0f, 0.0f);
            free_rr = zero.rr;
        }
        if (still_rr > 1.25f * free_rr + 4e-6f) {
            v = w;
            out_rr = free_rr;
        }
    }
    return float4(v, f.z, min(9.0f * 0.8f * sqrt(out_rr), 9.0f));
}

[numthreads(16, 16, 1)]
void cs_refine_l3(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= l3_w || tid.y >= l3_h) return;
    if ((flags & 2u) == 0u) {
        flow_l3[tid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float2 sz = float2((float)l3_w, (float)l3_h);
    float2 px = 1.0f / sz;
    float2 uv = (float2(tid.xy) + 0.5f) * px;
    bool is_right = (tid.x >= l3_w / 2u);
    float xmin = (is_right ? 0.5f : 0.0f) + 0.5f * px.x;
    float xmax = (is_right ? 1.0f : 0.5f) - 0.5f * px.x;
    float ymin = 0.5f * px.y;
    float ymax = 1.0f - 0.5f * px.y;

    float cur_patch[9];
    [unroll]
    for (int j = -1; j <= 1; j++) {
        [unroll]
        for (int i = -1; i <= 1; i++) {
            float2 p = uv + float2((float)i, (float)j) * 1.5f * px;
            p.x = clamp(p.x, xmin, xmax);
            p.y = clamp(p.y, ymin, ymax);
            cur_patch[(j + 1) * 3 + (i + 1)] = cur_l3.SampleLevel(samp_linear, p, 0).r;
        }
    }

    float2 slope;
    float2 g = head_rot_px(uv, sz, slope);

    // 雙線性取樣對應 L4 粗層位移（夾在各自單眼半寬內，避免跨越左右眼）
    float2 l4_px = 1.0f / float2((float)l4_w, (float)l4_h);
    float l4_xmin = (is_right ? 0.5f : 0.0f) + 0.5f * l4_px.x;
    float l4_xmax = (is_right ? 1.0f : 0.5f) - 0.5f * l4_px.x;
    float2 l4_uv = float2(clamp(uv.x, l4_xmin, l4_xmax), clamp(uv.y, 0.5f * l4_px.y, 1.0f - 0.5f * l4_px.y));
    float2 init = coarse_l4.SampleLevel(samp_linear, l4_uv, 0).xy * 2.0f;

    float c_zero = cost_3x3(prev_l3, cur_patch, uv, g, px, xmin, xmax, ymin, ymax);
    float best = c_zero;
    float2 bd = float2(0.0f, 0.0f);

    if (c_zero > 0.125f && !head_rot_ref_outside(uv, g, px)) {  // §VR-SYNTH-EDGE
        bool is_hud = false;
        if (dot(g, g) > 1.0f) {
            float c_still = cost_3x3(prev_l3, cur_patch, uv, float2(0.0f, 0.0f), px, xmin, xmax, ymin, ymax);
            if (c_still < 0.025f && c_still * 2.0f < c_zero) {
                is_hud = true;
            }
        }
        if (!is_hud) {
            int rad = (dot(init, init) > 0.01f) ? 2 : 3;
            if (!line_candidate((int)tid.x, (int)tid.y)) {
                for (int dy = -rad; dy <= rad; dy++) {
                    for (int dx = -rad; dx <= rad; dx++) {
                        float2 d = init + float2((float)dx, (float)dy);
                        float c = cost_3x3(prev_l3, cur_patch, uv, g + d, px, xmin, xmax, ymin, ymax) + 0.0038f * length(d);
                        if (c < best) {
                            best = c;
                            bd = d;
                        }
                    }
                }
                // 若粗層誤零但細層在 ±3 找不到，檢查是否 L3 上其實跟零不同
                if (c_zero - best > max(0.40f * c_zero + 0.08f, 0.08f)) {
                    parabola_refine(prev_l3, cur_patch, uv, g, px, xmin, xmax, ymin, ymax, bd, 1.0f);
                } else {
                    bd = float2(0.0f, 0.0f);
                    best = c_zero;
                }
            } else {
                // 細線候選格：原本的整格搜尋
                float2 bbase = float2(0.0f, 0.0f);
                float best_base = c_zero;
                for (int dy = -rad; dy <= rad; dy++) {
                    for (int dx = -rad; dx <= rad; dx++) {
                        float2 d = init + float2((float)dx, (float)dy);
                        float c = cost_3x3(prev_l3, cur_patch, uv, g + d, px, xmin, xmax, ymin, ymax) + 0.0038f * length(d);
                        if (c < best_base) {
                            best_base = c;
                            bbase = d;
                        }
                    }
                }
                if (c_zero - best_base > max(0.40f * c_zero + 0.08f, 0.08f)) {
                    parabola_refine(prev_l3, cur_patch, uv, g, px, xmin, xmax, ymin, ymax, bbase, 1.0f);
                } else {
                    bbase = float2(0.0f, 0.0f);
                    best_base = c_zero;
                }
                // 1/4 格網格：先 0.5 格掃 ±2 格，再在最佳點附近 ±0.25 格微調
                float2 bfine = float2(0.0f, 0.0f);
                float best_fine = c_zero;
                for (int j = -4; j <= 4; j++) {
                    for (int i = -4; i <= 4; i++) {
                        float2 d = init + float2(0.5f * (float)i, 0.5f * (float)j);
                        float c = cost_3x3(prev_l3, cur_patch, uv, g + d, px, xmin, xmax, ymin, ymax) + 0.0038f * length(d);
                        if (c < best_fine) {
                            best_fine = c;
                            bfine = d;
                        }
                    }
                }
                if (best_fine < c_zero) {
                    float2 bs = bfine;
                    for (int j = -1; j <= 1; j++) {
                        for (int i = -1; i <= 1; i++) {
                            if (i == 0 && j == 0) continue;
                            float2 d = bs + float2(0.25f * (float)i, 0.25f * (float)j);
                            float c = cost_3x3(prev_l3, cur_patch, uv, g + d, px, xmin, xmax, ymin, ymax) + 0.0038f * length(d);
                            if (c < best_fine) {
                                best_fine = c;
                                bfine = d;
                            }
                        }
                    }
                }
                if (c_zero - best_fine > max(0.40f * c_zero + 0.08f, 0.08f)) {
                    parabola_refine(prev_l3, cur_patch, uv, g, px, xmin, xmax, ymin, ymax, bfine, 0.25f);
                } else {
                    bfine = float2(0.0f, 0.0f);
                    best_fine = c_zero;
                }
                if (best_base <= best_fine + 1e-6f) {
                    bd = bbase;
                    best = best_base;
                } else {
                    bd = bfine;
                    best = best_fine;
                }
            }
        }
    }

    flow_l3[tid.xy] = subcell(int2(tid.xy), uv, sz, float4(bd.x, bd.y, c_zero, best));
}

[numthreads(16, 16, 1)]
void cs_filter_pack(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= l4_w || tid.y >= l4_h) return;
    uint idx = tid.y * l4_w + tid.x;

    if ((flags & 2u) == 0u) {
        out_mv[idx] = 0u;
        return;
    }

    // tid 視為「均勻空間」L4 網格座標。若非 tiles 且有 foveated，先把 po4 映回壓縮座標 enc_uv 再讀取 flow
    float2 po4 = (float2(tid.xy) + 0.5f) / float2((float)l4_w, (float)l4_h);
    float2 enc_uv = fovea_unwarp_uv(po4);
    bool is_right = (tid.x >= l4_w / 2u);
    uint eye_l3_min = is_right ? (l3_w / 2u) : 0u;
    uint eye_l3_max = is_right ? (l3_w - 1u) : (l3_w / 2u - 1u);
    uint eye_l4_min = is_right ? (l4_w / 2u) : 0u;
    uint eye_l4_max = is_right ? (l4_w - 1u) : (l4_w / 2u - 1u);

    float2 enc_l3_f = clamp(enc_uv * float2((float)l3_w, (float)l3_h) - 0.5f,
                            float2((float)eye_l3_min, 0.0f),
                            float2((float)eye_l3_max, (float)(l3_h - 1u)));
    uint l3_x0 = (uint)clamp((int)floor(enc_l3_f.x), (int)eye_l3_min, (int)(eye_l3_max - 1u));
    uint l3_y0 = (uint)clamp((int)floor(enc_l3_f.y), 0, (int)(l3_h - 2u));

    float2 sum_active = float2(0.0f, 0.0f);
    float2 max_v = float2(0.0f, 0.0f);
    float max_d2 = 0.0f;
    float min_best = 9.9f;
    int active_n = 0;

    [unroll]
    for (uint j = 0; j < 2u; j++) {
        [unroll]
        for (uint i = 0; i < 2u; i++) {
            float4 f = fine_l3[uint2(l3_x0 + i, l3_y0 + j)];
            float d2 = dot(f.xy, f.xy);
            if (d2 > 0.04f) {
                sum_active += f.xy;
                active_n++;
                if (d2 > max_d2) {
                    max_d2 = d2;
                    max_v = f.xy;
                }
            }
            min_best = min(min_best, f.w);
        }
    }

    float2 v_l3 = float2(0.0f, 0.0f);
    if (active_n >= 2) {
        v_l3 = sum_active / (float)active_n;
    } else if (active_n == 1 && max_d2 > 0.5f) {
        // 小物件（例如細球拍或飛近桌球佔 1 個 L3 格且 >0.7 L3 px）：保留以避免被 2x2 平均淹沒
        v_l3 = max_v;
    }

    uint c4_x = (uint)clamp((int)round(enc_uv.x * (float)l4_w - 0.5f), (int)eye_l4_min, (int)eye_l4_max);
    uint c4_y = (uint)clamp((int)round(enc_uv.y * (float)l4_h - 0.5f), 0, (int)(l4_h - 1u));

    if (dot(v_l3, v_l3) <= 0.04f) {
        float2 nb_sum = float2(0.0f, 0.0f);
        int nb_act = 0;
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                if (dx == 0 && dy == 0) continue;
                int nx = clamp((int)c4_x + dx, (int)eye_l4_min, (int)eye_l4_max);
                int ny = clamp((int)c4_y + dy, 0, (int)l4_h - 1);
                float2 c = coarse_l4[uint2(nx, ny)].xy * 2.0f;
                if (dot(c, c) > 0.25f) {
                    nb_sum += c;
                    nb_act++;
                }
            }
        }
        if (nb_act >= 4) {
            v_l3 = nb_sum / (float)nb_act;
        }
    } else if (active_n == 1 && max_d2 < 1.2f) {
        int nb_act = 0;
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                if (dx == 0 && dy == 0) continue;
                int nx = clamp((int)c4_x + dx, (int)eye_l4_min, (int)eye_l4_max);
                int ny = clamp((int)c4_y + dy, 0, (int)l4_h - 1);
                float2 c = coarse_l4[uint2(nx, ny)].xy;
                if (dot(c, c) > 0.04f) nb_act++;
            }
        }
        if (nb_act == 0) {
            v_l3 = float2(0.0f, 0.0f);
        }
    }

    // 換算到均勻空間整張 SBS UV（壓縮位置 enc_uv -> 均勻位移：uv_delta = r_compressed_uv * slope）
    float2 sz3 = float2((float)l3_w, (float)l3_h);
    float2 txy, slope;
    fovea_ray_and_slope(enc_uv, txy, slope);

    float2 uv_sbs = (v_l3 / sz3) * slope;
    // 夾限 |r| <= 0.25 SBS UV（與 kExtFlowBody 相同防錯安全網）
    if (!(dot(uv_sbs, uv_sbs) <= 0.0625f)) {
        uv_sbs = float2(0.0f, 0.0f);
    }

    int qx = clamp((int)round(uv_sbs.x * 4096.0f), -32767, 32767);
    int qy = clamp((int)round(uv_sbs.y * 4096.0f), -32767, 32767);
    if (abs(qx) <= 1) qx = 0;
    if (abs(qy) <= 1) qy = 0;

    uint packed = (uint)(qx & 0xFFFF) | ((uint)(qy & 0xFFFF) << 16);
    out_mv[idx] = packed;

    if (qx != 0 || qy != 0) {
        InterlockedAdd(out_stat[0], 1u);
        float resid_norm = clamp(min_best / 9.0f, 0.0f, 1.0f);
        if (resid_norm > 0.10f) {
            InterlockedAdd(out_stat[1], 1u);
        }
        InterlockedAdd(out_stat[2], (uint)round(resid_norm * 256.0f));
        float spd_l4 = length(v_l3) * 0.5f;
        InterlockedAdd(out_stat[3], (uint)round(clamp(spd_l4, 0.0f, 32.0f) * 256.0f));
    }
}

// Pass 5 (1/8 細網格主輸出): L3 細化結果直接過濾孤立雜訊並打包，無需合併回 L4
[numthreads(16, 16, 1)]
void cs_filter_pack_l3(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= l3_w || tid.y >= l3_h) return;
    uint idx = tid.y * l3_w + tid.x;
    if ((flags & 2u) == 0u) {
        out_mv[idx] = 0u;
        return;
    }

    float2 po3 = (float2(tid.xy) + 0.5f) / float2((float)l3_w, (float)l3_h);
    float2 enc_uv = fovea_unwarp_uv(po3);
    bool is_right = (tid.x >= l3_w / 2u);
    uint eye_l3_min = is_right ? (l3_w / 2u) : 0u;
    uint eye_l3_max = is_right ? (l3_w - 1u) : (l3_w / 2u - 1u);
    uint gx = (uint)clamp((int)round(enc_uv.x * (float)l3_w - 0.5f), (int)eye_l3_min, (int)eye_l3_max);
    uint gy = (uint)clamp((int)round(enc_uv.y * (float)l3_h - 0.5f), 0, (int)(l3_h - 1u));

    float4 f = fine_l3[uint2(gx, gy)];
    float2 v_l3 = f.xy;
    // 單獨一格跟周圍都不一樣、但差得不大＝算錯的，改用周圍的（3×3 的向量中位數；周圍沒動就是 0）。
    // 差超過 1.5 格的留著：球就是那樣的一格。同 vr_mv_est_core.h 的 viple_mv_pack3
    float2 nb[9];
    uint alike = 0u;
    [unroll]
    for (uint k = 0u; k < 9u; k++) {
        int nx = clamp((int)gx + (int)(k % 3u) - 1, (int)eye_l3_min, (int)eye_l3_max);
        int ny = clamp((int)gy + (int)(k / 3u) - 1, 0, (int)l3_h - 1);
        nb[k] = fine_l3[uint2(nx, ny)].xy;
        float2 e = nb[k] - f.xy;
        if (k != 4u && dot(e, e) <= 0.04f + 0.02f * dot(f.xy, f.xy)) alike++;
    }
    [branch]
    if (alike < 2u) {
        float2 mid = f.xy;
        float mid_sum = 1e9f;
        [unroll]
        for (uint a = 0u; a < 9u; a++) {
            float sum = 0.0f;
            [unroll]
            for (uint b = 0u; b < 9u; b++) sum += length(nb[a] - nb[b]);
            if (sum < mid_sum) {
                mid_sum = sum;
                mid = nb[a];
            }
        }
        if (dot(mid - f.xy, mid - f.xy) < 2.25f) v_l3 = mid;
    }

    float2 sz3 = float2((float)l3_w, (float)l3_h);
    float2 txy, slope;
    fovea_ray_and_slope(enc_uv, txy, slope);
    float2 uv_sbs = (v_l3 / sz3) * slope;
    if (!(dot(uv_sbs, uv_sbs) <= 0.0625f)) {
        uv_sbs = float2(0.0f, 0.0f);
    }

    int qx = clamp((int)round(uv_sbs.x * 4096.0f), -32767, 32767);
    int qy = clamp((int)round(uv_sbs.y * 4096.0f), -32767, 32767);
    if (abs(qx) <= 1) qx = 0;
    if (abs(qy) <= 1) qy = 0;
    out_mv[idx] = (uint)(qx & 0xFFFF) | ((uint)(qy & 0xFFFF) << 16);

    if (qx != 0 || qy != 0) {
        InterlockedAdd(out_stat[0], 1u);
        float resid_norm = clamp(f.w / 9.0f, 0.0f, 1.0f);
        if (resid_norm > 0.10f) {
            InterlockedAdd(out_stat[1], 1u);
        }
        InterlockedAdd(out_stat[2], (uint)round(resid_norm * 256.0f));
        InterlockedAdd(out_stat[3], (uint)round(clamp(length(v_l3) * 0.5f, 0.0f, 32.0f) * 256.0f));
    }
}
