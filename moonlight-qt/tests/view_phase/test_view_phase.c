// §VIEW-PHASE：moonlight-common-c 的 src/ViewPhase.h（0x5515 的編碼與 1% 判定）單元測試。
//   bash moonlight-qt/tests/view_phase/run.sh
#include "../../moonlight-common-c/moonlight-common-c/src/ViewPhase.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void testEncodeLayout(void)
{
    uint8_t out[VIPLE_VIEW_PHASE_WIRE_SIZE + 2];
    memset(out, 0xEE, sizeof(out));
    viewPhaseEncode(true, 0x01020304u, 2500, 3900, 16667, 6000, 60, out);

    CHECK(VIPLE_VIEW_PHASE_WIRE_SIZE == 28);
    CHECK(VIPLE_VIEW_PHASE_PTYPE == 0x5515);
    CHECK(out[0] == 1); // 版本
    CHECK(out[1] == 1); // 啟用
    CHECK(out[2] == 0 && out[3] == 0);
    CHECK(out[4] == 0x04 && out[5] == 0x03 && out[6] == 0x02 && out[7] == 0x01);
    CHECK(out[8] == 0xC4 && out[9] == 0x09 && out[10] == 0 && out[11] == 0); // 2500
    CHECK(out[16] == 0x1B && out[17] == 0x41 && out[18] == 0 && out[19] == 0); // 16667
    CHECK(out[20] == 0x70 && out[21] == 0x17 && out[22] == 0 && out[23] == 0); // 6000
    CHECK(out[24] == 60 && out[25] == 0);
    CHECK(out[26] == 0 && out[27] == 0);
    // 不可以寫超過版面
    CHECK(out[VIPLE_VIEW_PHASE_WIRE_SIZE] == 0xEE);

    // 停用那則：狀態 0，等待與樣本都是呼叫端給的（pacer 都給 0）
    memset(out, 0xEE, sizeof(out));
    viewPhaseEncode(false, 7, 0, 0, 16667, 6000, 0, out);
    CHECK(out[1] == 0);
    CHECK(out[4] == 7 && out[5] == 0);
    CHECK(out[8] == 0 && out[12] == 0);
    CHECK(out[24] == 0 && out[25] == 0);
}

static void testFpsWithin1Percent(void)
{
    CHECK(viewPhaseFpsWithin1Percent(60, 60));
    CHECK(!viewPhaseFpsWithin1Percent(60, 59));  // 差 1×100=100 > 59，超過 1%
    CHECK(viewPhaseFpsWithin1Percent(120, 119)); // 1×100=100 ≤ 119
    CHECK(!viewPhaseFpsWithin1Percent(60, 30));  // 半速要補幀的場次不調
    CHECK(!viewPhaseFpsWithin1Percent(60, 120));
    CHECK(!viewPhaseFpsWithin1Percent(0, 60));
    CHECK(!viewPhaseFpsWithin1Percent(60, 0));
    CHECK(!viewPhaseFpsWithin1Percent(-60, 60));
}

int main(void)
{
    testEncodeLayout();
    testFpsWithin1Percent();
    printf("view_phase: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
