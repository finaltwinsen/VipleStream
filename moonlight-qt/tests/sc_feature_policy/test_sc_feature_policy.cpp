// §SC-HID-NOREPLY 單元測試：streaming/input/scfeaturepolicy.h（純邏輯）。跑法見同目錄 build.sh。
#include "../../app/streaming/input/scfeaturepolicy.h"

#include <cstdio>

using namespace ScFeaturePolicy;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); g_failures++; } } while (0)

int main()
{
    const uint32_t FULL = 100;

    // 1. 直連：0x87 連續兩次等滿沒有回應 → 第三次起短等
    {
        ReplyTracker t;
        CHECK(t.budgetMs(0x87, FULL, 0) == FULL);
        CHECK(!t.onNoReply(0x87, true, true, 100));
        CHECK(t.budgetMs(0x87, FULL, 100) == FULL);
        CHECK(t.onNoReply(0x87, true, true, 200));
        CHECK(t.noReplyExpected(0x87));
        CHECK(t.budgetMs(0x87, FULL, 201) == kShortMinMs);
        // 其他 type 不受影響
        CHECK(t.budgetMs(0x83, FULL, 201) == FULL);
        // 短等沒有回應不重置重試時鐘；到期用完整時間再試
        CHECK(!t.onNoReply(0x87, false, true, 200 + kReprobeMs - 1));
        CHECK(t.budgetMs(0x87, FULL, 200 + kReprobeMs - 1) == kShortMinMs);
        CHECK(t.budgetMs(0x87, FULL, 200 + kReprobeMs) == FULL);
        // 重試仍沒有回應：不重複回報「剛學到」，回到短等
        CHECK(!t.onNoReply(0x87, true, true, 300 + kReprobeMs));
        CHECK(t.budgetMs(0x87, FULL, 301 + kReprobeMs) == kShortMinMs);
        // 有一次回應就恢復，而且之後不再被學成沒有回應
        t.onReply(0x87, 14);
        CHECK(t.budgetMs(0x87, FULL, 302 + kReprobeMs) == FULL);
        for (int i = 0; i < 5; i++) CHECK(!t.onNoReply(0x87, true, true, 400 + kReprobeMs));
        CHECK(t.budgetMs(0x87, FULL, 401 + kReprobeMs) == FULL);
    }

    // 2. Puck：0x87 有回應，偶爾掉一次也維持完整時間
    {
        ReplyTracker t;
        t.onReply(0x87, 14);
        t.onNoReply(0x87, true, true, 10);
        t.onNoReply(0x87, true, true, 20);
        CHECK(t.budgetMs(0x87, FULL, 30) == FULL);
        // 有回應過的 type 等不到＝回應掉了，不能當成只有 ACK
        CHECK(t.answered(0x87) && !t.noReplyExpected(0x87));
        // 短等時間跟著本場最久的回應時間走，有上下限
        CHECK(t.shortBudgetMs() == 28);
        t.onNoReply(0xC1, true, true, 40);
        t.onNoReply(0xC1, true, true, 50);
        CHECK(!t.answered(0xC1) && t.budgetMs(0xC1, FULL, 60) == 28);
        t.onReply(0xDC, 77);
        CHECK(t.budgetMs(0xC1, FULL, 60) == kShortMaxMs);
    }

    // 3. 控制器睡著：不學
    {
        ReplyTracker t;
        for (uint32_t i = 0; i < 10; i++) CHECK(!t.onNoReply(0x83, true, false, i));
        CHECK(t.budgetMs(0x83, FULL, 20) == FULL);
    }

    // 4. 毫秒時鐘繞回、預算比短等還短、reset
    {
        ReplyTracker t;
        const uint32_t near = 0xFFFFFFF0u;
        t.onNoReply(0x81, true, true, near);
        t.onNoReply(0x81, true, true, near);
        CHECK(t.budgetMs(0x81, FULL, 5) == kShortMinMs);
        CHECK(t.budgetMs(0x81, 3, 5) == 3);
        t.reset();
        CHECK(t.budgetMs(0x81, FULL, 5) == FULL);
    }

    printf(g_failures ? "sc_feature_policy FAIL (%d)\n" : "sc_feature_policy PASS\n", g_failures);
    return g_failures ? 1 : 0;
}
