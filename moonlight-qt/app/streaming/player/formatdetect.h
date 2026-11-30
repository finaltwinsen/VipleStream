// VipleStream 2.0 §VR-PLAYER-DETECT（2026-12-01）：影片模式自動判斷 VR 格式——多種訊號加權，給出格式與信心。
//
// 使用者 12-01：「影片模式要可以自動根據內容盡可能判斷出正確的 VR 格式」。訊號（各自加分，最後比總分）：
//   1. 容器／串流的中繼資料（playerfmt::Hints：Google Spherical V1／V2、Matroska StereoMode／ProjectionType、
//      H.264／HEVC 的 frame packing SEI——FFmpeg 都轉成 spherical／stereo3d side data）：最重。
//   2. 檔名標記（playerformat.h 的 tokens()：_180、_360、180x180、LR、SBS、3dh、TB、OU、3dv、fisheye、mkx200、vrca220、rf52…）。
//   3. 使用者在同一個資料夾改過的格式（weak prior）。
//   4. 畫面內容（解碼幾張分散的畫面，縮成灰階小圖，見 analyze()）：長寬比、左右／上下兩半的相似度（立體排列，允許水平視差）、
//      魚眼的圓形遮罩（四角黑、圓內亮）、等距柱狀的極區（最上與最下幾列橫向幾乎沒有細節）、360° 左右邊界連續、黑邊。
// 使用者指定與「這支片上次手動選的」不在這裡（呼叫端先看，有就直接用）。
//
// header-only、只用標準函式庫（不依賴 Qt／FFmpeg），開發機可以單獨編測試（moonlight-qt/tests/player_format/）。

#pragma once

#include "playerformat.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace playerdetect {

using playerfmt::Format;
using playerfmt::Projection;
using playerfmt::Stereo;

// 灰階小圖（寬已依顯示比例換算過：w/h＝畫面的顯示比例）
struct Image {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> px;
    uint8_t at(int x, int y) const { return px[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)]; }
};

// 一種立體排列切出來的「一眼」的特徵
struct EyeFeat {
    float aspect = 0.0f;      // 這一眼原始像素的寬高比（並排時是半張，不還原）
    float cornerDark = 0.0f;  // 內切圓外（四個角）暗像素的比例
    float insideDark = 0.0f;  // 圓內（半徑 0.45）暗像素的比例
    float poleRatio = 1.0f;   // 最上／最下 6% 列的橫向細節 ÷ 中間列（取兩極較大的一個）；小＝像等距柱狀
    float wrapRatio = 9.0f;   // 最左一行與最右一行的差 ÷ 相鄰兩行的平均差；≈1＝左右接得起來（360°）
    float detail = 0.0f;      // 中間列的平均橫向差（太小＝畫面幾乎是平的，其他特徵不可信）
};

struct Content {
    bool valid = false;
    int frames = 0;
    float aspect = 0.0f;   // 去掉黑邊後的整張顯示比例
    float trimTop = 0.0f, trimBottom = 0.0f, trimLeft = 0.0f, trimRight = 0.0f;  // 去掉的黑邊（比例）
    float simLR = 0.0f;    // 左右兩半的相似度（允許水平位移，0..1）
    float simTB = 0.0f;    // 上下兩半
    float shiftLR = 0.0f;  // 左右最相似時的位移（半張寬的比例）
    EyeFeat eye[3];        // [Stereo]：0 單眼（整張）、1 左右（左半）、2 上下（上半）
};

// ── 影像特徵 ──

namespace detail {

constexpr int kDark = 24;

struct NccStat {
    float ncc = 0.0f;
    float meanA = 0.0f, meanB = 0.0f;
    float stdA = 0.0f, stdB = 0.0f;
    int n = 0;
};

inline NccStat ncc(const Image& a, int ax, int ay, const Image& b, int bx, int by, int w, int h, int step)
{
    // 正規化相關（兩邊都很暗的像素不算：魚眼的黑角、黑邊會讓任兩張圖看起來很像）
    NccStat r;
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    int n = 0;
    for (int y = 0; y < h; y += step) {
        for (int x = 0; x < w; x += step) {
            const int va = a.at(ax + x, ay + y);
            const int vb = b.at(bx + x, by + y);
            if (va < kDark && vb < kDark) {
                continue;
            }
            sa += va;
            sb += vb;
            saa += static_cast<double>(va) * va;
            sbb += static_cast<double>(vb) * vb;
            sab += static_cast<double>(va) * vb;
            n++;
        }
    }
    r.n = n;
    if (n < 64) {
        return r;
    }
    const double ma = sa / n, mb = sb / n;
    const double va = saa / n - ma * ma, vb = sbb / n - mb * mb;
    r.meanA = static_cast<float>(ma);
    r.meanB = static_cast<float>(mb);
    r.stdA = static_cast<float>(std::sqrt(std::max(0.0, va)));
    r.stdB = static_cast<float>(std::sqrt(std::max(0.0, vb)));
    if (va < 4.0 || vb < 4.0) {
        return r;  // 幾乎沒有變化（純色）不能拿來比
    }
    r.ncc = static_cast<float>((sab / n - ma * mb) / std::sqrt(va * vb));
    return r;
}

// 2×2 平均縮小（比對立體的兩半時先去掉細紋：右眼的視差不是整數像素，細紋會對不齊）
inline Image half(const Image& img)
{
    Image o;
    o.w = img.w / 2;
    o.h = img.h / 2;
    o.px.resize(static_cast<size_t>(o.w) * o.h);
    for (int y = 0; y < o.h; y++) {
        for (int x = 0; x < o.w; x++) {
            const int v = img.at(2 * x, 2 * y) + img.at(2 * x + 1, 2 * y) + img.at(2 * x, 2 * y + 1) + img.at(2 * x + 1, 2 * y + 1);
            o.px[static_cast<size_t>(y) * o.w + x] = static_cast<uint8_t>((v + 2) / 4);
        }
    }
    return o;
}

// 兩半（左右或上下）像不像同一個畫面的兩眼：
//   best＝第二半在 ±maxShift（左右 6%、上下 3%）之間位移的最大相關（立體的視差）
//   base＝位移 25%／40% 時的最大相關（畫面本身沿這個方向重複或幾乎不變時，任何位移都很像——例如直條紋、上下兩半一樣的測試圖）
//   兩半的亮度、對比要差不多（同一台相機同時拍的；直條紋的測試圖左右兩半是不同顏色的條紋，相關卻很高）
// 回傳 (best − base) ÷ (1 − base)（扣掉畫面自己沿這個方向的相似度後還剩多少），亮度或對比差太多再打對折
inline float halvesSimAt(const Image& img, bool lr, float* bestShift)
{
    const int hw = lr ? img.w / 2 : img.w;
    const int hh = lr ? img.h : img.h / 2;
    if (hw < 16 || hh < 16) {
        return 0.0f;
    }
    // 兩眼並排的方向（左右或上下）只決定第二半在哪裡；視差一律是水平的（兩眼左右分開），所以兩種都搜水平位移
    const int offX = lr ? hw : 0, offY = lr ? 0 : hh;
    const int maxShift = std::max(1, hw * 6 / 100);
    const int step = std::max(1, std::min(hw, hh) / 96);
    auto at = [&](int dx, int dy) {
        const int ax = std::max(0, -dx), ay = std::max(0, -dy);
        const int bx = offX + std::max(0, dx), by = offY + std::max(0, dy);
        return ncc(img, ax, ay, img, bx, by, hw - std::abs(dx), hh - std::abs(dy), step);
    };
    NccStat bestStat;
    float best = -1.0f;
    int bestS = 0;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -maxShift; dx <= maxShift; dx++) {
            const NccStat st = at(dx, dy);
            if (st.ncc > best) {
                best = st.ncc;
                bestS = dx;
                bestStat = st;
            }
        }
    }
    // 基準：沿著並排的方向大幅位移（畫面沿這個方向重複或幾乎不變時也會很像）
    float base = 0.0f;
    for (int pct : {25, 40}) {
        for (int sign : {-1, 1}) {
            base = std::max(base, lr ? at(sign * hw * pct / 100, 0).ncc : at(0, sign * hh * pct / 100).ncc);
        }
    }
    if (bestShift != nullptr) {
        *bestShift = static_cast<float>(bestS) / static_cast<float>(hw);
    }
    base = std::max(0.0f, base);
    float sim = (std::max(0.0f, best) - base) / std::max(0.05f, 1.0f - base);
    const float sd = std::max(bestStat.stdA, bestStat.stdB);
    const bool exposureDiffers = std::fabs(bestStat.meanA - bestStat.meanB) > 18.0f ||
                                 (sd > 1.0f && std::min(bestStat.stdA, bestStat.stdB) / sd < 0.75f);
    if (exposureDiffers) {
        sim *= 0.5f;
    }
    return std::max(0.0f, sim);
}

// 兩個尺度都比（縮一半、縮四分之一），取比較像的：細紋很多的畫面（右眼的視差不是整數像素）在粗的尺度才對得齊
inline float halvesSim(const Image& full, bool lr, float* bestShift)
{
    const Image h1 = full.w >= 128 ? half(full) : full;
    float s1 = 0.0f, s2 = 0.0f;
    const float a = halvesSimAt(h1, lr, &s1);
    if (h1.w < 128) {
        if (bestShift != nullptr) *bestShift = s1;
        return a;
    }
    const float b = halvesSimAt(half(h1), lr, &s2);
    if (bestShift != nullptr) *bestShift = a >= b ? s1 : s2;
    return std::max(a, b);
}

inline float rowDetail(const Image& img, int x0, int y, int w)
{
    double s = 0;
    for (int x = x0 + 1; x < x0 + w; x++) {
        s += std::abs(static_cast<int>(img.at(x, y)) - static_cast<int>(img.at(x - 1, y)));
    }
    return static_cast<float>(s / std::max(1, w - 1));
}

inline EyeFeat eyeFeat(const Image& img, int x0, int y0, int w, int h)
{
    EyeFeat f;
    f.aspect = h > 0 ? static_cast<float>(w) / static_cast<float>(h) : 0.0f;
    if (w < 16 || h < 16) {
        return f;
    }
    // 魚眼：內切圓（以短邊為直徑）外的四角、圓內
    const float cx = x0 + w * 0.5f, cy = y0 + h * 0.5f;
    const float r = std::min(w, h) * 0.5f;
    int nOut = 0, dOut = 0, nIn = 0, dIn = 0;
    const int step = std::max(1, std::min(w, h) / 64);
    for (int y = y0; y < y0 + h; y += step) {
        for (int x = x0; x < x0 + w; x += step) {
            const float dx = (x + 0.5f - cx) / r, dy = (y + 0.5f - cy) / r;
            const float d2 = dx * dx + dy * dy;
            const bool dark = img.at(x, y) < kDark;
            if (d2 > 1.08f * 1.08f) {
                // 圓外、而且在以短邊為邊長的正方形之內（四個角）。長邊多出來的部分不看：魚眼也可能放在較寬的畫面裡
                if (std::fabs(dx) <= 1.0f && std::fabs(dy) <= 1.0f) {
                    nOut++;
                    dOut += dark ? 1 : 0;
                }
            }
            else if (d2 < 0.81f) {  // 半徑 0.9 以內
                nIn++;
                dIn += dark ? 1 : 0;
            }
        }
    }
    f.cornerDark = nOut > 0 ? static_cast<float>(dOut) / nOut : 0.0f;
    f.insideDark = nIn > 0 ? static_cast<float>(dIn) / nIn : 1.0f;
    // 極區：最上、最下 5% 的列。等距柱狀越靠近兩極被橫向拉得越開——橫向幾乎沒有變化、直向照常；
    // poleRatio＝兩極中較大的「橫向細節 ÷（直向細節＋0.5）」（兩極都要像才算）。detail＝中間列的橫向細節
    const int band = std::max(2, h * 5 / 100);
    auto bandAniso = [&](int ys) {
        double hz = 0, vt = 0;
        int n = 0;
        for (int y = ys; y < ys + band - 1; y++) {
            for (int x = x0 + 1; x < x0 + w; x++) {
                hz += std::abs(static_cast<int>(img.at(x, y)) - static_cast<int>(img.at(x - 1, y)));
                vt += std::abs(static_cast<int>(img.at(x, y + 1)) - static_cast<int>(img.at(x, y)));
                n++;
            }
        }
        if (n == 0) return 1.0;
        return (hz / n) / (vt / n + 0.5);
    };
    double mid = 0;
    int nm = 0;
    for (int y = y0 + h * 40 / 100; y < y0 + h * 60 / 100; y++) {
        mid += rowDetail(img, x0, y, w);
        nm++;
    }
    mid /= std::max(1, nm);
    f.detail = static_cast<float>(mid);
    f.poleRatio = static_cast<float>(std::max(bandAniso(y0), bandAniso(y0 + h - band)));
    // 左右邊界：最左一行 vs 最右一行
    double edge = 0, adj = 0;
    int ne = 0;
    for (int y = y0 + h / 10; y < y0 + h * 9 / 10; y++) {
        edge += std::abs(static_cast<int>(img.at(x0, y)) - static_cast<int>(img.at(x0 + w - 1, y)));
        for (int x = x0 + w / 8; x < x0 + w - w / 8; x += std::max(1, w / 16)) {
            adj += std::abs(static_cast<int>(img.at(x, y)) - static_cast<int>(img.at(x + 1, y)));
        }
        ne++;
    }
    const double adjMean = adj / std::max(1, ne * 13);
    f.wrapRatio = adjMean > 0.3 ? static_cast<float>((edge / std::max(1, ne)) / adjMean) : 9.0f;
    return f;
}

inline float median(std::vector<float> v)
{
    if (v.empty()) {
        return 0.0f;
    }
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

}  // namespace detail

// 幾張畫面 → 特徵（各特徵取中位數）。全黑或幾乎沒有細節的畫面不算
inline Content analyze(const std::vector<Image>& frames)
{
    Content c;
    std::vector<const Image*> good;
    for (const Image& f : frames) {
        if (f.w < 32 || f.h < 16 || f.px.size() < static_cast<size_t>(f.w) * f.h) {
            continue;
        }
        int bright = 0;
        for (size_t i = 0; i < f.px.size(); i += 7) {
            bright += f.px[i] >= detail::kDark ? 1 : 0;
        }
        if (bright * 7 < static_cast<int>(f.px.size()) / 50) {
            continue;  // 幾乎全黑（片頭淡入、轉場）
        }
        good.push_back(&f);
    }
    if (good.empty()) {
        return c;
    }
    // 黑邊：每一列／行在所有畫面都幾乎全黑才算（魚眼的圓剛好碰到邊的那一列只有中間一點亮，所以門檻很低）
    const Image& f0 = *good[0];
    const int W = f0.w, H = f0.h;
    auto rowBlack = [&](int y) {
        for (const Image* g : good) {
            if (g->w != W || g->h != H) continue;
            int n = 0;
            for (int x = 0; x < W; x++) n += g->at(x, y) >= detail::kDark ? 1 : 0;
            if (n * 200 > W) return false;
        }
        return true;
    };
    auto colBlack = [&](int x) {
        for (const Image* g : good) {
            if (g->w != W || g->h != H) continue;
            int n = 0;
            for (int y = 0; y < H; y++) n += g->at(x, y) >= detail::kDark ? 1 : 0;
            if (n * 200 > H) return false;
        }
        return true;
    };
    int t = 0, b = H - 1, l = 0, r = W - 1;
    while (t < H / 4 && rowBlack(t)) t++;
    while (b > H * 3 / 4 && rowBlack(b)) b--;
    while (l < W / 4 && colBlack(l)) l++;
    while (r > W * 3 / 4 && colBlack(r)) r--;
    // 只去掉兩邊對稱（±2%）的黑邊：只有一邊是黑的多半是畫面本身的內容
    if (std::abs(t - (H - 1 - b)) > H / 50) { t = 0; b = H - 1; }
    if (std::abs(l - (W - 1 - r)) > W / 50) { l = 0; r = W - 1; }
    const int cw = r - l + 1, ch = b - t + 1;
    c.trimTop = static_cast<float>(t) / H;
    c.trimBottom = static_cast<float>(H - 1 - b) / H;
    c.trimLeft = static_cast<float>(l) / W;
    c.trimRight = static_cast<float>(W - 1 - r) / W;
    c.aspect = static_cast<float>(cw) / static_cast<float>(ch);

    std::vector<float> lr, tb, sh;
    std::vector<float> e[3][6];
    for (const Image* g : good) {
        if (g->w != W || g->h != H) continue;
        Image crop;
        crop.w = cw;
        crop.h = ch;
        crop.px.resize(static_cast<size_t>(cw) * ch);
        for (int y = 0; y < ch; y++) {
            std::copy(g->px.begin() + static_cast<size_t>(y + t) * W + l, g->px.begin() + static_cast<size_t>(y + t) * W + l + cw,
                      crop.px.begin() + static_cast<size_t>(y) * cw);
        }
        float s = 0.0f;
        lr.push_back(detail::halvesSim(crop, true, &s));
        sh.push_back(s);
        tb.push_back(detail::halvesSim(crop, false, nullptr));
        const EyeFeat ef[3] = {detail::eyeFeat(crop, 0, 0, cw, ch), detail::eyeFeat(crop, 0, 0, cw / 2, ch),
                               detail::eyeFeat(crop, 0, 0, cw, ch / 2)};
        for (int k = 0; k < 3; k++) {
            e[k][0].push_back(ef[k].cornerDark);
            e[k][1].push_back(ef[k].insideDark);
            e[k][2].push_back(ef[k].poleRatio);
            e[k][3].push_back(ef[k].wrapRatio);
            e[k][4].push_back(ef[k].detail);
            e[k][5].push_back(ef[k].aspect);
        }
    }
    c.frames = static_cast<int>(lr.size());
    c.simLR = detail::median(lr);
    c.simTB = detail::median(tb);
    c.shiftLR = detail::median(sh);
    for (int k = 0; k < 3; k++) {
        c.eye[k].cornerDark = detail::median(e[k][0]);
        c.eye[k].insideDark = detail::median(e[k][1]);
        c.eye[k].poleRatio = detail::median(e[k][2]);
        c.eye[k].wrapRatio = detail::median(e[k][3]);
        c.eye[k].detail = detail::median(e[k][4]);
        c.eye[k].aspect = detail::median(e[k][5]);
    }
    c.valid = c.frames > 0;
    return c;
}

// ── 判斷 ──

struct Inputs {
    playerfmt::Hints hints;      // 容器中繼資料
    std::string fileName;        // 檔名（或片名）
    std::string folderFormat;    // 使用者在同一個資料夾改過的格式名稱（空＝沒有）
    Content content;             // 畫面內容（valid＝false＝沒有分析）
    float frameAspect = 0.0f;    // 整張影像的顯示比例（含 SAR）；內容分析沒有時用它判斷長寬比
};

struct Candidate {
    Format format;
    double score = 0.0;
};

struct Decision {
    Format format;
    playerfmt::Source source = playerfmt::Source::Default;  // 最大的那一項證據來自哪裡
    double confidence = 0.0;           // 0..1（最高分在所有候選裡的機率，softmax）
    std::vector<Candidate> ranked;     // 由高到低
    std::string why;                   // log 用：各項加分
};

namespace detail {

inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// 長寬比 a 接近 target（對數距離）
// 180°／360°／魚眼的每一眼幾乎一定剛好是 1:1／2:1（相機與剪輯軟體輸出的規格），差一點點就不像
inline float aspectFit(float a, float target)
{
    if (a <= 0.0f) return 0.0f;
    const float d = std::fabs(std::log(a / target));
    if (d < 0.04f) return 2.0f;
    if (d < 0.08f) return 0.0f;
    return -3.0f;
}

}  // namespace detail

// 每個候選的分數（越大越像）。why 不是 nullptr 時記下每一項
inline double scoreOf(const Format& f, const Inputs& in, const playerfmt::NameTags& tags, std::string* why)
{
    using namespace detail;
    double s = 0.0;
    auto add = [&](const char* what, double v) {
        if (v == 0.0) return;
        s += v;
        if (why != nullptr) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), " %s%+.1f", what, v);
            *why += buf;
        }
    };
    const bool fish = f.projection == Projection::Fisheye;
    const bool e180 = f.projection == Projection::Equirect180;
    const bool e360 = f.projection == Projection::Equirect360 || f.projection == Projection::Eac360;
    const bool flat = f.projection == Projection::Flat;

    // 1. 中繼資料
    const playerfmt::Hints& h = in.hints;
    if (h.haveSpherical) {
        Projection mp = h.sphericalFisheye ? Projection::Fisheye
                        : h.sphericalEquirect ? (h.spherical180 ? Projection::Equirect180 : Projection::Equirect360)
                                              : (h.sphericalCube ? Projection::Eac360 : Projection::Flat);
        if (h.sphericalEquirect || h.sphericalFisheye || h.sphericalCube) {
            add("meta-proj", f.projection == mp ? 8.0 : -4.0);
        }
    }
    if (h.haveStereo && h.stereo != Stereo::Mono) {
        add("meta-stereo", f.stereo == h.stereo ? 8.0 : -4.0);
    }
    else if (h.haveStereo && h.haveSpherical) {
        add("meta-mono", f.stereo == Stereo::Mono ? 1.5 : 0.0);  // YouTube 的 webm 一律寫單眼，只給一點點
    }
    // 2. 檔名
    if (tags.projection >= 0) {
        const bool same = static_cast<int>(f.projection) == tags.projection ||
                          (tags.projection == static_cast<int>(Projection::Equirect360) && f.projection == Projection::Eac360 && tags.eac);
        add("name-proj", same ? 3.5 : -1.5);
    }
    if (tags.stereo >= 0) {
        add("name-stereo", static_cast<int>(f.stereo) == tags.stereo ? 3.5 : -1.5);
    }
    else if (tags.projection == static_cast<int>(Projection::Equirect180) || tags.projection == static_cast<int>(Projection::Fisheye)) {
        add("name-180-stereo", f.stereo == Stereo::LeftRight ? 0.8 : 0.0);  // VR180 幾乎都是左右立體
    }
    // 3. 同一個資料夾手動選過的
    if (!in.folderFormat.empty()) {
        Format ff;
        if (playerfmt::parse(in.folderFormat, &ff)) {
            add("folder", (ff.projection == f.projection && ff.stereo == f.stereo) ? 2.5 : 0.0);
        }
    }
    // 4. 畫面內容
    const Content& c = in.content;
    const float frameAspect = c.valid ? c.aspect : in.frameAspect;
    // 這一眼的原始比例（並排是半張）
    const float eyeA = f.stereo == Stereo::LeftRight ? frameAspect * 0.5f : (f.stereo == Stereo::TopBottom ? frameAspect * 2.0f : frameAspect);
    // 沒有分析畫面時長寬比只扣分不加分（1:1 的平面片不該只因為是正方形就當成 180°）
    float fit = 0.0f;
    if (fish || e180) {
        fit = aspectFit(eyeA, 1.0f);
        add("aspect", c.valid ? fit : std::min(0.0f, fit));
    }
    else if (f.projection == Projection::Equirect360) {
        fit = aspectFit(eyeA, 2.0f);
        add("aspect", c.valid ? fit : std::min(0.0f, fit));
    }
    else if (f.projection == Projection::Eac360) {
        add("aspect", aspectFit(eyeA, 1.5f) - 1.0f);  // 等角立方體只靠中繼資料／檔名；畫面看不出來，給一點懲罰
    }
    if (c.valid) {
        // 立體：兩半的相似度（halvesSim，已扣掉畫面自己的重複）0.5 以上像同一個畫面的兩眼、0.45 以下像兩個不同的畫面
        // （合成測試：單眼的最高 0.45＝直條紋測試圖，立體的最低 0.54＝細紋很多的上下並排）
        const float lr = c.simLR, tb = c.simTB;
        if (f.stereo == Stereo::LeftRight) add("simLR", clampf((lr - 0.5f) * 9.0f, -3.0f, 4.0f));
        if (f.stereo == Stereo::TopBottom) add("simTB", clampf((tb - 0.5f) * 9.0f, -3.0f, 4.0f));
        if (f.stereo == Stereo::Mono) add("mono", clampf((0.45f - std::max(lr, tb)) * 9.0f, -4.0f, 1.5f));
        const EyeFeat& ef = c.eye[static_cast<int>(f.stereo)];
        const bool circle = ef.cornerDark > 0.85f && ef.insideDark < 0.4f;
        const float fishEv = clampf((ef.cornerDark - 0.6f) * 10.0f, -3.0f, 3.0f) - (ef.insideDark > 0.5f ? 2.0f : 0.0f);
        if (fish) {
            add("fisheye", fishEv + (circle ? 1.5f : 0.0f));
        }
        else if (circle) {
            add("circle", -3.0);  // 有圓形遮罩卻不是魚眼
        }
        // 等距柱狀的極區（有圓形遮罩時不看：黑角讓上下列看起來也很平）。這一眼的比例不對時不看：比例不對就不會是
        // 180°／360°，極區像不像是畫面本身的內容（天空、漸層）；平面的候選也只在整張比例「可能是全景」時才扣分
        const bool panoAspect = std::fabs(std::log(std::max(0.01f, frameAspect) / 2.0f)) < 0.08f ||
                                std::fabs(std::log(std::max(0.01f, frameAspect))) < 0.08f ||
                                std::fabs(std::log(std::max(0.01f, frameAspect) / 4.0f)) < 0.08f ||
                                std::fabs(std::log(std::max(0.01f, frameAspect) / 0.5f)) < 0.08f;
        if (!circle && ef.detail > 1.0f && fit >= 0.0f && (!flat || panoAspect)) {
            const float pole = clampf((0.45f - ef.poleRatio) * 8.0f, -2.5f, 3.0f);
            if (e180 || e360) {
                add("pole", f.projection == Projection::Eac360 ? 0.0f : pole);
            }
            else if (flat) {
                add("pole-flat", -pole * 0.5f);
            }
        }
        // 360°：左右邊界接得起來
        if (f.projection == Projection::Equirect360 && ef.detail > 1.0f && fit >= 0.0f) {
            // 縮小與壓縮會讓邊界那一行略為不同：2.2 以內都算接得起來（頭盔實測 360° 上下並排 1.9）
            add("wrap", ef.wrapRatio < 2.2f ? 2.0f : (ef.wrapRatio < 3.5f ? -0.5f : -2.0f));
        }
    }
    // 預設：平面單眼（沒有任何證據時它贏）
    if (flat && f.stereo == Stereo::Mono) add("prior", 1.0);
    if (flat && f.stereo != Stereo::Mono) add("prior3d", 0.2);
    return s;
}

inline Decision decide(const Inputs& in)
{
    static const Format kAll[] = {
        {Projection::Flat, Stereo::Mono},        {Projection::Flat, Stereo::LeftRight},        {Projection::Flat, Stereo::TopBottom},
        {Projection::Equirect180, Stereo::Mono}, {Projection::Equirect180, Stereo::LeftRight}, {Projection::Equirect180, Stereo::TopBottom},
        {Projection::Equirect360, Stereo::Mono}, {Projection::Equirect360, Stereo::LeftRight}, {Projection::Equirect360, Stereo::TopBottom},
        {Projection::Eac360, Stereo::Mono},      {Projection::Eac360, Stereo::LeftRight},      {Projection::Eac360, Stereo::TopBottom},
        {Projection::Fisheye, Stereo::Mono},     {Projection::Fisheye, Stereo::LeftRight},     {Projection::Fisheye, Stereo::TopBottom},
    };
    const playerfmt::NameTags tags = playerfmt::nameTags(in.fileName);
    Decision d;
    for (Format f : kAll) {
        if (f.projection == Projection::Fisheye) {
            f.fovDeg = tags.fovDeg > 0 ? tags.fovDeg : (in.hints.fisheyeFovDeg > 0 ? in.hints.fisheyeFovDeg : 180);
        }
        Candidate cand;
        cand.format = f;
        cand.score = scoreOf(f, in, tags, nullptr);
        d.ranked.push_back(cand);
    }
    std::stable_sort(d.ranked.begin(), d.ranked.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    double z = 0.0;
    for (const Candidate& cand : d.ranked) {
        z += std::exp(cand.score - d.ranked[0].score);
    }
    d.format = d.ranked[0].format;
    d.confidence = z > 0.0 ? 1.0 / z : 0.0;
    std::string why;
    scoreOf(d.format, in, tags, &why);
    d.why = why;
    // 主要證據的來源（給 log 與介面）：中繼資料 > 檔名 > 畫面 > 預設
    if (why.find("meta-") != std::string::npos) {
        d.source = playerfmt::Source::Metadata;
    }
    else if (why.find("name-") != std::string::npos) {
        d.source = playerfmt::Source::FileName;
    }
    else if (why.find("folder") != std::string::npos) {
        d.source = playerfmt::Source::Folder;
    }
    else if (in.content.valid && !(d.format.projection == Projection::Flat && d.format.stereo == Stereo::Mono)) {
        d.source = playerfmt::Source::Content;
    }
    else if (in.content.valid) {
        d.source = playerfmt::Source::Content;
    }
    else {
        d.source = playerfmt::Source::Default;
    }
    return d;
}

// 低信心的門檻：低於這個值時開播後提示「不確定，按格式鈕可以換」
constexpr double kConfidentAt = 0.75;

}  // namespace playerdetect
