// §Q-RTT-PICK 的門檻測試。數字取自實際場次：WARP 平常 15 ms、出事後 190 ms；Tailscale 中繼約 100 ms。
#include "../../moonlight-common-c/moonlight-common-c/src/QuicRttPick.h"

#include <stdio.h>

static int g_fail, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL line %d  %s\n", __LINE__, #cond); } } while (0)

int main(void)
{
    // 恢復的路明顯比較快 → 換；還沒恢復、差不多、或不知道 → 不換
    CHECK(quicRttClearlyFaster(15, 100));
    CHECK(quicRttClearlyFaster(100, 190));
    CHECK(!quicRttClearlyFaster(190, 100));
    CHECK(!quicRttClearlyFaster(81, 100));
    CHECK(!quicRttClearlyFaster(1, 12));
    CHECK(!quicRttClearlyFaster(280, 320));
    CHECK(!quicRttClearlyFaster(0, 100));
    CHECK(!quicRttClearlyFaster(15, 0));
    // 兩個方向不可能同時成立，不會來回換
    for (int a = 1; a <= 400; a += 3) {
        for (int b = 1; b <= 400; b += 3) {
            CHECK(!(quicRttClearlyFaster((float)a, (float)b) && quicRttClearlyFaster((float)b, (float)a)));
        }
    }

    // 控制連線：連續慢滿 10 秒才搬；中間恢復就重算；搬過之後一分鐘內不再搬
    uint64_t since = 0;
    CHECK(!quicCtrlShouldMove(100, 190, 1000, 0, &since));
    CHECK(!quicCtrlShouldMove(100, 190, 10999, 0, &since));
    CHECK(quicCtrlShouldMove(100, 190, 11000, 0, &since));
    CHECK(!quicCtrlShouldMove(100, 110, 11500, 0, &since) && since == 0);
    CHECK(!quicCtrlShouldMove(100, 190, 12000, 0, &since));
    CHECK(!quicCtrlShouldMove(100, 190, 30000, 11000, &since));
    CHECK(quicCtrlShouldMove(100, 190, 71000, 11000, &since));

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
