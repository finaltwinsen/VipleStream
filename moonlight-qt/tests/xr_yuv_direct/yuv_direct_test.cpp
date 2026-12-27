// §VR-YUV-DIRECT：非分塊 VR 影像直接從 YUV 畫（streaming/xr/xryuvdirect.h）和原本那條路（pl_render_image → m_Full → 縮圖／合成）
// 逐像素比對。跑的是正式的 shader：新的直接用那個 header，舊的從 xrvideo.cpp 把 R"GLSL( … )GLSL" 抽出來。
// 需要一張有 Vulkan 的顯示卡（不開視窗、不連網）。建置與執行：tests/xr_yuv_direct/build.sh；加 --bench 另外印兩條路的 GPU 時間。
#include "streaming/xr/xryuvdirect.h"
#include "streaming/xr/xrflatsynth.h"  // §FLAT-SYNTH：half 轉換（mono 測試的向量貼圖）

#include <libplacebo/log.h>
#include <libplacebo/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

static int g_Fail = 0;
static void check(bool ok, const std::string& what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    g_Fail += ok ? 0 : 1;
}

// ── 從 xrvideo.cpp 抽 shader：name 後面的第 n 段 R"GLSL(…)GLSL" ──
static std::string g_Src;
static std::string glsl(const std::string& name, int n = 0)
{
    size_t p = g_Src.find(name + " = ");
    for (int i = 0; p != std::string::npos; i++) {
        p = g_Src.find("R\"GLSL(", p);
        const size_t e = g_Src.find(")GLSL\"", p);
        if (p == std::string::npos || e == std::string::npos) {
            break;
        }
        if (i == n) {
            return g_Src.substr(p + 7, e - p - 7);
        }
        p = e;
    }
    std::printf("FAIL shader %s not found in xrvideo.cpp\n", name.c_str());
    std::exit(2);
}

static pl_log g_Log;
static pl_vulkan g_Vk;
static pl_gpu g_Gpu;
static pl_renderer g_Rr;
static pl_dispatch g_Dp;
static pl_render_params g_Params;

// ── 測試影像（NV12，8 bit）──
struct Nv12 {
    int tw, th;  // 貼圖大小（可以比影像大）
    std::vector<uint8_t> y, c;
};
static uint32_t g_Rng = 12345;
static uint32_t rnd() { g_Rng ^= g_Rng << 13; g_Rng ^= g_Rng >> 17; g_Rng ^= g_Rng << 5; return g_Rng; }

// kind：0＝遊戲畫面似的內容（RGB 的漸層＋硬邊的飽和色塊、斜邊、細條，再轉成 4:2:0），1＝亮度與色度都是雜訊（含超出 RGB 範圍的碼，
// 最壞情況），2＝平緩
static Nv12 makeNv12(int tw, int th, int kind, bool limited, bool bt601, uint32_t seed)
{
    g_Rng = seed | 1u;
    Nv12 o {tw, th, std::vector<uint8_t>(static_cast<size_t>(tw) * th), std::vector<uint8_t>(static_cast<size_t>(tw / 2) * 2 * (th / 2))};
    if (kind == 1) {
        const int lo = limited ? 16 : 0, hi = limited ? 235 : 255, chi = limited ? 240 : 255;
        for (uint8_t& v : o.y) { v = static_cast<uint8_t>(lo + rnd() % (hi - lo + 1)); }
        for (uint8_t& v : o.c) { v = static_cast<uint8_t>(lo + rnd() % (chi - lo + 1)); }
        return o;
    }
    struct Shape { float x, y, r, s, a, c[3]; bool tri; };
    std::vector<Shape> sh;
    for (int i = 0; i < 90 && kind == 0; i++) {
        Shape s = {static_cast<float>(rnd() % tw), static_cast<float>(rnd() % th), 2.0f + rnd() % 60, 1.0f + rnd() % 40,
                   static_cast<float>(rnd() % 314) * 0.01f, {}, (rnd() & 1) != 0};
        for (float& v : s.c) {
            v = i % 3 == 0 ? static_cast<float>(rnd() % 2) : static_cast<float>(rnd() % 256) / 255.0f;  // 三分之一是全飽和的原色
        }
        sh.push_back(s);
    }
    auto inside = [](const Shape& s, float x, float y) {
        const float dx = x - s.x, dy = y - s.y, u = dx * std::cos(s.a) + dy * std::sin(s.a), v = dy * std::cos(s.a) - dx * std::sin(s.a);
        return s.tri ? (std::fabs(u) < s.r && std::fabs(v) < s.s * (1.0f - std::fabs(u) / s.r)) : (std::fabs(u) < s.r && std::fabs(v) < s.s);
    };
    const double kr = bt601 ? 0.299 : 0.2126, kb = bt601 ? 0.114 : 0.0722, kg = 1.0 - kr - kb;
    std::vector<float> cb(static_cast<size_t>(tw) * th), cr(cb.size());
    for (int y = 0; y < th; y++) {
        for (int x = 0; x < tw; x++) {
            float c[3] = {0.5f + 0.4f * std::sin(x * 0.011f), 0.5f + 0.4f * std::cos(y * 0.017f), 0.5f + 0.4f * std::sin((x + y) * 0.007f)};
            for (const Shape& s : sh) {
                if (inside(s, x + 0.5f, y + 0.5f)) {
                    std::copy(s.c, s.c + 3, c);
                }
            }
            const double l = kr * c[0] + kg * c[1] + kb * c[2];
            const size_t i = static_cast<size_t>(y) * tw + x;
            o.y[i] = static_cast<uint8_t>(std::lround(limited ? 16.0 + 219.0 * l : 255.0 * l));
            cb[i] = static_cast<float>((c[2] - l) / (2.0 * (1.0 - kb)));
            cr[i] = static_cast<float>((c[0] - l) / (2.0 * (1.0 - kr)));
        }
    }
    for (int y = 0; y < th / 2; y++) {
        for (int x = 0; x < tw / 2; x++) {
            const size_t i = static_cast<size_t>(y) * 2 * tw + static_cast<size_t>(x) * 2;
            uint8_t* p = &o.c[(static_cast<size_t>(y) * (tw / 2) + x) * 2];
            const std::vector<float>* const src[2] = {&cb, &cr};
            for (int k = 0; k < 2; k++) {
                const std::vector<float>& v = *src[k];
                const double a = 0.25 * (v[i] + v[i + 1] + v[i + tw] + v[i + tw + 1]);
                p[k] = static_cast<uint8_t>(std::clamp<long>(std::lround(limited ? 128.0 + 224.0 * a : 128.0 + 255.0 * a), 0, 255));
            }
        }
    }
    return o;
}

static pl_tex upload(int w, int h, int comps, const void* data, pl_fmt_type type = PL_FMT_UNORM, int depth = 8)
{
    pl_tex_params tp = {};
    tp.w = w;
    tp.h = h;
    tp.format = pl_find_fmt(g_Gpu, type, comps, depth, depth,
                            static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_HOST_READABLE));
    tp.sampleable = true;
    tp.host_writable = true;
    tp.initial_data = data;
    return pl_tex_create(g_Gpu, &tp);
}

struct Frame {
    pl_frame f = {};
    pl_tex y = nullptr, c = nullptr;
    Frame(const Nv12& n, int cx, int cy, int w, int h, pl_color_system sys, pl_color_levels levels, pl_color_transfer trc, pl_chroma_location loc)
    {
        y = upload(n.tw, n.th, 1, n.y.data());
        c = upload(n.tw / 2, n.th / 2, 2, n.c.data());
        f.num_planes = 2;
        f.planes[0].texture = y;
        f.planes[0].components = 1;
        f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
        f.planes[1].texture = c;
        f.planes[1].components = 2;
        f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
        f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
        f.repr.sys = sys;
        f.repr.levels = levels;
        f.repr.bits.sample_depth = 8;
        f.repr.bits.color_depth = 8;
        f.color.primaries = PL_COLOR_PRIM_BT_709;
        f.color.transfer = trc;
        f.crop = {static_cast<float>(cx), static_cast<float>(cy), static_cast<float>(cx + w), static_cast<float>(cy + h)};
        pl_frame_set_chroma_location(&f, loc);
    }
    ~Frame()
    {
        pl_tex_destroy(g_Gpu, &y);
        pl_tex_destroy(g_Gpu, &c);
    }
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
};

static pl_tex makeTarget(int w, int h, pl_fmt_type type = PL_FMT_UNORM, int depth = 8)
{
    pl_tex_params tp = {};
    tp.w = w;
    tp.h = h;
    tp.format = pl_find_fmt(g_Gpu, type, 4, depth, depth,
                            static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_HOST_READABLE));
    tp.sampleable = tp.renderable = tp.host_readable = tp.blit_dst = true;
    return pl_tex_create(g_Gpu, &tp);
}

static std::vector<uint8_t> read(pl_tex t)
{
    std::vector<uint8_t> b(static_cast<size_t>(t->params.w) * t->params.h * t->params.format->texel_size);
    pl_tex_transfer_params tp = {};
    tp.tex = t;
    tp.ptr = b.data();
    if (!pl_tex_download(g_Gpu, &tp)) {
        std::printf("FAIL download\n");
        std::exit(2);
    }
    return b;
}

// 目標：和 xrvideo.cpp 的 SrgbMutable 相同
static pl_frame targetFrame(pl_tex t)
{
    pl_frame f = {};
    f.num_planes = 1;
    f.planes[0].texture = t;
    f.planes[0].components = 4;
    for (int i = 0; i < 4; i++) {
        f.planes[0].component_mapping[i] = i;
    }
    f.repr = pl_color_repr_rgb;
    f.color = pl_color_space_srgb;
    return f;
}

// drawVideo 的照抄：兩張來源各畫一半
static bool oldReal(const std::vector<Frame*>& eyes, pl_tex t)
{
    const int n = static_cast<int>(eyes.size());
    pl_render_params rp = g_Params;
    for (int e = 0; e < n; e++) {
        pl_frame tf = targetFrame(t);
        if (n > 1) {
            const float mid = t->params.w * 0.5f;
            tf.crop = {e * mid, 0.0f, (e + 1) * mid, static_cast<float>(t->params.h)};
            rp.border = PL_CLEAR_SKIP;
        }
        if (!pl_render_image(g_Rr, &eyes[e]->f, &tf, &rp)) {
            return false;
        }
    }
    return true;
}

struct Diff {
    int max = 0;
    double mean = 0, over1 = 0;  // over1＝差超過 1 的色版比例
    size_t n = 0, big = 0;
    void add(int d)
    {
        max = std::max(max, d);
        mean += d;
        big += d > 1 ? 1 : 0;
        n++;
    }
    std::string str()
    {
        mean /= static_cast<double>(std::max<size_t>(n, 1));
        over1 = static_cast<double>(big) / static_cast<double>(std::max<size_t>(n, 1));
        char b[128];
        std::snprintf(b, sizeof(b), "max=%d over1=%.5f%% mean=%.4f (/255, %zu samples)", max, over1 * 100.0, mean, n);
        return b;
    }
};
static Diff compare(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, const std::function<bool(size_t)>& want = nullptr)
{
    Diff d;
    for (size_t i = 0; i < a.size(); i++) {
        if (!want || want(i / 4)) {
            d.add(std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
        }
    }
    return d;
}

// quad＝false：色度一律每像素 9 次
static const char* newReal(const std::vector<Frame*>& eyes, pl_tex t, int w, int h, int top, bool quad)
{
    xryuv::Pass p;
    p.dp = g_Dp;
    p.target = t;
    p.dst = pl_color_space_srgb;
    p.quad = quad;
    for (size_t e = 0; e < eyes.size(); e++) {
        if (const char* why = xryuv::whyNot(g_Gpu, &eyes[e]->f, w, h)) {
            return why;
        }
        if (const char* why = xryuv::drawReal(p, xryuv::makeSrc(&eyes[e]->f, w, h), static_cast<int>(e), top)) {
            return why;
        }
    }
    return nullptr;
}

// ── 舊的縮圖與合成（shader 取自 xrvideo.cpp）──
static bool runOld(const char* desc, const std::string& header, const std::string& body, std::vector<std::pair<const char*, pl_tex>> tex,
                   const std::vector<std::pair<pl_var, const float*>>& vars, pl_tex target)
{
    pl_shader sh = pl_dispatch_begin(g_Dp);
    std::vector<pl_shader_desc> dd;
    for (auto& t : tex) {
        dd.push_back(xryuv::detail::tex(t.first, t.second));
    }
    std::vector<pl_shader_var> vv;
    for (auto& v : vars) {
        pl_shader_var x = {};
        x.var = v.first;
        x.data = v.second;
        x.dynamic = true;
        vv.push_back(x);
    }
    pl_custom_shader cs = {};
    cs.description = desc;
    cs.header = header.c_str();
    cs.body = body.c_str();
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd.data();
    cs.num_descriptors = static_cast<int>(dd.size());
    cs.variables = vv.data();
    cs.num_variables = static_cast<int>(vv.size());
    if (!pl_shader_custom(sh, &cs)) {
        pl_dispatch_abort(g_Dp, &sh);
        return false;
    }
    pl_dispatch_params dp = {};
    dp.shader = &sh;
    dp.target = target;
    return pl_dispatch_finish(g_Dp, &dp);
}

static const float kFv[4] = {1.0f, 0.5f, 0.5f, 0.5f};
static const float kHalf = 0.5f, kZero = 0.0f;

static bool oldFlowU(pl_tex flow, pl_tex flowU)
{
    return runOld("viple vr synth flow to uniform", glsl("kFlowUniformHeader"), glsl("kFlowToUniformBody"), {{"vs_flow", flow}},
                  {{pl_var_vec4("vs_fv"), kFv}, {pl_var_float("vs_cyr"), &kHalf}, {pl_var_float("vs_fu"), &kZero}}, flowU);
}
// side：0＝真的那張、1＝補出來那張（§VR-SYNTH-SHARED：產品一次只寫一種）
static bool oldCombine(pl_tex full, pl_tex flowU, bool fast, float k, float k0, float zedge, float side, pl_tex target)
{
    const float osz[2] = {static_cast<float>(full->params.w), static_cast<float>(full->params.h)};
    const std::string body = fast ? glsl("kCombineFastBody") : glsl("kCombineBody", 0) + glsl("kSynthMvSelect") + glsl("kCombineBody", 1);
    return runOld("viple vr synth combine", glsl("kFovHeader") + glsl("kFovSlopeHeader"), body, {{"vs_full", full}, {"vs_flow", flowU}},
                  {{pl_var_float("vs_k"), &k}, {pl_var_vec2("vs_osz"), osz}, {pl_var_vec4("vs_fv"), kFv}, {pl_var_float("vs_cyr"), &kHalf},
                   {pl_var_float("vs_fu"), &kZero}, {pl_var_float("vs_zedge"), &zedge}, {pl_var_float("vs_k0"), &k0}, {pl_var_float("vs_side"), &side}}, target);
}

// ── 測試 ──
struct Case {
    const char* name;
    int kind;
    bool limited;
    pl_color_system sys;
    pl_color_transfer trc;
    pl_chroma_location loc;
    int padW, padH, cx, cy;
    bool dual;
    pl_color_primaries prim = PL_COLOR_PRIM_BT_709;
    float minLuma = 0.0f;  // 幀帶了 mastering display 資訊時 fixupMappedFrame 會填 PL_COLOR_HDR_BLACK
};

static std::vector<Frame*> makeEyes(const Case& c, int w, int h, uint32_t seed, std::vector<Frame*>* own)
{
    const int n = c.dual ? 2 : 1;
    for (int e = 0; e < n; e++) {
        own->push_back(new Frame(makeNv12(w + c.padW, h + c.padH, c.kind, c.limited, c.sys == PL_COLOR_SYSTEM_BT_601, seed + e * 77u), c.cx, c.cy, w, h, c.sys,
                                 c.limited ? PL_COLOR_LEVELS_LIMITED : PL_COLOR_LEVELS_FULL, c.trc, c.loc));
        own->back()->f.color.primaries = c.prim;
        own->back()->f.color.hdr.min_luma = c.minLuma;
    }
    return *own;
}

// 位移場：一半沒有位移，其餘是幾塊各往不同方向動的區塊；w＝1 區塊比對、2＝帶深度的遊戲向量
static std::vector<float> makeFlow(int sw, int sh, bool ext, uint32_t seed)
{
    g_Rng = seed | 1u;
    std::vector<float> f(static_cast<size_t>(sw) * sh * 4);
    for (int i = 0; i < sw * sh; i++) {
        f[i * 4 + 2] = ext ? 0.1f : 0.0f;
        f[i * 4 + 3] = ext ? 2.0f : 1.0f;
    }
    for (int b = 0; b < 6; b++) {
        const int bw = 4 + rnd() % (sw / 8), bh = 4 + rnd() % (sh / 4), x0 = rnd() % (sw - bw), y0 = rnd() % (sh - bh);
        const float mx = (static_cast<int>(rnd() % 41) - 20) * 0.1f / sw, my = (static_cast<int>(rnd() % 41) - 20) * 0.1f / sh;
        const float z = 0.2f + 0.1f * b;
        for (int y = y0; y < y0 + bh; y++) {
            for (int x = x0; x < x0 + bw; x++) {
                float* p = &f[(static_cast<size_t>(y) * sw + x) * 4];
                p[0] = mx;
                p[1] = my;
                p[2] = ext ? z : 0.0f;
            }
        }
    }
    return f;
}

static void testReal(const Case& c, int w, int h)
{
    std::vector<Frame*> own;
    const std::vector<Frame*> eyes = makeEyes(c, w, h, 1001, &own);
    const int n = static_cast<int>(eyes.size()), W = w * n;
    pl_tex a = makeTarget(W, h), b = makeTarget(W, h), x = makeTarget(W, h);
    const bool okA = oldReal(eyes, a);
    const char* why = newReal(eyes, b, w, h, 0, true);
    const char* whyX = newReal(eyes, x, w, h, 0, false);
    if (!okA || why != nullptr || whyX != nullptr) {
        check(false, std::string("real ") + c.name + ": " + (okA ? (why ? why : whyX) : "pl_render_image failed"));
    }
    else {
        const std::vector<uint8_t> ref = read(a);
        Diff d = compare(ref, read(b)), dx = compare(ref, read(x));
        const std::string sx = dx.str(), s = d.str();
        check(dx.max <= 1 || (dx.max <= 3 && dx.over1 < 0.01), std::string("real/taps ") + c.name + ": " + sx);
        check(d.max <= 1, std::string("real/quad ") + c.name + ": " + s);
    }
    for (pl_tex* t : {&a, &b, &x}) {
        pl_tex_destroy(g_Gpu, t);
    }
    for (Frame* f : own) {
        delete f;
    }
}

// quad＝--vr-yuv-direct quad；false 是正式的預設（色度每像素 9 次，和原路在硬邊最多差 3/255）。兩種模式裡，靜止像素都要和同模式的真幀逐值相同
static void testSynth(const Case& c, int w, int h, bool quad)
{
    const auto nearOld = [&](const Diff& d) { return d.max <= 1 || (!quad && d.max <= 3 && d.over1 < 0.01); };
    std::vector<Frame*> own;
    const std::vector<Frame*> eyes = makeEyes(c, w, h, 2002, &own);
    const int n = static_cast<int>(eyes.size()), W = w * n, sw = W / 8, sh = h / 8;
    pl_tex full = makeTarget(W, h), s0 = makeTarget(sw, sh), s1 = makeTarget(sw, sh), oldA = makeTarget(W, h), oldB = makeTarget(W, h), newT = makeTarget(W, 2 * h);
    pl_tex real = makeTarget(W, h);
    bool ok = oldReal(eyes, full) && newReal(eyes, real, w, h, 0, quad) == nullptr;
    // 縮圖
    ok = ok && runOld("viple vr synth downscale", "", glsl("kDownBody"), {{"vs_full", full}, {"vs_ref", s1}}, {}, s0);
    xryuv::Pass ps;
    ps.dp = g_Dp;
    ps.dst = pl_color_space_srgb;
    ps.target = s1;
    ps.quad = quad;
    std::vector<xryuv::Src> src;
    for (int e = 0; e < n && ok; e++) {
        src.push_back(xryuv::makeSrc(&eyes[e]->f, w, h));
        ok = xryuv::drawSmall(ps, src[e], e, n) == nullptr;
    }
    check(ok, std::string("synth setup ") + c.name);
    if (ok) {
        Diff d = compare(read(s0), read(s1));
        const std::string s = d.str();
        // 縮圖只拿來估位移、不會顯示。原本是先放大（Catmull-Rom 會往格子外多看一點、會過衝）又夾到 0～1 才平均，硬邊附近差幾個碼；
        // 前後兩張用同一種縮圖，位移估計看的是兩張的差
        check(c.kind == 1 || (d.mean < 0.5 && d.over1 < 0.05), std::string("small ") + c.name + ": " + s);
    }
    const std::vector<uint8_t> realPx = read(real), fullPx = read(full);
    for (int mode = 0; mode < 5 && ok; mode++) {  // 0＝區塊比對、1＝遊戲向量＋深度、2＝主機向量（RG16F 那一支）、3＝沒有位移、4＝續推
        const bool hold = mode == 4, ext = mode == 1 || hold, fast = mode == 2;  // 續推時上半也外插（k0＝1、k＝1.5）
        const float k0 = hold ? 1.0f : 0.0f, k = hold ? 1.5f : 0.5f;
        std::vector<float> fl = makeFlow(sw, sh, ext, 333u + mode);
        if (mode == 3) {
            for (size_t i = 0; i < fl.size(); i += 4) {
                fl[i] = fl[i + 1] = 0.0f;
            }
        }
        pl_tex flow = upload(sw, sh, 4, fl.data(), PL_FMT_FLOAT, 32);
        pl_tex fu = makeTarget(sw, sh, PL_FMT_FLOAT, 16), fg = makeTarget(sw, sh, PL_FMT_FLOAT, 16);
        xryuv::Pass pf = ps;
        pf.target = fg;
        xryuv::Pass pt = ps;
        pt.target = newT;
        xryuv::Synth y;
        y.flow = fast ? fu : fg;
        y.fast = fast;
        y.k = k;
        y.zedge = 1.0f;
        const std::string sel = glsl("kSynthMvSelect");
        static const std::string s_Sel = sel;
        y.mvSelect = s_Sel.c_str();
        y.deblur = false;  // 這裡比的是和舊路（純雙線性）的差；補細節另外在 testDeblur 驗
        ok = flow && oldFlowU(flow, fu) && xryuv::drawFlowFlags(pf, flow) == nullptr && oldCombine(full, fu, fast, k, k0, 1.0f, 0.0f, oldA) &&
             oldCombine(full, fu, fast, k, k0, 1.0f, 1.0f, oldB) &&
             (hold || newReal(eyes, newT, w, h, 0, quad) == nullptr);
        for (int e = 0; e < n && ok; e++) {
            ok = xryuv::drawSynth(pt, src[e], e, n, h, y) == nullptr;
            if (ok && hold) {
                xryuv::Synth y0 = y;
                y0.k = k0;
                ok = xryuv::drawSynth(pt, src[e], e, n, 0, y0) == nullptr;
            }
        }
        static const char* const kMode[5] = {"block", "ext+depth", "host", "still", "hold"};
        const std::string tag = std::string(quad ? "synth/quad " : "synth/taps ") + kMode[mode] + " " + c.name;
        check(ok, tag + ": passes ran");
        if (ok) {
            std::vector<uint8_t> o = read(oldA);  // 上半＝真的、下半＝補出來的，排成和 newT 一樣
            const std::vector<uint8_t> oB = read(oldB), p = read(newT);
            o.insert(o.end(), oB.begin(), oB.end());
            const size_t half = static_cast<size_t>(W) * h;
            // 沒有位移的像素：這一格周圍 ±3 個位移格都是 0（選格與取樣都摸不到別人）
            auto still = [&](size_t px) {
                const int x = static_cast<int>((px - half) % W) * sw / W, yy = static_cast<int>((px - half) / W) * sh / h;
                for (int j = -3; j <= 3; j++) {
                    for (int i = -3; i <= 3; i++) {
                        const float* q = &fl[(static_cast<size_t>(std::clamp(yy + j, 0, sh - 1)) * sw + std::clamp(x + i, 0, sw - 1)) * 4];
                        if (q[0] != 0.0f || q[1] != 0.0f) {
                            return false;
                        }
                    }
                }
                return true;
            };
            // 1) 上半＝真幀那一支，逐值相同；2) 沒有位移的地方下半＝上半，逐值相同；3) 和舊路比
            if (!hold) {
                bool upper = std::memcmp(p.data(), realPx.data(), half * 4) == 0;
                check(upper, tag + ": upper half identical to the real-frame pass");
            }
            else {
                Diff us = compare(o, p, [&](size_t px) { return px < half && still(px + half); });
                Diff um = compare(o, p, [&](size_t px) { return px < half && !still(px + half); });
                const std::string a = us.str(), b = um.str();
                check(nearOld(us), tag + ": upper half, still pixels vs old path: " + a);
                check(c.kind == 1 || (um.over1 < 0.05 && um.mean < 0.5), tag + ": upper half, moving pixels vs old path: " + b);
            }
            Diff self;
            for (size_t px = half; px < 2 * half; px++) {
                if (still(px)) {
                    for (int ch = 0; ch < 4; ch++) {
                        self.add(std::abs(static_cast<int>(p[px * 4 + ch]) - static_cast<int>(p[(px - half) * 4 + ch])));
                    }
                }
            }
            const std::string ss = self.str();
            check(self.max == 0 && self.n > 0, tag + ": still pixels identical to the real frame: " + ss);
            Diff st = compare(o, p, [&](size_t px) { return px >= half && still(px); });
            const std::string s1s = st.str();
            check(nearOld(st), tag + ": still pixels vs old path: " + s1s);
            if (mode != 3) {
                Diff mv = compare(o, p, [&](size_t px) { return px >= half && !still(px); });
                const std::string s2 = mv.str();
                // 有位移的像素：舊路是對「放大好的 RGB」做雙線性，新路直接在位移後的位置取色度，色度邊緣本來就會差一點
                check(c.kind == 1 || (mv.over1 < 0.05 && mv.mean < 0.5), tag + ": moving pixels vs old path: " + s2);
            }
        }
        pl_tex_destroy(g_Gpu, &flow);
        pl_tex_destroy(g_Gpu, &fu);
        pl_tex_destroy(g_Gpu, &fg);
    }
    for (pl_tex* t : {&full, &s0, &s1, &oldA, &oldB, &newT, &real}) {
        pl_tex_destroy(g_Gpu, t);
    }
    for (Frame* f : own) {
        delete f;
    }
}

static void testGate()
{
    const Nv12 n = makeNv12(128, 64, 2, true, false, 5);
    auto mk = [&]() {
        return new Frame(n, 0, 0, 128, 64, PL_COLOR_SYSTEM_BT_709, PL_COLOR_LEVELS_LIMITED, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT);
    };
    const auto reject = [&](const char* what, const std::function<void(Frame&)>& edit, int w = 128, int h = 64) {
        Frame* f = mk();
        edit(*f);
        const char* why = xryuv::whyNot(g_Gpu, &f->f, w, h);
        check(why != nullptr, std::string("gate ") + what + " -> " + (why ? why : "accepted"));
        delete f;
    };
    Frame* f = mk();
    check(xryuv::whyNot(g_Gpu, &f->f, 128, 64) == nullptr, "gate NV12 8-bit 1:1 accepted");
    f->f.crop = {};
    check(xryuv::whyNot(g_Gpu, &f->f, 128, 64) == nullptr, "gate empty crop = whole texture accepted");
    delete f;
    reject("scaled", [](Frame&) {}, 256, 128);
    reject("fractional crop", [](Frame& x) { x.f.crop.x0 += 0.5f; x.f.crop.x1 += 0.5f; });
    reject("crop outside", [](Frame& x) { x.f.crop.x0 += 2.0f; x.f.crop.x1 += 2.0f; });
    reject("HDR", [](Frame& x) { x.f.color.transfer = PL_COLOR_TRC_PQ; });
    reject("BT.601 primaries", [](Frame& x) { x.f.color.primaries = PL_COLOR_PRIM_BT_601_525; });
    reject("mastering luminance", [](Frame& x) { x.f.color.hdr.max_luma = 1000.0f; });
    reject("raised black", [](Frame& x) { x.f.color.hdr.min_luma = 0.5f; });
    reject("BT.2020", [](Frame& x) { x.f.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC; });
    reject("unknown matrix", [](Frame& x) { x.f.repr.sys = PL_COLOR_SYSTEM_UNKNOWN; });
    reject("three planes", [](Frame& x) { x.f.num_planes = 3; });
    reject("CrCb order", [](Frame& x) { std::swap(x.f.planes[1].component_mapping[0], x.f.planes[1].component_mapping[1]); });
    reject("10-bit", [](Frame& x) {
        std::vector<uint16_t> v(128 * 64);
        pl_tex_destroy(g_Gpu, &x.y);
        x.f.planes[0].texture = x.y = upload(128, 64, 1, v.data(), PL_FMT_UNORM, 16);
    });
    reject("4:4:4", [](Frame& x) {
        std::vector<uint8_t> v(128 * 64 * 2);
        pl_tex_destroy(g_Gpu, &x.c);
        x.f.planes[1].texture = x.c = upload(128, 64, 2, v.data());
    });
    reject("centre siting", [](Frame& x) { pl_frame_set_chroma_location(&x.f, PL_CHROMA_CENTER); });
    reject("top-left siting", [](Frame& x) { pl_frame_set_chroma_location(&x.f, PL_CHROMA_TOP_LEFT); });
    reject("odd crop", [](Frame& x) { x.f.crop = {1.0f, 0.0f, 127.0f, 64.0f}; }, 126, 64);
    reject("odd size", [](Frame& x) { x.f.crop = {0.0f, 0.0f, 127.0f, 64.0f}; }, 127, 64);
    reject("flipped", [](Frame& x) { x.f.planes[0].flipped = true; });
}

// ── --bench：兩條路的 GPU 時間（開發機的數字只看相對）──
static uint64_t g_Ns;
static void timeDispatch(void*, const pl_dispatch_info* i) { g_Ns += i->num_samples > 0 ? i->last : 0; }
static void timeRender(void*, const pl_render_info* i) { g_Ns += i->pass->num_samples > 0 ? i->pass->last : 0; }
static void bench(int w, int h)
{
    const Case c = {"bench", 0, true, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT, 0, 0, 0, 0, true};
    std::vector<Frame*> own;
    const std::vector<Frame*> eyes = makeEyes(c, w, h, 9, &own);
    const int W = 2 * w, sw = W / 8, sh = h / 8;
    pl_tex full = makeTarget(W, h), small = makeTarget(sw, sh), ref = makeTarget(sw, sh), out = makeTarget(W, 2 * h);
    pl_tex fu = makeTarget(sw, sh, PL_FMT_FLOAT, 16), fg = makeTarget(sw, sh, PL_FMT_FLOAT, 16);
    const std::vector<float> fl = makeFlow(sw, sh, false, 7);
    pl_tex flow = upload(sw, sh, 4, fl.data(), PL_FMT_FLOAT, 32);
    const std::string sel = glsl("kSynthMvSelect");
    std::vector<xryuv::Src> src;
    for (int e = 0; e < 2; e++) {
        src.push_back(xryuv::makeSrc(&eyes[e]->f, w, h));
    }
    g_Params.info_callback = timeRender;
    pl_dispatch_callback(g_Dp, nullptr, timeDispatch);
    const auto measure = [&](const char* name, const std::function<void()>& fn) {
        std::vector<uint64_t> v;
        for (int i = 0; i < 60; i++) {
            g_Ns = 0;
            fn();
            pl_gpu_finish(g_Gpu);
            v.push_back(g_Ns);
        }
        std::sort(v.begin() + 20, v.end());
        std::printf("bench %-34s p50 %.3f ms\n", name, static_cast<double>(v[40]) * 1e-6);
    };
    std::printf("bench %s, %dx%d per eye, two sources\n", g_Vk->gpu ? "GPU" : "?", w, h);
    xryuv::Pass p;
    p.dp = g_Dp;
    p.dst = pl_color_space_srgb;
    const auto newSynth = [&](bool quad, bool deblur = true) {
        p.quad = quad;
        p.target = small;
        xryuv::drawSmall(p, src[0], 0, 2);
        xryuv::drawSmall(p, src[1], 1, 2);
        p.target = fg;
        xryuv::drawFlowFlags(p, flow);
        newReal(eyes, out, w, h, 0, quad);
        p.target = out;
        xryuv::Synth y;
        y.flow = fg;
        y.k = 0.5f;
        y.zedge = 1.0f;
        y.mvSelect = sel.c_str();
        y.deblur = deblur;
        xryuv::drawSynth(p, src[0], 0, 2, h, y);
        xryuv::drawSynth(p, src[1], 1, 2, h, y);
    };
    measure("real old (pl_render_image)", [&] { oldReal(eyes, full); });
    measure("real new", [&] { newReal(eyes, full, w, h, 0, true); });
    measure("real new, 9 taps per pixel", [&] { newReal(eyes, full, w, h, 0, false); });
    measure("synth batch old (no flow search)", [&] {
        oldReal(eyes, full);
        runOld("viple vr synth downscale", "", glsl("kDownBody"), {{"vs_full", full}, {"vs_ref", ref}}, {}, small);
        oldFlowU(flow, fu);
        oldCombine(full, fu, false, 0.5f, 0.0f, 1.0f, 1.0f, out);
    });
    measure("synth batch new (no flow search)", [&] { newSynth(true); });
    measure("synth batch new, 9 taps", [&] { newSynth(false); });
    measure("synth batch new, 9 taps, detail not restored", [&] { newSynth(false, false); });
    pl_dispatch_callback(g_Dp, nullptr, nullptr);
    g_Params.info_callback = nullptr;
    for (pl_tex* t : {&full, &small, &ref, &out, &fu, &fg, &flow}) {
        pl_tex_destroy(g_Gpu, t);
    }
    for (Frame* f : own) {
        delete f;
    }
}

// §VR-SYNTH-DEBLUR：整張平移半個像素時，補的那張要比純雙線性更接近真的那張的清晰度、又不能過頭；平移整數像素時開關結果相同
static void testDeblur(const Case& c, int w, int h, bool fast)
{
    std::vector<Frame*> own;
    const std::vector<Frame*> eyes = makeEyes(c, w, h, 2002, &own);
    const int n = static_cast<int>(eyes.size()), W = w * n, sw = W / 8, sh = h / 8;
    pl_tex real = makeTarget(W, h), out = makeTarget(W, h), fg = makeTarget(sw, sh, PL_FMT_FLOAT, 16);
    bool ok = newReal(eyes, real, w, h, 0, false) == nullptr;
    const auto energy = [&](const std::vector<uint8_t>& p) {  // 相鄰像素差的均方根（綠色）；躲開兩眼交界與外框
        double sum = 0.0;
        size_t cnt = 0;
        for (int y = 16; y < h - 17; y++) {
            for (int x = 16; x < w - 17; x++) {
                const size_t i = (static_cast<size_t>(y) * W + x) * 4 + 1;
                const double a = p[i + 4] - static_cast<double>(p[i]), b = p[i + static_cast<size_t>(W) * 4] - static_cast<double>(p[i]);
                sum += a * a + b * b;
                cnt++;
            }
        }
        return std::sqrt(sum / static_cast<double>(cnt));
    };
    static const std::string s_Sel = glsl("kSynthMvSelect");
    const double e0 = ok ? energy(read(real)) : 0.0;
    for (int half = 0; half < 2 && ok; half++) {
        std::vector<float> fl(static_cast<size_t>(sw) * sh * 4);
        for (size_t i = 0; i < fl.size(); i += 4) {  // k＝0.5：位移場 1 像素＝平移半個、2 像素＝平移一個
            fl[i] = (half ? 1.0f : 2.0f) / static_cast<float>(W);
            fl[i + 1] = (half ? 1.0f : 2.0f) / static_cast<float>(h);
            fl[i + 3] = 2.0f;
        }
        pl_tex flow = upload(sw, sh, 4, fl.data(), PL_FMT_FLOAT, 32);
        xryuv::Pass p;
        p.dp = g_Dp;
        p.dst = pl_color_space_srgb;
        p.target = fg;
        ok = flow && (fast ? oldFlowU(flow, fg) : xryuv::drawFlowFlags(p, flow) == nullptr);
        p.target = out;
        std::vector<uint8_t> px[2];
        for (int on = 0; on < 2 && ok; on++) {
            xryuv::Synth y;
            y.flow = fg;
            y.fast = fast;
            y.k = 0.5f;
            y.mvSelect = s_Sel.c_str();
            y.deblur = on != 0;
            for (int e = 0; e < n && ok; e++) {
                ok = xryuv::drawSynth(p, xryuv::makeSrc(&eyes[e]->f, w, h), e, n, 0, y) == nullptr;
            }
            px[on] = read(out);
        }
        const std::string tag = std::string("deblur ") + (fast ? "host " : "block ") + (half ? "half pixel " : "whole pixel ") + c.name;
        check(ok, tag + ": passes ran");
        if (ok && half) {
            const double off = energy(px[0]) / e0, on = energy(px[1]) / e0;
            char t[96];
            std::snprintf(t, sizeof(t), ": sharpness vs real, plain %.3f restored %.3f", off, on);
            check(on > off && std::fabs(on - 1.0) < std::fabs(off - 1.0) && on < 1.1, tag + t);
        }
        else if (ok) {
            Diff d = compare(px[0], px[1]);
            const std::string t = d.str();
            check(d.max <= 1, tag + ": no change: " + t);
        }
        pl_tex_destroy(g_Gpu, &flow);
    }
    for (pl_tex* t : {&real, &out, &fg}) {
        pl_tex_destroy(g_Gpu, t);
    }
    for (Frame* f : own) {
        delete f;
    }
}

// §FLAT-SYNTH（2026-12-27）：mono（整張寬是一張影像）補幀。一張整寬影像往右移動：mono 補出來的和理想位移相同、
// 正中間 x=0.5 沒有接縫、位移跨過中線正確；靜止時和真的逐像素相同；沒有 mono 時仍照原本左右半分界（舊行為）。
static void testMono()
{
    const int w = 384, h = 192;
    // 灰階 NV12（CbCr=128）：亮度有平滑背景＋一道在中央左側的直條；往右移 4 像素後直條跨過中線
    Nv12 n {w, h, std::vector<uint8_t>(static_cast<size_t>(w) * h), std::vector<uint8_t>(static_cast<size_t>(w / 2) * 2 * (h / 2), 128)};
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float v = 0.48f + 0.20f * std::sin(x * 0.045f) + 0.10f * std::cos(y * 0.07f);
            if (x >= w / 2 - 6 && x <= w / 2 - 1) {
                v = 0.92f;  // 左半邊的直條：mono 往右 4 px 後變成 [w/2-2, w/2+3] 跨中線
            }
            n.y[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(std::clamp<long>(std::lround(16.0 + 219.0 * v), 16, 235));
        }
    }
    Frame cur(n, 0, 0, w, h, PL_COLOR_SYSTEM_BT_709, PL_COLOR_LEVELS_LIMITED, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT);
    pl_tex real = makeTarget(w, h), out = makeTarget(w, h), outOld = makeTarget(w, h);
    xryuv::Pass p;
    p.dp = g_Dp;
    p.dst = pl_color_space_srgb;
    p.quad = false;
    p.target = real;
    const bool okReal = xryuv::drawReal(p, xryuv::makeSrc(&cur.f, w, h), 0, 0) == nullptr;
    const uint16_t flowHalf[2] = {xrflat::floatToHalf(-8.0f / static_cast<float>(w)), xrflat::floatToHalf(0.0f)};
    pl_tex flow = upload(1, 1, 2, flowHalf, PL_FMT_FLOAT, 16);
    xryuv::Src src = xryuv::makeSrc(&cur.f, w, h);
    // 向量＝上一張位置 − 這一張位置：內容往右移 8 px/向量間隔，k=0.5 要往右 4 px（整數）
    xryuv::Synth y;
    y.flow = flow;
    y.fast = true;
    y.k = 0.5f;
    y.zedge = 0.0f;
    y.deblur = false;
    p.target = out;
    y.mono = true;
    const bool okMono = okReal && flow != nullptr && xryuv::drawSynth(p, src, 0, 1, 0, y) == nullptr;
    check(okReal && flow != nullptr && okMono, "mono: real and mono synth passes ran");
    if (okReal && flow != nullptr && okMono) {
        const std::vector<uint8_t> rp = read(real), mp = read(out);
        const int shift = 4;
        // 理想：真的那一張往右平移 4 px（邊界夾住）
        Diff d;
        for (int y1 = 0; y1 < h; y1++) {
            for (int x1 = 0; x1 < w; x1++) {
                const int sx = std::clamp(x1 - shift, 0, w - 1);
                const size_t di = (static_cast<size_t>(y1) * w + x1) * 4, si = (static_cast<size_t>(y1) * w + sx) * 4;
                for (int c = 0; c < 3; c++) {
                    d.add(std::abs(static_cast<int>(mp[di + c]) - static_cast<int>(rp[si + c])));
                }
            }
        }
        const std::string ds = d.str();
        check(d.max <= 2 && d.mean < 0.25, "mono: synthesized matches ideal shift right 4px: " + ds);
        // 正中間 x=0.5 附近沒有接縫：和理想位移的差與全圖同一水準，且直條真的跨到中線右側
        const int mid = w / 2;
        Diff dc;
        for (int y1 = 0; y1 < h; y1++) {
            for (int x1 = mid - 10; x1 <= mid + 10; x1++) {
                const int sx = std::clamp(x1 - shift, 0, w - 1);
                const size_t di = (static_cast<size_t>(y1) * w + x1) * 4, si = (static_cast<size_t>(y1) * w + sx) * 4;
                for (int c = 0; c < 3; c++) {
                    dc.add(std::abs(static_cast<int>(mp[di + c]) - static_cast<int>(rp[si + c])));
                }
            }
        }
        const std::string dcs = dc.str();
        const int row = h / 2;
        const int barX = mid + 2;  // 原直條 [mid-6, mid-1] 右移 4 → [mid-2, mid+3]
        const int bgX = mid + 10;
        const int monoBar = mp[(static_cast<size_t>(row) * w + barX) * 4 + 1];
        const int monoBg = mp[(static_cast<size_t>(row) * w + bgX) * 4 + 1];
        check(dc.max <= 2 && dc.mean < 0.25 && monoBar > monoBg + 60,
              "mono: no seam at x=0.5, displacement crosses the midline: " + dcs);
        // 沒有 mono：仍然照原本左右半分界，跨中線的直條不應該出現在右半（舊行為不變）
        p.target = outOld;
        y.mono = false;
        const bool okOld = xryuv::drawSynth(p, src, 0, 1, 0, y) == nullptr;
        check(okOld, "mono: non-mono shader still runs");
        if (okOld) {
            const std::vector<uint8_t> op = read(outOld);
            const int oldBar = op[(static_cast<size_t>(row) * w + barX) * 4 + 1];
            const int realAtMid = rp[(static_cast<size_t>(row) * w + mid) * 4 + 1];
            // 舊的非 mono 路徑在右半把取樣夾在右半（x=mid+2 只能取到 x=mid 那一格），所以看不到從左半跨過來的直條
            check(std::abs(oldBar - realAtMid) <= 2 && oldBar < monoBar - 40,
                  "mono: without mono the old half-width boundary is unchanged (no crossing)");
        }
        // 靜止（零向量）：mono 輸出與真的那一張逐像素相同
        const uint16_t zeroHalf[2] = {0, 0};
        pl_tex zero = upload(1, 1, 2, zeroHalf, PL_FMT_FLOAT, 16);
        p.target = out;
        y.mono = true;
        y.flow = zero;
        const bool okStill = zero != nullptr && xryuv::drawSynth(p, src, 0, 1, 0, y) == nullptr;
        check(okStill, "mono: still synth pass ran");
        if (okStill) {
            const std::vector<uint8_t> sp = read(out);
            Diff sd = compare(rp, sp);
            const std::string sds = sd.str();
            check(sd.max == 0, "mono: still frame identical to the real frame: " + sds);
        }
        if (zero != nullptr) {
            pl_tex_destroy(g_Gpu, &zero);
        }
    }
    if (flow != nullptr) {
        pl_tex_destroy(g_Gpu, &flow);
    }
    for (pl_tex* t : {&real, &out, &outOld}) {
        pl_tex_destroy(g_Gpu, t);
    }
}

int main(int argc, char** argv)
{
    bool wantBench = false;
    const char* device = nullptr;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--bench") == 0) {
            wantBench = true;
        }
        else if (std::strncmp(argv[i], "--device=", 9) == 0) {
            device = argv[i] + 9;
        }
        else {
            std::ifstream in(argv[i], std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            g_Src = ss.str();
        }
    }
    if (g_Src.empty()) {
        std::printf("usage: yuv_direct_test <xrvideo.cpp> [--bench] [--device=<name>]\n");
        return 2;
    }
    pl_log_params lp = {};
    lp.log_cb = pl_log_simple;
    lp.log_level = PL_LOG_WARN;
    g_Log = pl_log_create(PL_API_VER, &lp);
    pl_vulkan_params vp = pl_vulkan_default_params;
    vp.device_name = device;
    vp.allow_software = true;
    vp.get_proc_addr = vkGetInstanceProcAddr;  // 開發機的 libplacebo 沒有自己連 Vulkan loader
    g_Vk = pl_vulkan_create(g_Log, &vp);
    if (g_Vk == nullptr) {
        std::printf("FAIL no Vulkan device\n");
        return 2;
    }
    g_Gpu = g_Vk->gpu;
    g_Rr = pl_renderer_create(g_Log, g_Gpu);
    g_Dp = pl_dispatch_create(g_Log, g_Gpu);
    g_Params = pl_render_fast_params;
    g_Params.upscaler = &pl_filter_catmull_rom;  // 同 XrVideo::init

    testGate();
    const Case cases[] = {
        {"709 limited", 0, true, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT, 0, 0, 0, 0, false},
        {"709 full dual", 0, false, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT, 0, 0, 0, 0, true},
        {"601 limited padded dual", 0, true, PL_COLOR_SYSTEM_BT_601, PL_COLOR_TRC_SRGB, PL_CHROMA_LEFT, 32, 16, 0, 0, true},
        {"709 full crop trc=unknown", 0, false, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_UNKNOWN, PL_CHROMA_UNKNOWN, 64, 32, 8, 4, false},
        {"709 limited chroma noise", 1, true, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT, 0, 0, 0, 0, false},
        {"unknown primaries", 0, true, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT, 0, 0, 0, 0, false, PL_COLOR_PRIM_UNKNOWN},
        {"709 min_luma", 0, true, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT, 0, 0, 0, 0, false, PL_COLOR_PRIM_BT_709, PL_COLOR_HDR_BLACK},
        {"709 limited smooth", 2, true, PL_COLOR_SYSTEM_BT_709, PL_COLOR_TRC_BT_1886, PL_CHROMA_LEFT, 0, 0, 0, 0, true},
    };
    for (const Case& c : cases) {
        testReal(c, 720, 720);
        for (bool quad : {false, true}) {
            testSynth(c, 720, 720, quad);
        }
    }
    for (bool fast : {false, true}) {
        testDeblur(cases[0], 720, 720, fast);
        testDeblur(cases[7], 720, 720, fast);
    }
    testMono();
    if (wantBench) {
        bench(2160, 2160);
    }
    pl_dispatch_destroy(&g_Dp);
    pl_renderer_destroy(&g_Rr);
    pl_vulkan_destroy(&g_Vk);
    pl_log_destroy(&g_Log);
    std::printf("%s (%d failed)\n", g_Fail == 0 ? "ALL PASS" : "FAILED", g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
