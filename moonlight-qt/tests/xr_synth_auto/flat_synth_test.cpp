// §FLAT-SYNTH（2026-12-27）：xrflatsynth.h 的純邏輯單元測試（不連 Qt／OpenXR／libplacebo）。
#include "streaming/xr/xrflatsynth.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

static int g_Fail = 0;
static void check(bool ok, const std::string& what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) {
        g_Fail++;
    }
}

static float halfToFloat(uint16_t h)
{
    const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        }
        else {
            uint32_t m = mant;
            int e = -14;
            while ((m & 0x400u) == 0) {
                m <<= 1;
                --e;
            }
            m &= 0x3FFu;
            bits = sign | (static_cast<uint32_t>(e + 127) << 23) | (m << 13);
        }
    }
    else if (exp == 0x1Fu) {
        bits = sign | 0x7F800000u | (mant << 13);
    }
    else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

static float uvX(const std::vector<uint16_t>& half, int i, int j, int gw)
{
    return halfToFloat(half[(static_cast<size_t>(j) * gw + i) * 2u]);
}
static float uvY(const std::vector<uint16_t>& half, int i, int j, int gw)
{
    return halfToFloat(half[(static_cast<size_t>(j) * gw + i) * 2u + 1u]);
}
static bool near(float a, float b, float tol = 1e-4f)
{
    return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= tol + 1e-3f * std::fabs(b);
}

static FlatMv::Field baseField()
{
    FlatMv::Field f;
    f.flags = 0;
    f.gridW = 2;
    f.gridH = 1;
    f.cell = 4;
    f.srcW = 8;
    f.srcH = 4;
    f.xy = {1.0f, 0.0f, 0.0f, 0.0f};
    return f;
}

static void testWantsSynth()
{
    const FlatMv::Field good = baseField();
    check(xrflat::wantsSynth(good), "wantsSynth: valid one moving cell");

    {
        FlatMv::Field f = good;
        f.flags = flat_mv_wire::k_flag_host_off;
        check(!xrflat::wantsSynth(f), "wantsSynth: host_off rejected");
        f.flags = flat_mv_wire::k_flag_host_off | flat_mv_wire::k_flag_static;
        check(!xrflat::wantsSynth(f), "wantsSynth: host_off+static rejected");
        f.flags = flat_mv_wire::k_flag_reset;
        check(!xrflat::wantsSynth(f), "wantsSynth: reset rejected");
        f.flags = flat_mv_wire::k_flag_static;
        check(!xrflat::wantsSynth(f), "wantsSynth: static rejected");
        f.flags = flat_mv_wire::k_flag_low_confidence;
        check(!xrflat::wantsSynth(f), "wantsSynth: low_confidence rejected");
    }
    {
        FlatMv::Field f = good;
        f.xy.clear();
        check(!xrflat::wantsSynth(f), "wantsSynth: empty xy rejected");
        f = good;
        f.xy.pop_back();
        check(!xrflat::wantsSynth(f), "wantsSynth: xy size mismatch rejected");
        f = good;
        f.gridW = 0;
        check(!xrflat::wantsSynth(f), "wantsSynth: gridW=0 rejected");
        f = good;
        f.gridH = 0;
        check(!xrflat::wantsSynth(f), "wantsSynth: gridH=0 rejected");
        f = good;
        f.srcW = 0;
        check(!xrflat::wantsSynth(f), "wantsSynth: srcW=0 rejected");
        f = good;
        f.srcH = 0;
        check(!xrflat::wantsSynth(f), "wantsSynth: srcH=0 rejected");
        f = good;
        f.cell = 0;
        check(!xrflat::wantsSynth(f), "wantsSynth: cell=0 rejected");
        f = good;
        f.gridW = 300;
        f.gridH = 300;
        f.xy.clear();
        check(!xrflat::wantsSynth(f), "wantsSynth: >65536 cells rejected");
        f = good;
        f.xy = {0.0f, 0.0f, 0.0f, 0.0f};
        check(!xrflat::wantsSynth(f), "wantsSynth: all zero rejected");
        f = good;
        f.xy = {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f, 0.0f};
        check(!xrflat::wantsSynth(f), "wantsSynth: only NaN is not a displacement");
        f.xy = {0.0f, std::numeric_limits<float>::infinity(), 0.0f, 0.0f};
        check(!xrflat::wantsSynth(f), "wantsSynth: only Inf is not a displacement");
        f.xy = {0.0f, 0.0f, -0.5f, 0.0f};
        check(xrflat::wantsSynth(f), "wantsSynth: negative nonzero accepted");
    }
}

static void testToUv()
{
    // 完全對齊（cell*grid == src）：不重取樣，逐格除以 srcW／srcH
    {
        FlatMv::Field f;
        f.gridW = 4;
        f.gridH = 2;
        f.cell = 16;
        f.srcW = 64;
        f.srcH = 32;
        f.xy = {-2.0f, 1.0f, 1.0f, -2.0f, 4.0f, 3.0f, 7.0f, 4.0f,
                8.0f, 5.0f, 9.0f, 6.0f, 10.0f, 7.0f, 11.0f, 8.0f};
        std::vector<uint16_t> h;
        xrflat::toUv(f, h);
        check(h.size() == 16, "toUv: exact grid output size");
        bool ok = true;
        for (int j = 0; j < 2; j++) {
            for (int i = 0; i < 4; i++) {
                const size_t k = (static_cast<size_t>(j) * 4 + i) * 2;
                ok = ok && near(uvX(h, i, j, 4), f.xy[k] / 64.0f) && near(uvY(h, i, j, 4), f.xy[k + 1] / 32.0f);
            }
        }
        check(ok, "toUv: exact grid divides by srcW/srcH and keeps sign");

        f.xy[0] = std::numeric_limits<float>::quiet_NaN();
        f.xy[1] = std::numeric_limits<float>::infinity();
        f.xy[2] = -std::numeric_limits<float>::infinity();
        f.xy[3] = 2.0f;
        xrflat::toUv(f, h);
        check(uvX(h, 0, 0, 4) == 0.0f && uvY(h, 0, 0, 4) == 0.0f && uvX(h, 1, 0, 4) == 0.0f && near(uvY(h, 1, 0, 4), 2.0f / 32.0f),
              "toUv: non-finite source values become 0");
    }

    // 1080/16＝67.5 格：68 格覆蓋 1088。每格放 vx=i、vy=j，線性場可精確驗出取樣座標
    {
        FlatMv::Field f;
        f.gridW = 68;
        f.gridH = 2;
        f.cell = 16;
        f.srcW = 1080;
        f.srcH = 24;  // 2*16=32 != 24，橫向也測 0.75 格
        f.xy.resize(static_cast<size_t>(68) * 2 * 2);
        for (int j = 0; j < 2; j++) {
            for (int i = 68 - 1; i >= 0; i--) {
                f.xy[(static_cast<size_t>(j) * 68 + i) * 2 + 0] = static_cast<float>(i);
                f.xy[(static_cast<size_t>(j) * 68 + i) * 2 + 1] = static_cast<float>(j);
            }
        }
        std::vector<uint16_t> h;
        xrflat::toUv(f, h);
        check(h.size() == static_cast<size_t>(68) * 2 * 2, "toUv 67.5: output grid dimensions preserved");
        bool ok = true;
        for (int j = 0; j < 2; j++) {
            const double gy = ((static_cast<double>(j) + 0.5) / 2.0) * 24.0 / 16.0 - 0.5;
            const double ey = std::clamp(gy, 0.0, 1.0) / 24.0;
            for (int i = 0; i < 68; i++) {
                const double gx = ((static_cast<double>(i) + 0.5) / 68.0) * 1080.0 / 16.0 - 0.5;
                const double ex = std::clamp(gx, 0.0, 67.0) / 1080.0;
                ok = ok && near(uvX(h, i, j, 68), static_cast<float>(ex), 2e-4f) &&
                     near(uvY(h, i, j, 68), static_cast<float>(ey), 2e-4f);
            }
        }
        check(ok, "toUv 67.5: bilinear resample maps cell centers to image uv (i+0.5)/gridW");
        // 中心附近與最右格：確實有內插，不是原樣把 i/1080 拿來用
        const float center = uvX(h, 34, 1, 68);
        const double expectedCenter = (((34.5 / 68.0) * 1080.0 / 16.0) - 0.5) / 1080.0;
        check(near(center, static_cast<float>(expectedCenter), 2e-4f) &&
                  std::fabs(center * 1080.0f - 34.0f) > 0.1f,
              "toUv 67.5: resampled value differs from raw cell index");
    }

    // 重取樣時鄰格是非有限值要當 0，不是讓整格變 NaN
    {
        FlatMv::Field f;
        f.gridW = 2;
        f.gridH = 1;
        f.cell = 1;
        f.srcW = 3;
        f.srcH = 1;
        f.xy = {std::numeric_limits<float>::quiet_NaN(), 0.0f, 4.0f, 0.0f};
        std::vector<uint16_t> h;
        xrflat::toUv(f, h);
        check(h.size() == 4 && near(uvX(h, 0, 0, 2), 1.0f / 3.0f) && near(uvX(h, 1, 0, 2), 4.0f / 3.0f),
              "toUv: non-finite neighbours treated as 0 during bilinear");
    }

    // 不合法的欄位：清空、不產生半張
    {
        FlatMv::Field f = baseField();
        f.gridW = 0;
        std::vector<uint16_t> h = {1, 2, 3};
        xrflat::toUv(f, h);
        check(h.empty(), "toUv: invalid grid clears output");
    }
}

// 照主機的節奏送影像，回傳每個顯示格畫面上的位置（以「內容的一張」為單位）。content＝內容 fps，host＝主機 fps，每張主機影像佔 2 格
struct Shown { std::vector<double> pos; int synth = 0, real = 0; };
static Shown play(xrflat::Cadence& c, double content, double host, int frames, double stopAt = 1e9)
{
    Shown out;
    int64_t prev = -1;
    const double slot = 90000.0 / (2.0 * host);
    for (int i = 0; i < frames; i++) {
        const double t = std::min(i / host, stopAt);
        const int64_t idx = static_cast<int64_t>(std::floor(t * content + 1e-6));
        const auto kind = idx == prev ? xrflat::Kind::Still : xrflat::Kind::Moving;
        prev = idx;
        // 主機的時戳是內容出現的時刻；格長的估計會微微抖動
        const int64_t pts = 500000 + static_cast<int64_t>(std::llround((kind == xrflat::Kind::Still ? t : idx / content) * 90000.0));
        const double est = slot * (1.0 + 0.0002 * ((i % 3) - 1));
        c.stamp(pts, true, static_cast<uint32_t>(i + 5000), est);
        const xrflat::Plan p = c.onFrame(kind, pts, true, static_cast<uint32_t>(i + 5000), i * 2, est);
        for (int s = 0; s < 2; s++) {
            const double push = p.draw ? xrflat::pushAt(p.lead, p.k, p.base + s) : 0.0;
            out.pos.push_back(static_cast<double>(idx) + push);
        }
        (p.draw ? out.synth : out.real)++;
    }
    return out;
}
static double worstBack(const std::vector<double>& v, size_t from)
{
    double w = 0.0;
    for (size_t i = std::max<size_t>(from, 1); i < v.size(); i++) {
        w = std::max(w, v[i - 1] - v[i]);
    }
    return w;
}

static void testCadence()
{
    {
        xrflat::Cadence c;
        const Shown r = play(c, 72, 72, 200);
        bool even = true;
        for (size_t i = 10; i < r.pos.size(); i++) {
            even = even && std::fabs(r.pos[i] - r.pos[i - 1] - 0.5) < 1e-3;
        }
        check(even && r.real == 0, "cadence: 72 in 72 moves half a frame every slot");
    }
    for (double fps : {66.0, 60.0, 55.0, 50.0}) {
        xrflat::Cadence c;
        const Shown r = play(c, fps, 72, 400);
        char b[96];
        std::snprintf(b, sizeof(b), "cadence: %.0f in 72 never steps back (worst %.3f)", fps, worstBack(r.pos, 100));
        check(worstBack(r.pos, 100) < 0.05 && r.real <= 4, b);
        double off = 0.0;
        for (size_t j = 200; j < r.pos.size(); j++) {
            off = std::max(off, std::fabs(r.pos[j] - r.pos[j - 1] - fps / 144.0));
        }
        std::snprintf(b, sizeof(b), "cadence: %.0f in 72 moves the same amount every slot (worst off by %.3f)", fps, off);
        check(off < 0.13, b);  // 66 fps 有一格碰到 kMaxPush
    }
    for (double fps : {40.0, 30.0, 24.0}) {
        xrflat::Cadence c;
        play(c, fps, 72, 100);
        check(c.slow(), "cadence: slow content is recognised");
        xrflat::Cadence c2;
        const Shown r = play(c2, fps, 72, 400);
        check(worstBack(r.pos, 60) == 0.0 && r.synth <= 16, "cadence: slow content is shown as it is");
    }
    {
        // 時間軸：60 fps 用 72 送時，時戳忽快忽慢，換成主機的節拍後每張固定兩格，少收一張也對得上；72 fps 照用主機的時戳
        xrflat::Cadence c;
        play(c, 60, 72, 100);
        check(c.repeats() && c.stamp(125003, true, 5100, 625.0) != 125003, "stamp: repeats are paced by the host's ticks");
        const int64_t a = c.stamp(125378, true, 5101, 625.0), b = c.stamp(129000, true, 5103, 625.0);
        check(b - a == 2500, "stamp: ticks follow the frame number");
        check(c.stamp(129500, false, 0, 625.0) == -1 && c.stamp(130000, false, 0, 625.0) == 130000, "stamp: no frame number falls back to the host time");
        xrflat::Cadence d;
        play(d, 72, 72, 100);
        check(!d.repeats() && d.stamp(125001, true, 100, 625.0) == 125001, "stamp: full rate content keeps the host time");
    }
    {
        // 停下來：平常沒有重複的內容，第一張重複就回到原畫面；60 fps 的最多多撐一張
        xrflat::Cadence a, b;
        const Shown ra = play(a, 72, 72, 120, 1.0), rb = play(b, 60, 72, 120, 1.0);
        check(std::fabs(ra.pos.back() - std::floor(ra.pos.back())) < 1e-9 && ra.real >= 46, "cadence: settles on the real image after a stop (72)");
        check(std::fabs(rb.pos.back() - std::floor(rb.pos.back())) < 1e-9 && rb.real >= 44, "cadence: settles on the real image after a stop (60)");
        check(b.period() == 0.0, "cadence: a long stop clears the learned pace");
    }
    {
        // 掉了幾張、不可信的向量：不接著推，也不把那一段算進週期
        xrflat::Cadence c;
        play(c, 60, 72, 100);
        const double before = c.period();
        check(!c.onFrame(xrflat::Kind::Other, 630000, true, 5100, 200, 625).draw, "cadence: unusable vector is not drawn");
        check(!c.onFrame(xrflat::Kind::Still, 631250, true, 5101, 202, 625).draw, "cadence: no push after an unusable vector");
        c.onFrame(xrflat::Kind::Moving, 660000, true, 5130, 260, 625);
        check(c.period() == before, "cadence: a lost stretch does not change the pace");
        check(!c.onFrame(xrflat::Kind::Moving, -1, false, 0, 262, 0).base, "cadence: unknown time and number are safe");
    }
}

// 遊戲每秒一百多張、主機送 72：每張都有新內容，偶爾重複一張、時戳抖動，中間主機還多送一張（節拍比時戳快一張）
static void testFastGame()
{
    xrflat::Cadence c;
    int64_t pts = 100000, at = 0;
    uint32_t no = 1;
    int real = 0, pushed = 0, offPace = 0;
    for (int i = 0; i < 720; i++) {
        const bool still = i % 74 == 20 || i % 74 == 24;
        pts += (i % 97 == 50 ? 300 : 1250) + (i % 3 - 1) * 90;
        const int64_t st = c.stamp(pts, true, no, 625.0);
        at += 2;
        const xrflat::Plan p = c.onFrame(still ? xrflat::Kind::Still : xrflat::Kind::Moving, pts, true, no++, at, 625.0);
        if (!still && i > 8) {
            real++;
            pushed += p.lead > 0.0f ? 1 : 0;
            offPace += p.draw && p.k > 0.42f && p.k <= 0.5f ? 0 : 1;
        }
        if (i > 8 && st != pts) {
            pushed++;
        }
    }
    check(real > 600 && pushed == 0, "fast game: real images are never pushed");
    check(offPace == 0, "fast game: every slot moves half a vector");
}

static void testBackgroundMoves()
{
    const auto field = [](int movingPct, float dx) {
        FlatMv::Field f;
        f.gridW = 20; f.gridH = 10; f.cell = 16; f.srcW = 320; f.srcH = 160;
        f.xy.assign(400u, 0.0f);
        for (int i = 0; i < 2 * movingPct; i++) {
            f.xy[static_cast<size_t>(i) * 2u] = dx;
        }
        return f;
    };
    check(xrflat::backgroundMoves(field(85, 40.0f), false), "background: camera turn (85% moves)");
    check(!xrflat::backgroundMoves(field(20, 40.0f), false), "background: a moving window on a still desktop");
    check(!xrflat::backgroundMoves(field(55, 40.0f), false) && xrflat::backgroundMoves(field(55, 40.0f), true), "background: keeps its last answer in between");
    check(!xrflat::backgroundMoves(field(100, 1.0f), false), "background: drift below 2 px does not count");
    check(!xrflat::backgroundMoves(field(100, std::numeric_limits<float>::quiet_NaN()), true), "background: NaN is not motion");
    check(!xrflat::backgroundMoves(FlatMv::Field(), true), "background: no field");
}

static void testHalf()
{
    check(xrflat::floatToHalf(0.0f) == 0x0000u, "half: 0");
    check(xrflat::floatToHalf(1.0f) == 0x3C00u, "half: 1.0");
    check(xrflat::floatToHalf(-2.0f) == 0xC000u, "half: -2.0");
    check(xrflat::floatToHalf(0.5f) == 0x3800u, "half: 0.5");
    check(xrflat::floatToHalf(std::numeric_limits<float>::infinity()) == 0x7C00u, "half: +Inf");
    check(xrflat::floatToHalf(-std::numeric_limits<float>::infinity()) == 0xFC00u, "half: -Inf");
    const uint16_t nanh = xrflat::floatToHalf(std::numeric_limits<float>::quiet_NaN());
    check((nanh & 0x7C00u) == 0x7C00u && (nanh & 0x3FFu) != 0, "half: NaN");
    check(halfToFloat(0x3C00u) == 1.0f && halfToFloat(0xC000u) == -2.0f, "half: test decoder round trip");
}

int main()
{
    testWantsSynth();
    testToUv();
    testCadence();
    testFastGame();
    testBackgroundMoves();
    testHalf();
    std::printf("%s (%d failed)\n", g_Fail == 0 ? "ALL PASS" : "FAILED", g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
