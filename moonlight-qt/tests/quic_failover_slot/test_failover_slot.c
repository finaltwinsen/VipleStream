// §REVIEW-1213 H25：MP-QUIC failover 促升 slot 0 後不可被 FALSE-POSITIVE
// 區塊降回 backup。這裡用 QuicFailoverPolicy.h 的規則，重演審查報告的情境：
//   1. slot 0（primary）故障 → failover 促升 slot 1。
//   2. slot 0 恢復，以 standby 身份等 REGAIN。
//   3. slot 1 也故障 → failover 促升 slot 0。
//   4. 下一輪 slot 0 健康 → §Q-FALSE-POSITIVE-FAILBACK 不可降級 slot 0。
#include <stdio.h>
#include "QuicFailoverPolicy.h"

typedef struct { int standby; } SF;

static int g_fail = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_fail++; } } while (0)

// 對應 QuicTransport.c 裡 slot 0 健康時的 FALSE-POSITIVE 區塊
static void false_positive_block(SF *sf, int count, int *failoverSlot)
{
    if (*failoverSlot >= 0) {
        if (quicFalsePositiveShouldDemote(*failoverSlot, count))
            sf[*failoverSlot].standby = 1;
        *failoverSlot = -1;
    }
}

int main(void)
{
    SF sf[3] = { { 0 }, { 1 }, { 1 } };
    int failoverSlot = -1;

    // 1. slot 0 故障，促升 slot 1
    sf[0].standby = 1;
    sf[1].standby = 0;
    failoverSlot = quicFailoverSlotAfterPromote(1);
    CHECK(failoverSlot == 1, "促升 slot 1 要記成 failover");

    // 3. slot 1 故障，促升 slot 0（primary 回歸）
    sf[1].standby = 1;
    sf[0].standby = 0;
    failoverSlot = quicFailoverSlotAfterPromote(0);
    CHECK(failoverSlot == -1, "促升 slot 0 是 primary 回歸，failover 狀態要清成 -1");

    // 4. slot 0 健康的那一輪
    false_positive_block(sf, 3, &failoverSlot);
    CHECK(sf[0].standby == 0, "slot 0 不可被自己的 FALSE-POSITIVE 區塊降回 backup");
    CHECK(failoverSlot == -1, "failover 狀態要是 -1");

    // 舊程式碼的值（failoverSlot == 0）殘留時，區塊本身也不可降級 slot 0
    failoverSlot = 0;
    false_positive_block(sf, 3, &failoverSlot);
    CHECK(sf[0].standby == 0, "failoverSlot == 0 殘留時也不可降級 slot 0");
    CHECK(failoverSlot == -1, "殘留值要被清掉");

    // 一般的假性 failover：slot 2 被促升、slot 0 其實健康 → 降級 slot 2
    sf[2].standby = 0;
    failoverSlot = quicFailoverSlotAfterPromote(2);
    false_positive_block(sf, 3, &failoverSlot);
    CHECK(sf[2].standby == 1, "假性 failover 時要把 slot 2 降回 backup");

    // 超出範圍的值不可拿來索引
    CHECK(!quicFalsePositiveShouldDemote(3, 3), "slot == count 不可降級");
    CHECK(!quicFalsePositiveShouldDemote(-1, 3), "-1 不可降級");
    CHECK(quicFailoverSlotAfterPromote(-1) == -1, "-1 維持 -1");

    if (g_fail) {
        printf("quic_failover_slot: %d 項失敗\n", g_fail);
        return 1;
    }
    printf("quic_failover_slot: PASS\n");
    return 0;
}
