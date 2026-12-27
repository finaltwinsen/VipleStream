/**
 * @file streaming/xr/xryuvdirect.h
 * @brief §VR-YUV-DIRECT（2026-12-20）：非分塊的 VR 影像直接從解碼出的 YUV 兩個平面畫，不經過 m_Full，也不分兩趟轉色。
 *
 * 只依賴 libplacebo（不依賴 Qt、OpenXR、FFmpeg），tests/xr_yuv_direct 在開發機上拿同一份 shader 和 pl_render_image 逐像素比對。
 *
 * 原本（libplacebo，upscaler＝Catmull-Rom）一張 4:2:0 影像要兩趟：色度直向放大寫進 16F 中間圖、再橫向放大＋讀亮度＋轉色。
 * 補幀那一批要先這樣畫一次 m_Full（RGBA8、整張），縮圖與合成再各讀一次。這裡改成：
 *   - 真幀（drawReal）：一趟，亮度取所在的那一格、色度 Catmull-Rom、libplacebo 自己的 decode_color＋color_map。
 *   - 縮圖（drawSmall）：亮度與色度在同樣的 16 個位置取平均再轉色，存的仍是 RGB（位移估計的門檻是照 RGB 亮度調的，不能換單位）。
 *   - 合成（drawSynth）：只畫補出來的那一半，在位移後的位置取亮度（雙線性，再補回被它吃掉的細節，見 kSynthDeblur）與色度（同一個 Catmull-Rom）。
 *     周圍都沒有位移的像素和真幀走同一支色度取樣——兩種畫面每隔一格交替，色度的濾波不一樣就會閃。緊貼著會動的區塊、自己選到 0 位移的
 *     那幾格在 quad 模式下也要改用每像素 9 次（權重相同，硬體內插精度讓硬邊最多差 3/255）。
 *
 * 色度的取樣次數：4x4 的 Catmull-Rom 借硬體雙線性是每像素 9 次（vs_chroma），這是預設。另有 vs_chromaq（--vr-yuv-direct quad，只留作對照）：
 * 4:2:0、色度靠左時，2x2 像素合起來只用到 4 欄 x 5 列色度，四個像素各讀一部分、再用 dFdxFine／dFdyFine 交換部分和。桌面 GPU 較快，
 * 但 12-20 在頭盔（Adreno）上比原本的兩趟還慢，不要改回預設。
 * 會動的地方每個像素的取樣位置不同，不能共用；先取十字 5 次，差得多（> kCornerGate）才補四個角。那裡和原本本來就不會逐值相同
 * （原本是對放大好的 RGB 再做一次雙線性，這裡直接在位移後的位置算一次，反而少一次模糊）。
 *
 * 不處理的輸入（whyNot 回傳原因）照原本的路走：10-bit、HDR、不是 4:2:0、色度不是靠左、平面排法不符、需要縮放或有裁切小數、底片顆粒等。
 */
#pragma once

#include <cmath>
#include <string>

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>

namespace xryuv {

// 十字五點與中心的差（取樣值，0～1；0.03 ≈ 8 個碼）超過這個就補取四個角。只用在會動的像素
constexpr float kCornerGate = 0.03f;

// 一張來源（單顯卡一張左右並排；一卡一眼每隻眼一張）
struct Src {
    const pl_frame* f = nullptr;
    pl_tex y = nullptr, c = nullptr;
    int w = 0, h = 0;                 // 影像（crop）的大小
    float org[2] = {};                // crop 的左上角（亮度像素，整數）
    float ysz[2] = {}, csz[2] = {}, csh[2] = {};
};

// nullptr＝可以直接畫，否則是原因。w、h＝這一張要 1:1 畫出去的大小
inline const char* whyNot(pl_gpu gpu, const pl_frame* f, int w, int h)
{
    if (f->num_planes != 2 || f->planes[0].texture == nullptr || f->planes[1].texture == nullptr) {
        return "not two planes";
    }
    if (f->acquire != nullptr || f->release != nullptr) {
        return "planes need acquire/release callbacks";
    }
    const pl_plane& py = f->planes[0];
    const pl_plane& pc = f->planes[1];
    if (py.components != 1 || py.component_mapping[0] != PL_CHANNEL_Y || pc.components != 2 ||
        pc.component_mapping[0] != PL_CHANNEL_CB || pc.component_mapping[1] != PL_CHANNEL_CR) {
        return "plane layout is not Y + CbCr";
    }
    if (py.flipped || pc.flipped || f->rotation != PL_ROTATION_0) {
        return "flipped or rotated";
    }
    if (f->repr.sys != PL_COLOR_SYSTEM_BT_601 && f->repr.sys != PL_COLOR_SYSTEM_BT_709 && f->repr.sys != PL_COLOR_SYSTEM_SMPTE_240M) {
        return "colour system is not BT.601/709";
    }
    const pl_tex ty = py.texture, tc = pc.texture;
    if (ty->params.format->type != PL_FMT_UNORM || tc->params.format->type != PL_FMT_UNORM ||
        ty->params.format->component_depth[0] != 8 || tc->params.format->component_depth[0] != 8 ||
        f->repr.bits.color_depth > 8 || f->repr.bits.sample_depth > 8 || f->repr.bits.bit_shift != 0) {
        return "not 8-bit";
    }
    if (pl_color_space_is_hdr(&f->color)) {
        return "HDR";
    }
    // 色域不同、或帶了亮度範圍時，pl_render_image 用它自己存著的 3D 對照表做色域／亮度對映；pl_shader_color_map 沒有那個狀態，
    // 會改用近似的算法（BT.601 色域實測最多差 22/255）。VR 的串流一律是 BT.709 色域，其他的照原路
    if (f->color.primaries != PL_COLOR_PRIM_BT_709 && f->color.primaries != PL_COLOR_PRIM_UNKNOWN) {
        return "primaries are not BT.709";
    }
    if (f->color.hdr.max_luma > 0.0f || f->color.hdr.min_luma > PL_COLOR_HDR_BLACK) {
        return "mastering luminance metadata";
    }
    if (!(ty->params.format->caps & PL_FMT_CAP_LINEAR) || !(tc->params.format->caps & PL_FMT_CAP_LINEAR) ||
        !ty->params.sampleable || !tc->params.sampleable) {
        return "planes are not linearly sampleable";
    }
    if (std::lround(static_cast<float>(ty->params.w) / static_cast<float>(tc->params.w)) != 2 ||
        std::lround(static_cast<float>(ty->params.h) / static_cast<float>(tc->params.h)) != 2) {
        return "not 4:2:0";
    }
    if (f->film_grain.type != PL_FILM_GRAIN_NONE || f->field != PL_FIELD_NONE || f->num_overlays != 0 || f->lut != nullptr ||
        f->icc != nullptr || f->profile.data != nullptr || f->repr.dovi != nullptr) {
        return "film grain, fields, overlays, LUT or ICC";
    }
    pl_rect2df c = f->crop;
    if (c.x0 == 0.0f && c.y0 == 0.0f && c.x1 == 0.0f && c.y1 == 0.0f) {
        c.x1 = static_cast<float>(ty->params.w);  // 沒給範圍＝整張貼圖（同 libplacebo）
        c.y1 = static_cast<float>(ty->params.h);
    }
    if (c.x0 != std::floor(c.x0) || c.y0 != std::floor(c.y0) || c.x0 < 0.0f || c.y0 < 0.0f ||
        c.x1 > static_cast<float>(ty->params.w) || c.y1 > static_cast<float>(ty->params.h) ||
        c.x1 - c.x0 != static_cast<float>(w) || c.y1 - c.y0 != static_cast<float>(h)) {
        return "not drawn 1:1";
    }
    // 以下是 vs_chromaq 的條件：GPU 的 quad 一定從偶數像素開始，影像與目標的左上角都是偶數才對得上色度格子
    if (f->planes[1].shift_x != -0.5f || f->planes[1].shift_y != 0.0f || f->planes[0].shift_x != 0.0f || f->planes[0].shift_y != 0.0f) {
        return "chroma is not left-sited";
    }
    if (std::fmod(c.x0, 2.0f) != 0.0f || std::fmod(c.y0, 2.0f) != 0.0f || (w & 1) != 0 || (h & 1) != 0) {
        return "odd crop or size";
    }
    if (!tc->params.format->gatherable || !gpu->glsl.vulkan || gpu->glsl.version < 450) {
        return "no textureGather or fine derivatives";
    }
    return nullptr;
}

// f 要先過 whyNot()
inline Src makeSrc(const pl_frame* f, int w, int h)
{
    Src s;
    s.f = f;
    s.y = f->planes[0].texture;
    s.c = f->planes[1].texture;
    s.w = w;
    s.h = h;
    s.org[0] = f->crop.x0;
    s.org[1] = f->crop.y0;
    s.ysz[0] = static_cast<float>(s.y->params.w);
    s.ysz[1] = static_cast<float>(s.y->params.h);
    s.csz[0] = static_cast<float>(s.c->params.w);
    s.csz[1] = static_cast<float>(s.c->params.h);
    s.csh[0] = f->planes[1].shift_x;  // 色度的取樣位置（亮度像素；靠左＝−0.5）
    s.csh[1] = f->planes[1].shift_y;
    return s;
}

// lp＝亮度平面的像素座標（像素中心是 .5）。取樣位置不夾範圍：影像邊緣照貼圖的 CLAMP，和 libplacebo 一樣。
// gate＜0＝一律完整的 4x4（9 次）
inline const char* const kChromaHeader = R"GLSL(
vec2 vs_chroma(vec2 lp, float gate) {
    vec2 sp = (lp - vs_csh) * 0.5;
    vec2 p1 = floor(sp - 0.5) + 0.5;
    vec2 f = sp - p1;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 t0 = (p1 - 1.0) / vs_csz;
    vec2 t3 = (p1 + 2.0) / vs_csz;
    vec2 tm = (p1 + w2 / w12) / vs_csz;
    vec2 m = textureLod(vs_uv, tm, 0.0).rg;
    vec2 l = textureLod(vs_uv, vec2(t0.x, tm.y), 0.0).rg;
    vec2 r = textureLod(vs_uv, vec2(t3.x, tm.y), 0.0).rg;
    vec2 t = textureLod(vs_uv, vec2(tm.x, t0.y), 0.0).rg;
    vec2 b = textureLod(vs_uv, vec2(tm.x, t3.y), 0.0).rg;
    vec2 d = max(max(abs(l - m), abs(r - m)), max(abs(t - m), abs(b - m)));
    if (max(d.x, d.y) <= gate) {
        return m + w0.x * (l - m) + w3.x * (r - m) + w0.y * (t - m) + w3.y * (b - m);
    }
    return w12.y * (w12.x * m + w0.x * l + w3.x * r)
         + w0.y * (w12.x * t + w0.x * textureLod(vs_uv, t0, 0.0).rg + w3.x * textureLod(vs_uv, vec2(t3.x, t0.y), 0.0).rg)
         + w3.y * (w12.x * b + w0.x * textureLod(vs_uv, vec2(t0.x, t3.y), 0.0).rg + w3.x * textureLod(vs_uv, t3, 0.0).rg);
}
)GLSL";

// 一個 quad 合力算四個像素的色度（見檔頭）。只能在整個 quad 都會執行到的地方呼叫，而且四個像素的 lp 要是相鄰的 2x2、左上角是偶數。
// (k, j)＝左上像素所在的色度 texel；用到的欄 k−1…k+2、列 j−2…j+2。色度靠左：偶數欄正好落在第 k 欄，奇數欄在 k 與 k+1 的正中間；
// 偶數列的相位 0.75（列 j−2…j+1）、奇數列 0.25（列 j−1…j+2）。下面的常數就是 Catmull-Rom 在這些相位的權重
inline const char* const kQuadHeader = R"GLSL(
vec2 vs_chromaq(vec2 lp) {
    vec2 ip = floor(lp);
    vec2 kj = floor(ip * 0.5);
    vec2 s = ip - 2.0 * kj;
    vec2 gp = (kj + vec2(2.0 * s.x, 2.0 * s.y - 1.0)) / vs_csz;
    vec4 gu = textureGather(vs_uv, gp, 0);
    vec4 gv = textureGather(vs_uv, gp, 1);
    float ci = s.x + 2.0 * s.y;
    vec2 last = textureLod(vs_uv, (kj + vec2(ci - 0.5, 2.5)) / vs_csz, 0.0).rg;
    vec2 wxe = s.x < 0.5 ? vec2(0.0, 1.0) : vec2(0.0);
    vec2 wxo = s.x < 0.5 ? vec2(-0.0625, 0.5625) : vec2(0.5625, -0.0625);
    vec2 wye = s.y < 0.5 ? vec2(-0.0234375, 0.2265625) : vec2(0.8671875, -0.0703125);
    vec2 wyo = s.y < 0.5 ? vec2(0.0, -0.0703125) : vec2(0.8671875, 0.2265625);
    float wle = (ci > 0.5 && ci < 1.5) ? -0.0234375 : 0.0;
    float wlo = (ci > 0.5 && ci < 2.5) ? -0.0234375 * 0.5625 : 0.0234375 * 0.0625;
    vec2 wm = s.x < 0.5 ? wxe : wxo;
    vec2 wo = s.x < 0.5 ? wxo : wxe;
    vec4 rm = vec4(dot(gu.wz, wm), dot(gv.wz, wm), dot(gu.xy, wm), dot(gv.xy, wm));
    vec4 ro = vec4(dot(gu.wz, wo), dot(gv.wz, wo), dot(gu.xy, wo), dot(gv.xy, wo));
    vec4 mine = vec4(wye.x * rm.xy + wye.y * rm.zw, wyo.x * rm.xy + wyo.y * rm.zw + (s.x < 0.5 ? wle : wlo) * last);
    vec4 send = vec4(wye.x * ro.xy + wye.y * ro.zw, wyo.x * ro.xy + wyo.y * ro.zw + (s.x < 0.5 ? wlo : wle) * last);
    vec4 dx = dFdxFine(send);
    mine += send + (s.x < 0.5 ? dx : -dx);
    vec2 keep = s.y < 0.5 ? mine.xy : mine.zw;
    vec2 give = s.y < 0.5 ? mine.zw : mine.xy;
    vec2 dy = dFdyFine(give);
    return keep + give + (s.y < 0.5 ? dy : -dy);
}
#define VS_CHROMA_STILL(lp) vs_chromaq(lp)
#define VS_QUAD 1
)GLSL";
inline const char* const kNoQuadHeader = R"GLSL(
#define VS_CHROMA_STILL(lp) vs_chroma(lp, -1.0)
#define VS_QUAD 0
)GLSL";

// vs_off＝目標像素座標 → 自己貼圖的亮度像素
inline const char* const kRealBody = R"GLSL(
vec2 lp = gl_FragCoord.xy + vs_off;
color = vec4(texelFetch(vs_y, ivec2(lp), 0).r, VS_CHROMA_STILL(lp), 1.0);
)GLSL";

// 1/8 縮圖：每格取來源 8x8 的平均（4x4 個點，各落在 2x2 的中間），色度在同樣的位置取。vs_psz＝左右並排整張的大小、
// vs_ssz＝整張縮圖的大小
inline const char* const kSmallBody = R"GLSL(
vec2 lp = gl_FragCoord.xy / vs_ssz * vs_psz + vs_off;
vec3 acc = vec3(0.0);
for (int j = 0; j < 4; j++) {
    for (int i = 0; i < 4; i++) {
        vec2 p = lp + vec2(float(i), float(j)) * 2.0 - 3.0;
        acc.x += textureLod(vs_y, p / vs_ysz, 0.0).r;
        acc.yz += textureLod(vs_uv, (p - vs_csh) * 0.5 / vs_csz, 0.0).rg;
    }
}
color = vec4(acc / 16.0, 1.0);
)GLSL";

// m_Flow → m_FlowU，順便在 .w 標出「這一格和周圍 5x5 格都沒有位移」。合成先用所在的那一格看標記，成立就不必選位移
//（選位移的四點離像素 0.75 格、像素離格子中心最多半格、雙線性再碰到下一格，所以最遠兩格）。
// .w 原本是來源：1＝區塊比對、2＝遊戲或主機的向量（kSynthMvSelect 用 > 1.5 判斷）。標記後是 0 與 3，內插之後仍在 1.5 的同一側。
// 這條路沒有注視點曲線（斜率是 1），位移本身不必換算
inline const char* const kFlowFlagBody = R"GLSL(
ivec2 ic = ivec2(gl_FragCoord.xy);
ivec2 mx = textureSize(vs_flow, 0) - 1;
vec4 f = texelFetch(vs_flow, ic, 0);
bool still = f.xy == vec2(0.0);
for (int n = 0; n < 25 && still; n++) {
    still = texelFetch(vs_flow, clamp(ic + ivec2(n % 5, n / 5) - 2, ivec2(0), mx), 0).xy == vec2(0.0);
}
color = vec4(f.xyz, f.w > 1.5 ? (still ? 3.0 : 2.0) : (still ? 0.0 : 1.0));
)GLSL";

// 合成的開頭：gl_FragCoord → 左右並排影像裡的位置。vs_top＝合成那一半從哪一列開始、vs_psz＝左右並排整張的大小
inline const char* const kSynthHead = R"GLSL(
vec2 px = gl_FragCoord.xy - vec2(0.0, vs_top);
vec2 uv = px / vs_psz;
vec2 smv = vec2(0.0);
vec2 cs = vec2(0.0);
bool quad = false;
{
    vec2 tsz = vs_psz;
    vec2 fpx = 0.75 / vec2(textureSize(vs_flow, 0));
#ifdef VS_MONO
    float fmin = fpx.x;
    float fmax = fmin + 1.0 - 2.0 * fpx.x;
#else
    float fmin = (uv.x < 0.5 ? 0.0 : 0.5) + fpx.x;
    float fmax = fmin + 0.5 - 2.0 * fpx.x;
#endif
)GLSL";
// 區塊比對與遊戲向量（m_FlowU）：後面接 xrvideo.cpp 的 kSynthMvSelect，和分塊、非分塊原本的合成共用同一份。
// 標記用 quad 左上那個像素所在的格子讀，四個像素讀到的一定相同，vs_chromaq 才能放在分支裡
inline const char* const kSynthSelectHead = R"GLSL(
#define VS_FLOW(q) textureLod(vs_flow, q, 0.0)
#define VS_TOENC(v) (v)
#define VS_K vs_k
    vec2 qo = floor(px * 0.5) * 2.0 + 0.5;
    float flag = texelFetch(vs_flow, ivec2(qo / vs_psz * vec2(textureSize(vs_flow, 0))), 0).w;
    if (flag < 0.5 || flag > 2.5) {
        quad = true;
        cs = VS_CHROMA_STILL(px + vs_off);
    } else {
)GLSL";
inline const char* const kSynthSelectTail = R"GLSL(
        smv = mv;
    }
}
)GLSL";
// 主機向量（RG16F、沒有深度、沒有標記）：選格照 kCombineFastBody。quad 那一支要整個 quad 一起算，所以先取好；
// 每像素 9 次的（預設）留到 kSynthTail、確定沒有位移才取——先取的話會動的像素要取兩次
inline const char* const kSynthFastSelect = R"GLSL(
#if VS_QUAD
    quad = true;
    cs = VS_CHROMA_STILL(px + vs_off);
#endif
    if (vs_k > 0.0) {
        vec2 mv = vec2(0.0);
        vec2 mvMax = vec2(0.0);
        float maxD2 = 0.0;
        for (int j = -1; j <= 1; j += 2) {
            for (int i = -1; i <= 1; i += 2) {
                vec2 fq = vec2(clamp(uv.x + float(i) * fpx.x, fmin, fmax), clamp(uv.y + float(j) * fpx.y, fpx.y, 1.0 - fpx.y));
                vec2 f = textureLod(vs_flow, fq, 0.0).xy;
                mv += f;
                float d2 = dot(f, f);
                if (d2 > maxD2) { maxD2 = d2; mvMax = f; }
            }
        }
        mv *= 0.25;
        bool edge = maxD2 > 0.0 && length(mvMax * tsz) > 1.5 * length(mv * tsz) + 1.0;
        if (edge) {
            vec2 sq = vec2(clamp(uv.x + vs_k * mvMax.x, fmin, fmax), clamp(uv.y + vs_k * mvMax.y, fpx.y, 1.0 - fpx.y));
            vec2 cq = vec2(clamp(uv.x, fmin, fmax), clamp(uv.y, fpx.y, 1.0 - fpx.y));
            vec2 ms = textureLod(vs_flow, sq, 0.0).xy;
            vec2 mc = textureLod(vs_flow, cq, 0.0).xy;
            bool onObj = dot(ms, ms) > 0.25 * maxD2 || dot(mc, mc) > 0.25 * maxD2;
            bool small = length(mvMax * tsz) <= 12.8;  // §VR-SYNTH-LINE
            mv = onObj ? (small ? mv : mvMax) : (small ? mc : vec2(0.0));
        }
#ifdef VS_MONO
        // §FLAT-OCCLUDE（2026-12-27）：上面的規則當「動得多的是前景」。第三人稱遊戲轉鏡頭時相反：背景整片在動，角色與介面不動。
        // 結果背景蓋掉角色的邊緣，另一側把角色的碎片拖進背景。背景在動的時候（vs_zedge，見 xrflat::backgroundMoves）：這一點不動就
        // 留著；往回取樣的那一點不動＝被擋住的背景，縮短到離開它為止。真實遊戲畫面離線比：角色邊緣的誤差少一半以上
        // 同一條規則有兩份（這裡、xrvideo.cpp 的 kCombineFastBody），要一起改
        float dl = length(mv * tsz);
        if (vs_zedge > 0.5 && dl > 6.0) {
            vec2 hq = vec2(clamp(uv.x, fmin, fmax), clamp(uv.y, fpx.y, 1.0 - fpx.y));
            float here = length(textureLod(vs_flow, hq, 0.0).xy * tsz);
            if (edge && here < 0.35 * dl) {
                mv = vec2(0.0);
            } else if (here > 0.6 * dl) {
                float t = 1.0;
                for (int n = 0; n < 4; n++) {
                    vec2 bq = uv + vs_k * t * mv;
                    bq = vec2(clamp(bq.x, fmin, fmax), clamp(bq.y, fpx.y, 1.0 - fpx.y));
                    if (length(textureLod(vs_flow, bq, 0.0).xy * tsz) >= 0.35 * dl) { break; }
                    t -= 0.25;
                }
                mv *= t;
            }
        }
#endif
        smv = mv;
    }
}
)GLSL";
// 位移封頂（輸出高的 1.1％）與夾在自己那一眼之內，照 kCombineBody。沒有位移＝亮度取所在的那一格，和真幀相同
inline const char* const kSynthTail = R"GLSL(
float yy;
vec2 lp;
if (smv == vec2(0.0)) {
    lp = px + vs_off;
    yy = texelFetch(vs_y, ivec2(lp), 0).r;
    if (!quad) { cs = vs_chroma(lp, -1.0); }
} else {
    vec2 dsp = vs_k * smv * vs_psz;
    float dlen = length(dsp);
#ifdef VS_MONO
    // §FLAT-SYNTH：平面捲動／快速平移比 VR 的剩餘位移大，整張寬時放寬到 4％ 高
    float dcap = 0.04 * vs_psz.y * max(1.0, 2.0 * vs_k);
#else
    float dcap = 0.011 * vs_psz.y * max(1.0, 2.0 * vs_k);
#endif
    if (dlen > dcap) { dsp *= dcap / dlen; }
#ifdef VS_MONO
    lp = clamp(px + dsp, vec2(0.5, 0.5), vec2(vs_psz.x - 0.5, vs_psz.y - 0.5)) + vs_off;
#else
    float ex = px.x < 0.5 * vs_psz.x ? 0.0 : 0.5 * vs_psz.x;
    lp = clamp(px + dsp, vec2(ex + 0.5, 0.5), vec2(ex + 0.5 * vs_psz.x - 0.5, vs_psz.y - 0.5)) + vs_off;
#endif
    yy = textureLod(vs_y, lp / vs_ysz, 0.0).r;
#if VS_DEBLUR
    // §VR-SYNTH-DEBLUR（2026-12-27）：小數座標的雙線性會吃掉細節（位移剛好半個像素時最多，整數時沒有），真的與補的交替顯示就是
    // 一張清楚、一張糊。照小數位置把少掉的加回去，只在會動的像素多取四個鄰點。實際串流畫面離線比（標準答案＝理想的小數位移）：
    // 清晰度 81% → 93%、誤差少一半；9 次取樣的 Catmull-Rom 誤差只再少一成。分塊那條是 xrvideo.cpp 的 kTilesSynthDeblur，係數相同
    {
        vec2 yp = lp / vs_ysz;
        vec2 pf = fract(lp - 0.5);
        float ph = 2.0 * dot(pf, 1.0 - pf);
        float ys = textureLodOffset(vs_y, yp, 0.0, ivec2(0, -1)).r + textureLodOffset(vs_y, yp, 0.0, ivec2(-1, 0)).r +
                   textureLodOffset(vs_y, yp, 0.0, ivec2(1, 0)).r + textureLodOffset(vs_y, yp, 0.0, ivec2(0, 1)).r;
        yy = clamp(yy + 0.15 * ph * (4.0 * yy - ys), 0.0, 1.0);
    }
#endif
    cs = vs_chroma(lp, vs_gate);
}
color = vec4(yy, cs, 1.0);
)GLSL";

struct Pass {
    pl_dispatch dp = nullptr;
    pl_tex target = nullptr;
    pl_color_space dst = {};  // 目標的色彩空間（swapchain）
    // false＝色度每像素 9 次（預設；硬體內插只有 8 bit 小數，硬邊最多差 3/255）。true＝2x2 像素共用部分和（--vr-yuv-direct quad，對照用）：
    // 桌面 GPU 較快，但 12-20 頭盔（Adreno）實測補幀批次 7.9～11 ms，比原本兩段轉色的 6.6 ms 還慢；每像素 9 次是 5.0～5.8 ms
    bool quad = false;
};

namespace detail {

    inline pl_shader_desc tex(const char* name, pl_tex t)
    {
        pl_shader_desc d = {};
        d.desc.name = name;
        d.desc.type = PL_DESC_SAMPLED_TEX;
        d.binding.object = t;
        d.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
        d.binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
        return d;
    }

    // 每一支都用到的變數（沒用到的 libplacebo 會留著宣告，驅動編譯時拿掉）
    struct Vars {
        pl_shader_var v[12] = {};
        int n = 0;
        void add(const pl_var& var, const float* data)
        {
            v[n].var = var;
            v[n].data = data;
            v[n].dynamic = true;
            n++;
        }
        void addSrc(const Src& s)
        {
            add(pl_var_vec2("vs_ysz"), s.ysz);
            add(pl_var_vec2("vs_csz"), s.csz);
            add(pl_var_vec2("vs_csh"), s.csh);
        }
    };

    // YCbCr（含範圍）→ RGB → swapchain 的色彩空間：和 pl_render_image、renderTiles 同一套 libplacebo 函式
    inline void toTarget(pl_shader sh, const pl_frame* f, const pl_color_space& target)
    {
        pl_color_repr repr = f->repr;
        repr.alpha = PL_ALPHA_NONE;
        pl_shader_decode_color(sh, &repr, nullptr);
        pl_color_space from = f->color, dst = target;
        pl_color_space_infer_map(&from, &dst);
        pl_shader_color_map(sh, nullptr, from, dst, nullptr, false);
    }

    inline const std::string& chromaHeader(bool quad)
    {
        static const std::string s_Header[2] = {std::string(kChromaHeader) + kNoQuadHeader, std::string(kChromaHeader) + kQuadHeader};
        return s_Header[quad ? 1 : 0];
    }

    // s＝有值時這一支輸出的是 YCbCr，後面接 toTarget
    inline const char* run(const Pass& p, const Src* s, const pl_custom_shader& cs, pl_rect2d rect)
    {
        pl_shader sh = pl_dispatch_begin(p.dp);
        if (!pl_shader_custom(sh, &cs)) {
            pl_dispatch_abort(p.dp, &sh);
            return "custom shader rejected";
        }
        if (s != nullptr) {
            toTarget(sh, s->f, p.dst);
        }
        pl_dispatch_params dpar = {};
        dpar.shader = &sh;
        dpar.target = p.target;
        dpar.rect = rect;
        return pl_dispatch_finish(p.dp, &dpar) ? nullptr : "dispatch failed";
    }

}  // namespace detail

// 以下回傳 nullptr＝畫好了，否則是失敗的原因。目標裡的起點（e * w、top）要是偶數，whyNot 已經保證 w、h 是偶數

// 把第 e 隻眼 1:1 畫進目標，從第 top 列起
inline const char* drawReal(const Pass& p, const Src& s, int e, int top)
{
    const int x0 = e * s.w;
    const float off[2] = {s.org[0] - static_cast<float>(x0), s.org[1] - static_cast<float>(top)};
    pl_shader_desc dd[2] = {detail::tex("vs_y", s.y), detail::tex("vs_uv", s.c)};
    detail::Vars v;
    v.addSrc(s);
    v.add(pl_var_vec2("vs_off"), off);
    pl_custom_shader cs = {};
    cs.description = "viple vr yuv direct";
    cs.header = detail::chromaHeader(p.quad).c_str();
    cs.body = kRealBody;
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd;
    cs.num_descriptors = 2;
    cs.variables = v.v;
    cs.num_variables = v.n;
    return detail::run(p, &s, cs, {x0, top, x0 + s.w, top + s.h});
}

// e／n＝第幾隻眼、一共幾張來源。縮圖左右各半；寬是奇數時中間那一欄算右眼的（位移估計也是用 uv.x < 0.5 分眼）
inline const char* drawSmall(const Pass& p, const Src& s, int e, int n)
{
    const int sw = p.target->params.w, sh = p.target->params.h;
    const float psz[2] = {static_cast<float>(s.w * n), static_cast<float>(s.h)};
    const float ssz[2] = {static_cast<float>(sw), static_cast<float>(sh)};
    const float off[2] = {s.org[0] - static_cast<float>(e * s.w), s.org[1]};
    pl_shader_desc dd[2] = {detail::tex("vs_y", s.y), detail::tex("vs_uv", s.c)};
    detail::Vars v;
    v.addSrc(s);
    v.add(pl_var_vec2("vs_off"), off);
    v.add(pl_var_vec2("vs_psz"), psz);
    v.add(pl_var_vec2("vs_ssz"), ssz);
    pl_custom_shader cs = {};
    cs.description = "viple vr synth downscale yuv";
    cs.body = kSmallBody;
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd;
    cs.num_descriptors = 2;
    cs.variables = v.v;
    cs.num_variables = v.n;
    return detail::run(p, &s, cs, n > 1 ? pl_rect2d {e * (sw / 2), 0, e > 0 ? sw : sw / 2, sh} : pl_rect2d {});
}

// p.target＝m_FlowU
inline const char* drawFlowFlags(const Pass& p, pl_tex flow)
{
    pl_shader_desc dd[1] = {detail::tex("vs_flow", flow)};
    pl_custom_shader cs = {};
    cs.description = "viple vr synth flow flags";
    cs.body = kFlowFlagBody;
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd;
    cs.num_descriptors = 1;
    return detail::run(p, nullptr, cs, pl_rect2d {});
}

struct Synth {
    pl_tex flow = nullptr;          // m_FlowU（drawFlowFlags 寫的），或 fast 時的主機向量
    bool fast = false;
    bool mono = false;              // §FLAT-SYNTH：整張寬是一張影像（不分左右眼）
    float k = 0.0f;                 // 往前推幾個串流週期
    float zedge = 0.0f;             // 1＝物體邊緣看深度（§VR-GAME-MV M-MV3）；mono 時：1＝背景整片在動（§FLAT-OCCLUDE）
    const char* mvSelect = nullptr;  // xrvideo.cpp 的 kSynthMvSelect
    bool deblur = true;             // §VR-SYNTH-DEBLUR；false 只給 A/B（--vr-sharpen blurry-synth）與測試
};

// 在目標的第 top 列起畫補出來的那一張（e／n 同 drawSmall）
inline const char* drawSynth(const Pass& p, const Src& s, int e, int n, int top, const Synth& y)
{
    const float psz[2] = {static_cast<float>(s.w * n), static_cast<float>(s.h)};
    const float off[2] = {s.org[0] - static_cast<float>(e * s.w), s.org[1]};
    const float ftop = static_cast<float>(top);
    pl_shader_desc dd[3] = {detail::tex("vs_y", s.y), detail::tex("vs_uv", s.c), detail::tex("vs_flow", y.flow)};
    detail::Vars v;
    v.addSrc(s);
    v.add(pl_var_vec2("vs_off"), off);
    v.add(pl_var_vec2("vs_psz"), psz);
    v.add(pl_var_float("vs_top"), &ftop);
    v.add(pl_var_float("vs_k"), &y.k);
    v.add(pl_var_float("vs_zedge"), &y.zedge);
    v.add(pl_var_float("vs_gate"), &kCornerGate);
    const std::string body = std::string(y.deblur ? "#define VS_DEBLUR 1\n" : "#define VS_DEBLUR 0\n") +
                             (y.mono ? "#define VS_MONO 1\n" : "") +
                             kSynthHead +
                             (y.fast ? std::string(kSynthFastSelect) : std::string(kSynthSelectHead) + y.mvSelect + kSynthSelectTail) + kSynthTail;
    pl_custom_shader cs = {};
    cs.description = "viple vr synth combine yuv";
    cs.header = detail::chromaHeader(p.quad).c_str();
    cs.body = body.c_str();
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd;
    cs.num_descriptors = 3;
    cs.variables = v.v;
    cs.num_variables = v.n;
    return detail::run(p, &s, cs, {e * s.w, top, (e + 1) * s.w, top + s.h});
}

// ── --vr-yuv-direct ab：同一場輪流走新舊兩條路，各邊的 GPU 時間分開記 ──
constexpr unsigned long long kAbPeriodUs = 20000000ull;

}  // namespace xryuv
