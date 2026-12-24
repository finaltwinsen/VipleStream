// §IDR-RETRY-OPEN（moonlight-common-c 的 src/OpeningIdrRetry.h）的單元測試（純邏輯，不需要 Qt／SDL）。
//   bash moonlight-qt/tests/opening_idr_retry/build.sh
#include "../../moonlight-common-c/moonlight-common-c/src/OpeningIdrRetry.h"

#include <stdio.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void testIntervals(void) {
    // 300 -> 600 -> 1200 -> 1200 ...
    CHECK(oidrIntervalMs(0, false, 0) == 300);
    CHECK(oidrIntervalMs(1, false, 0) == 600);
    CHECK(oidrIntervalMs(2, false, 0) == 1200);
    CHECK(oidrIntervalMs(3, false, 0) == 1200);
    CHECK(oidrIntervalMs(30, false, 0) == 1200);
}

static void testRttFloor(void) {
    // rtt <= 100 ms 時下限不超過 300：行為和原本完全相同
    CHECK(oidrIntervalMs(0, true, 0) == 300);
    CHECK(oidrIntervalMs(0, true, 100) == 300);
    // 遠端：下限 2*rtt+100
    CHECK(oidrIntervalMs(0, true, 150) == 400);
    CHECK(oidrIntervalMs(0, true, 200) == 500);
    CHECK(oidrIntervalMs(1, true, 200) == 600);   // 600 > 500
    CHECK(oidrIntervalMs(2, true, 500) == 1200);  // 1200 > 1100
    CHECK(oidrIntervalMs(0, true, 1000) == 2100);
    // rtt 封頂 4000：上限 8100
    CHECK(oidrIntervalMs(0, true, 4000) == 8100);
    CHECK(oidrIntervalMs(0, true, 9000) == 8100);
}

static void testBaseAndDue(void) {
    // 正常開場：300 ms 前不要多要關鍵幀
    CHECK(!oidrDue(0, 0, 0, false, 0));
    CHECK(!oidrDue(299, 0, 0, false, 0));
    CHECK(oidrDue(300, 0, 0, false, 0));

    // 第一次重試送出後，下一次要再等 600 ms，之後 1200 ms 封頂
    CHECK(!oidrDue(899, 300, 1, false, 0));
    CHECK(oidrDue(900, 300, 1, false, 0));
    CHECK(!oidrDue(1799, 900, 2, false, 0));
    CHECK(oidrDue(2100, 900, 2, false, 0));
    CHECK(!oidrDue(3299, 2100, 3, false, 0));
    CHECK(oidrDue(3300, 2100, 3, false, 0));

    // 另一個來源在等待開始之後又送了一次請求：以那一次為基準
    CHECK(oidrBaseMs(1000, false, 0) == 1000);
    CHECK(oidrBaseMs(1000, true, 900) == 1000);   // 更早的請求不算
    CHECK(oidrBaseMs(1000, true, 1000) == 1000);
    CHECK(oidrBaseMs(1000, true, 1300) == 1300);
    CHECK(!oidrDue(1599, 1300, 0, false, 0));     // 等待之後的請求才算 300 ms
    CHECK(oidrDue(1600, 1300, 0, false, 0));

    // RTT 很長：300 ms 到了也先不重試
    CHECK(!oidrDue(499, 0, 0, true, 200));
    CHECK(oidrDue(500, 0, 0, true, 200));

    // 32 位元毫秒迴繞
    CHECK(oidrBaseMs(0xFFFFFF00u, true, 0x00000100u) == 0x00000100u);
    CHECK(!oidrDue(0xFFFFFF00u, 0xFFFFFE00u, 0, false, 0));
    CHECK(oidrDue(0x00000020u, 0xFFFFFEC0u, 0, false, 0));  // 差值 0x160 = 352 >= 300
}

static void testOnlyWhileOpening(void) {
    // 正常開場：解出 IDR 後就不再輪詢；VR／PyroWave 不適用
    CHECK(oidrShouldPoll(true, false, true));
    CHECK(!oidrShouldPoll(true, true, true));    // 已解出第一張
    CHECK(!oidrShouldPoll(true, false, false));  // 已收到 IDR NAL，正在重組
    CHECK(!oidrShouldPoll(false, false, true));  // VR／PyroWave
}

static void testNormalOpeningDoesNotAskAgain(void) {
    // 模擬：t=0 第一次請求，t=60 ms 收到並開始解 IDR，t=120 ms 解出第一張
    uint32_t waitStart = 0;
    unsigned retryCount = 0;
    uint32_t lastReq = 0;
    int requests = 1;
    uint32_t t;
    for (t = 0; t <= 120; t += 10) {
        bool decoded = t >= 120;
        bool waiting = t < 60;
        if (oidrShouldPoll(true, decoded, waiting)) {
            uint32_t base = oidrBaseMs(waitStart, true, lastReq);
            if (oidrDue(t, base, retryCount, false, 0)) {
                requests++;
                retryCount++;
                lastReq = t;
            }
        }
    }
    CHECK(requests == 1);

    // 反例：第一張缺了一段，t=300 ms 起依序重試（300、600、1200 封頂）
    waitStart = 0;
    retryCount = 0;
    lastReq = 0;
    requests = 1;
    uint32_t reqTimes[6] = {0};
    int reqN = 1;
    reqTimes[0] = 0;
    for (t = 0; t <= 3500; t += 10) {
        uint32_t base = oidrBaseMs(waitStart, true, lastReq);
        if (oidrDue(t, base, retryCount, false, 0)) {
            lastReq = t;
            retryCount++;
            requests++;
            if (reqN < 6) {
                reqTimes[reqN++] = t;
            }
        }
    }
    CHECK(reqTimes[1] == 300);
    CHECK(reqTimes[2] == 900);
    CHECK(reqTimes[3] == 2100);
    CHECK(reqTimes[4] == 3300);
    CHECK(requests > 1 && requests < 10);
}

int main(void) {
    testIntervals();
    testRttFloor();
    testBaseAndDue();
    testOnlyWhileOpening();
    testNormalOpeningDoesNotAskAgain();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
