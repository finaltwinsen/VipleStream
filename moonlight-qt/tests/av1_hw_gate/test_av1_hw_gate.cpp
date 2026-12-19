// §AV1-HW-GATE 的獨立測試：只有證據完整時才判定「沒有 AV1 硬解」。
#include "av1hwgate.h"
#include <cstdio>

using namespace Av1HwGate;

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("  FAIL line %d: %s\n", __LINE__, #c); fails++; } else { std::printf("  ok   %s\n", #c); } } while (0)

int main()
{
    const uint32_t NV = kVendorNvidia, INTEL = 0x8086, AMD = 0x1002;
    const Gpu turing{NV, 620, true, false};   // GTX 1660 Ti：能解 HEVC、沒有 AV1
    const Gpu ampere{NV, 620, true, true};
    const Gpu oldDriver{NV, 535, true, false};
    const Gpu noVideo{NV, 620, false, false};
    const Gpu radeon{AMD, 100, true, false};

    CHECK(nvidiaDriverMajor((620u << 22) | (85u << 14)) == 620);

    CHECK(provesNoAv1({turing}, {NV}));
    CHECK(provesNoAv1({turing, turing}, {NV, NV}));

    CHECK(!provesNoAv1({ampere}, {NV}));
    CHECK(!provesNoAv1({turing, ampere}, {NV, NV}));      // 有一張能解就要實測
    CHECK(!provesNoAv1({oldDriver}, {NV}));               // 舊驅動沒有這個擴充，不代表不能解
    CHECK(!provesNoAv1({noVideo}, {NV}));                 // 影片擴充整組沒開
    CHECK(!provesNoAv1({radeon}, {AMD}));                 // 別家走 VAAPI，Vulkan 看不準
    CHECK(!provesNoAv1({turing, radeon}, {NV, AMD}));
    CHECK(!provesNoAv1({turing}, {NV, INTEL}));           // 內顯沒裝 Vulkan 驅動，VAAPI 可能解得了
    CHECK(!provesNoAv1({turing}, {NV, NV}));              // Vulkan 少列一張
    CHECK(!provesNoAv1({turing}, {0}));                   // vendor 讀不到
    CHECK(!provesNoAv1({}, {NV}));
    CHECK(!provesNoAv1({turing}, {}));

    std::printf(fails ? "FAILED %d\n" : "ALL OK\n", fails);
    return fails ? 1 : 0;
}
