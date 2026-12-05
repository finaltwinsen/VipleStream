// §VR-FRUC-SRV：六支 compute 共用的 push constant 與注視點／扣旋轉函式。
// 布局必須跟 vr_fruc_mv_vk.cpp 的 pc_t 逐欄相同（112 bytes）。不要對這些 shader 加 glslc -O。
// HLSL 的 round() 是四捨五入到偶數，這裡用 roundEven。

layout(push_constant) uniform VrMvPc {
    uint src_w;
    uint src_h;
    uint roi_h;
    uint l2_w;
    uint l2_h;
    uint l3_w;
    uint l3_h;
    uint l4_w;
    uint l4_h;
    uint flags;     // bit0 fp16, bit1 have_prev, bit2 foveated, bit3 BGR
    uint d_src_w;
    uint d_src_h;
    uint d_dst_w;
    uint d_dst_h;
    uint pad0;
    uint pad1;
    vec4 fv;        // (a = 100/fovea, cxL, cxR, cyL)
    float cyR;
    float fu;
    float tan_w;
    float tan_h;
    vec4 wvec;      // (wx, wy, wz, 0) = 2 * (q_prev^-1 * q_cur).xyz
} pc;

float pc_anchor() {
    uint u = pc.src_w ^ pc.src_h ^ pc.roi_h ^ pc.l2_w ^ pc.l2_h ^ pc.l3_w ^ pc.l3_h;
    u ^= pc.l4_w ^ pc.l4_h ^ pc.flags ^ pc.d_src_w ^ pc.d_src_h ^ pc.d_dst_w ^ pc.d_dst_h ^ pc.pad0 ^ pc.pad1;
    u ^= floatBitsToUint(pc.fv.x) ^ floatBitsToUint(pc.fv.y) ^ floatBitsToUint(pc.fv.z) ^ floatBitsToUint(pc.fv.w);
    u ^= floatBitsToUint(pc.cyR) ^ floatBitsToUint(pc.fu) ^ floatBitsToUint(pc.tan_w) ^ floatBitsToUint(pc.tan_h);
    u ^= floatBitsToUint(pc.wvec.x) ^ floatBitsToUint(pc.wvec.y) ^ floatBitsToUint(pc.wvec.z) ^ floatBitsToUint(pc.wvec.w);
    return (u == 0xFFFFFFFFu) ? 1.0 : 0.0;
}

float rgb_to_luma(vec3 c) {
    if ((pc.flags & 8u) != 0u) {
        c = c.bgr;
    }
    if ((pc.flags & 1u) != 0u) {
        c = max(c, vec3(0.0));
        c = c / (vec3(1.0) + c);
        c = pow(c, vec3(1.0 / 2.2));
    }
    return dot(c, vec3(0.299, 0.587, 0.114));
}

void fovea_ray_and_slope(vec2 uv, out vec2 txy, out vec2 slope) {
    bool is_right = uv.x >= 0.5;
    float ex = (is_right ? (uv.x - 0.5) : uv.x) * 2.0;
    float cx = is_right ? pc.fv.z : pc.fv.y;
    float cy = is_right ? pc.cyR : pc.fv.w;
    float extx = (ex < cx) ? max(cx, 1e-4) : max(1.0 - cx, 1e-4);
    float exty = (uv.y < cy) ? max(cy, 1e-4) : max(1.0 - cy, 1e-4);
    float ux = (ex - cx) / extx;
    float uy = (uv.y - cy) / exty;

    if ((pc.flags & 4u) == 0u || pc.fv.x >= 0.9999) {
        txy = vec2(ux * extx * pc.tan_w, -uy * exty * pc.tan_h);
        slope = vec2(1.0, 1.0);
        return;
    }

    float fb = 1.0 - pc.fv.x;
    if (pc.fu > 0.0) {
        float ik2 = (1.0 - pc.fv.x * pc.fu) / max(1.0 - pc.fu, 1e-4);
        float fx = (abs(ux) <= pc.fu) ? pc.fv.x * abs(ux) : pc.fv.x * pc.fu + ik2 * (abs(ux) - pc.fu);
        float fy = (abs(uy) <= pc.fu) ? pc.fv.x * abs(uy) : pc.fv.x * pc.fu + ik2 * (abs(uy) - pc.fu);
        txy = vec2(((ux >= 0.0) ? fx : -fx) * extx * pc.tan_w, -((uy >= 0.0) ? fy : -fy) * exty * pc.tan_h);
        slope = vec2((abs(ux) <= pc.fu) ? pc.fv.x : ik2, (abs(uy) <= pc.fu) ? pc.fv.x : ik2);
    } else {
        txy = vec2((pc.fv.x * ux + fb * ux * ux * ux) * extx * pc.tan_w, -(pc.fv.x * uy + fb * uy * uy * uy) * exty * pc.tan_h);
        slope = vec2(pc.fv.x + 3.0 * fb * ux * ux, pc.fv.x + 3.0 * fb * uy * uy);
    }
    slope = max(slope, vec2(0.05, 0.05));
}

float fovea_inv1(float x, float c, float a, float u0) {
    float ext = (x < c) ? max(c, 1e-4) : max(1.0 - c, 1e-4);
    float t = (x - c) / ext;
    if (u0 > 0.0) {
        float at = abs(t);
        float t0 = a * u0;
        float k2 = (1.0 - t0) / max(1.0 - u0, 1e-4);
        float ae = (at <= t0) ? (at / max(a, 1e-4)) : (u0 + (at - t0) / max(k2, 1e-4));
        float sg = (t >= 0.0) ? 1.0 : -1.0;
        return c + sg * clamp(ae, 0.0, 1.0) * ext;
    }
    float b = 1.0 - a;
    if (abs(b) < 1e-5) return x;
    float p = a / b;
    float q = t / b;
    float d = sqrt(max(0.0, q * q * 0.25 + p * p * p / 27.0));
    float u = q * 0.5 + d;
    float v = q * 0.5 - d;
    float s_u = (u >= 0.0) ? 1.0 : -1.0;
    float s_v = (v >= 0.0) ? 1.0 : -1.0;
    float e = s_u * pow(abs(u), 1.0 / 3.0) + s_v * pow(abs(v), 1.0 / 3.0);
    e -= (b * e * e * e + a * e - t) / max(3.0 * b * e * e + a, 1e-5);
    return c + clamp(e, -1.0, 1.0) * ext;
}

vec2 fovea_unwarp_uv(vec2 po_uv) {
    if ((pc.flags & 4u) == 0u || pc.fv.x >= 0.9999) return po_uv;
    bool is_right = po_uv.x >= 0.5;
    float ex = (is_right ? (po_uv.x - 0.5) : po_uv.x) * 2.0;
    float cx = is_right ? pc.fv.z : pc.fv.y;
    float cy = is_right ? pc.cyR : pc.fv.w;
    float ix = fovea_inv1(ex, cx, pc.fv.x, pc.fu);
    float iy = fovea_inv1(po_uv.y, cy, pc.fv.x, pc.fu);
    return vec2((is_right ? 0.5 : 0.0) + 0.5 * ix, iy);
}

vec2 head_rot_px(vec2 uv, vec2 grid_sz, out vec2 out_slope) {
    vec2 txy;
    fovea_ray_and_slope(uv, txy, out_slope);
    float dtx = pc.wvec.y * (1.0 + txy.x * txy.x) + pc.wvec.z * txy.y - pc.wvec.x * txy.x * txy.y;
    float dty = -pc.wvec.x * (1.0 + txy.y * txy.y) - pc.wvec.z * txy.x + pc.wvec.y * txy.x * txy.y;
    return vec2(-0.5 * dtx / pc.tan_w, dty / pc.tan_h) / out_slope * grid_sz;
}

// §VR-SYNTH-EDGE：扣掉頭部轉動之後，這一格在上一張裡的位置（uv + g）落在這一眼的影像外面＝頭轉動時從邊緣轉進來的
// 那一條，上一張沒有這塊內容；比對只會對到被夾住的邊緣像素、得到假的位移。這種格子不估（同 vr_mv_cs.hlsl）。
bool head_rot_ref_outside(vec2 uv, vec2 g, vec2 px) {
    vec2 gm = min(abs(g), vec2(1.5)) * px;
    vec2 rp = uv + g * px;
    float e0 = (uv.x >= 0.5) ? 0.5 : 0.0;
    return rp.x < e0 + gm.x || rp.x > e0 + 0.5 - gm.x || rp.y < gm.y || rp.y > 1.0 - gm.y;
}

float cost_3x3(sampler2D prev_tex, float cur_patch[9], vec2 uv, vec2 off_px, vec2 px, float xmin, float xmax, float ymin, float ymax) {
    float c = 0.0;
    for (int j = -1; j <= 1; j++) {
        for (int i = -1; i <= 1; i++) {
            vec2 p = uv + (vec2(float(i), float(j)) * 1.5 + off_px) * px;
            p.x = clamp(p.x, xmin, xmax);
            p.y = clamp(p.y, ymin, ymax);
            c += abs(cur_patch[(j + 1) * 3 + (i + 1)] - textureLod(prev_tex, p, 0.0).r);
        }
    }
    return c;
}
