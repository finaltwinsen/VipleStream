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

static void testSlotK()
{
    auto self = [](double a, double b, double c, float want, const char* what) {
        const float got = xrflat::slotK(a, b, c);
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s: got %.6f want %.4f", what, static_cast<double>(got), static_cast<double>(want));
        check(std::fabs(got - want) < 1e-6f, buf);
    };
    self(1250.0, 1.0, 625.0, 0.5f, "slotK: normal half-rate host");
    self(2500.0, 2.0, 625.0, 0.5f, "slotK: client dropped one frame (pts and frame no both doubled)");
    self(2000.0, 1.0, 625.0, 0.3125f, "slotK: host slow / missed frame extended pts");
    self(5000.0, 1.0, 625.0, 0.125f, "slotK: clamped at min 0.125");
    self(10000.0, 1.0, 625.0, 0.125f, "slotK: below min clamped to 0.125");
    self(1000.0, 4.0, 1000.0, 0.5f, "slotK: above max clamped to 0.5");
    self(1000.0, 8.0, 1000.0, 0.5f, "slotK: frameDelta 8 usable");
    self(1000.0, 9.0, 1000.0, 0.5f, "slotK: frameDelta > 8 fallback 0.5");
    self(0.0, 1.0, 625.0, 0.5f, "slotK: zero pts fallback");
    self(-1000.0, 1.0, 625.0, 0.5f, "slotK: negative pts fallback");
    self(1000.0, 0.0, 625.0, 0.5f, "slotK: frameDelta 0 fallback");
    self(1000.0, 1.0, 0.0, 0.5f, "slotK: slot90 0 fallback");
    self(std::numeric_limits<double>::quiet_NaN(), 1.0, 625.0, 0.5f, "slotK: NaN pts fallback");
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
    testSlotK();
    testHalf();
    std::printf("%s (%d failed)\n", g_Fail == 0 ? "ALL PASS" : "FAILED", g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
