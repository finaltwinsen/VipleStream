// §UPSCALE-AUTO／§UPSCALE-RETEST 單元測試：放大器自動選檔（upscale_auto.h），不連 Qt／SDL。
// 開場的 GPU 尖峰不可讓放大器一路降檔；真的太慢時仍要降。
#include "streaming/video/ffmpeg-renderers/upscale_auto.h"

#include <cstdio>
#include <functional>

using namespace UpscaleAuto;

static int g_fail = 0;
#define CHECK(cond, ...)                                   \
    do {                                                   \
        if (!(cond)) {                                     \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                      \
            std::printf("\n");                             \
            g_fail++;                                      \
        }                                                  \
    } while (0)

static const Candidate kPlacebo[] = {
    { TIER_EWA_LANCZOS_CAS, "EWA Lanczos + CAS" },
    { TIER_SPLINE36_CAS, "Spline36 + CAS" },
    { TIER_CATMULL_ROM_CAS, "Catmull-Rom + CAS" },
    { TIER_CATMULL_ROM, "Catmull-Rom" },
    { TIER_BILINEAR, "bilinear" },
};
static const Candidate kD3D11[] = {
    { TIER_CATMULL_ROM_CAS, "Catmull-Rom + CAS" },
    { TIER_CATMULL_ROM, "Catmull-Rom" },
    { TIER_BILINEAR, "bilinear" },
};

// 跑 frames 幀，cost(第幾幀, 目前檔位) 回傳這一幀的 GPU 成本（ms）。
static int run(const Candidate* cands, int count, int fps, int frames,
               const std::function<double(int, int)>& cost)
{
    Selector s;
    s.configure(2 /* 品質 */, fps, cands, count, "test", true, false);
    s.notifyGeometry(1280, 720, 2560, 1440);
    for (int i = 0; i < frames; i++) {
        g_fakeTicksMs += (uint64_t)(1000 / fps);
        s.reportCost((uint64_t)(cost(i, s.currentTier()) * 1e6));
    }
    CHECK(!s.probing(), "still probing after %d frames", frames);
    return s.currentTier();
}

int main()
{
    // 1) 前 10 張 14 ms、之後 0.6 ms（預算 60 fps＝1.0 ms）：要留在 CAS 檔位。
    {
        auto spike = [](int i, int) { return i < 10 ? 14.0 : 0.6; };
        int t = run(kPlacebo, 5, 60, 600, spike);
        CHECK(t == TIER_EWA_LANCZOS_CAS, "placebo spike: tier=%s", tierName(t));
        t = run(kD3D11, 3, 60, 600, spike);
        CHECK(t == TIER_CATMULL_ROM_CAS, "d3d11 spike: tier=%s", tierName(t));
    }
    // 2) 一直 14 ms：要降到最低檔。
    {
        auto slow = [](int, int) { return 14.0; };
        int t = run(kPlacebo, 5, 60, 600, slow);
        CHECK(t == TIER_BILINEAR, "placebo always slow: tier=%s", tierName(t));
        t = run(kD3D11, 3, 60, 600, slow);
        CHECK(t == TIER_BILINEAR, "d3d11 always slow: tier=%s", tierName(t));
    }
    // 3) 最高檔真的太慢、下一檔夠快：複測一次後降一檔，不會多降。
    {
        auto tierCost = [](int, int tier) { return tier == TIER_EWA_LANCZOS_CAS ? 14.0 : 0.6; };
        int t = run(kPlacebo, 5, 60, 600, tierCost);
        CHECK(t == TIER_SPLINE36_CAS, "placebo top too slow: tier=%s", tierName(t));
    }
    // 4) 改解析度重新量測時，複測機會重新給一次。
    {
        Selector s;
        s.configure(2, 60, kD3D11, 3, "test", true, false);
        s.notifyGeometry(1280, 720, 2560, 1440);
        for (int round = 0; round < 2; round++) {
            if (round == 1) s.notifyGeometry(1920, 1080, 2560, 1440);
            for (int i = 0; i < 300; i++) {
                g_fakeTicksMs += 16;
                s.reportCost((uint64_t)((i < 10 ? 14.0 : 0.6) * 1e6));
            }
            CHECK(s.currentTier() == TIER_CATMULL_ROM_CAS && !s.probing(),
                  "geometry round %d: tier=%s", round, tierName(s.currentTier()));
        }
    }

    if (g_fail) {
        std::printf("upscale_auto_test: %d FAILED\n", g_fail);
        return 1;
    }
    std::printf("upscale_auto_test: all passed\n");
    return 0;
}
