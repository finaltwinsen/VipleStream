// §FRUC-VK-QUEUE：Vulkan 補幀送出佇列墊高時少送一張補幀（queue_pace.h）的單元測試。
// 不依賴 Qt／SDL／Vulkan，以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
#include "queue_pace.h"

#include <cstdio>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

using namespace PresentQueuePace;

static Conditions fifo(double hz = 120.5, double fps = 60.0, int presents = 2)
{
    Conditions c;
    c.interpolating = true;
    c.presentMode = PresentMode::Fifo;
    c.vrr = false;
    c.displayHz = hz;
    c.sourceFps = fps;
    c.presentsPerSourceFrame = presents;
    return c;
}

static int feed(Guard& g, const Conditions& c, int queued, double& nowMs, int windows)
{
    int fired = 0;
    for (int i = 0; i < windows * Guard::kWindow; ++i, nowMs += 1000.0 / 60.0) {
        fired += g.observe(c, queued, nowMs) ? 1 : 0;
    }
    return fired;
}

static void testApplies()
{
    const Conditions ok = fifo();
    CHECK(applies(ok));

    Conditions c = ok;
    c.interpolating = false;
    CHECK(!applies(c));

    c = ok;
    c.presentMode = PresentMode::Mailbox;
    CHECK(!applies(c));
    c.presentMode = PresentMode::Immediate;
    CHECK(!applies(c));
    c.presentMode = PresentMode::FifoRelaxed;
    CHECK(applies(c));

    c = ok;
    c.vrr = true;
    CHECK(!applies(c));

    // 螢幕更新率等於或低於串流送出張數：不套用
    c = ok;
    c.displayHz = 120.0;
    c.sourceFps = 60.0;
    c.presentsPerSourceFrame = 2;
    CHECK(!applies(c));
    c.displayHz = 119.88;
    CHECK(!applies(c));
    c.displayHz = 120.0 - 0.01;
    CHECK(!applies(c));
    c.displayHz = 119.0;
    CHECK(!applies(c));
    c.displayHz = 120.01;
    CHECK(applies(c));
    // 三倍：180 Hz 螢幕、60 fps 來源
    c = fifo(180.0, 60.0, 3);
    CHECK(!applies(c));
    c.displayHz = 180.01;
    CHECK(applies(c));

    c = ok;
    c.displayHz = 0.0;
    CHECK(!applies(c));
    c = ok;
    c.sourceFps = 0.0;
    CHECK(!applies(c));
    c = ok;
    c.presentsPerSourceFrame = 1;
    CHECK(!applies(c));
}

static void testEstimate()
{
    CHECK(estimateQueuedFromAcquire(0, 120.0, 4) == 0);
    CHECK(estimateQueuedFromAcquire(1000, 0.0, 4) == -1);
    // 120 Hz：一格 8333 us。小抖動不算，超過一格以上才開始算排隊。
    CHECK(estimateQueuedFromAcquire(1000, 120.0, 4) == 0);
    CHECK(estimateQueuedFromAcquire(3000, 120.0, 4) <= 1);
    CHECK(estimateQueuedFromAcquire(5000, 120.0, 4) == 1);
    CHECK(estimateQueuedFromAcquire(9000, 120.0, 4) == 1);
    CHECK(estimateQueuedFromAcquire(12500, 120.0, 4) == 2);
    CHECK(estimateQueuedFromAcquire(21000, 120.0, 4) == 3);
    CHECK(estimateQueuedFromAcquire(999999, 120.0, 4) == 4);
    CHECK(estimateQueuedFromAcquire(12500, 120.0, 1) == 1);
}

static void testNormalAndOccasional()
{
    double now = 1000.0;
    {
        // 正常節奏：已送出、還沒亮的是 0～1 張；不跳
        Guard g;
        int fired = 0;
        for (int i = 0; i < 300 * Guard::kWindow; ++i, now += 1000.0 / 60.0) {
            fired += g.observe(fifo(), i % 7 == 0 ? 1 : 0, now) ? 1 : 0;
        }
        CHECK(fired == 0);
        CHECK(g.lastMin() <= 1);
    }
    {
        // 偶爾一張慢（一個視窗內有一張 5）：最小值仍是 0，不跳
        Guard g;
        int fired = 0;
        for (int i = 0; i < 100 * Guard::kWindow; ++i, now += 1000.0 / 60.0) {
            fired += g.observe(fifo(), i % Guard::kWindow == 7 ? 5 : 0, now) ? 1 : 0;
        }
        CHECK(fired == 0);
    }
    {
        // 偶爾一整個視窗都稍慢一次，之後恢復：最小值 2，但隔好幾秒才出現、跳完就降，不連續跳
        Guard g;
        int fired = 0;
        for (int w = 0; w < 100; ++w) {
            const int queued = (w == 3) ? 3 : 0;
            fired += feed(g, fifo(), queued, now, 1);
        }
        CHECK(fired == 1);
    }
}

static void testLongTermBacklog()
{
    double now = 1000.0;
    {
        // 連續 30 張都墊高（>=2）才跳一次；跳完恢復正常就不再跳
        Guard g;
        int fired = 0;
        for (int i = 0; i < Guard::kWindow - 1; ++i) {
            CHECK(!g.observe(fifo(), 4, now));
            now += 1000.0 / 60.0;
        }
        CHECK(g.observe(fifo(), 4, now));
        now += 1000.0 / 60.0;
        fired++;
        for (int i = 0; i < 300 * Guard::kWindow; ++i, now += 1000.0 / 60.0) {
            fired += g.observe(fifo(), i % Guard::kWindow == 0 ? 1 : 0, now) ? 1 : 0;
        }
        CHECK(fired == 1);
        CHECK(g.threshold() == 2);
    }
    {
        // 三倍補幀也是每張來源畫面最多少送一張補幀（條件與倍率無關，只影響 planned presents）
        Guard g;
        const Conditions c = fifo(180.5, 60.0, 3);
        CHECK(feed(g, c, 3, now, 1) == 1);
        CHECK(feed(g, c, 0, now, 10) == 0);
    }
}

static void testDisabledConditions()
{
    double now = 1000.0;
    struct Case { Conditions c; };
    Conditions mailbox = fifo();
    mailbox.presentMode = PresentMode::Mailbox;
    Conditions immediate = fifo();
    immediate.presentMode = PresentMode::Immediate;
    Conditions vrr = fifo();
    vrr.vrr = true;
    Conditions equalHz = fifo(120.0, 60.0, 2);
    Conditions lowerHz = fifo(119.88, 60.0, 2);
    const Conditions cases[] = { mailbox, immediate, vrr, equalHz, lowerHz };
    for (const Conditions& c : cases) {
        Guard g;
        CHECK(feed(g, c, 4, now, 100) == 0);
        CHECK(g.lastMin() == -1);
    }
}

static void testSkipCap()
{
    double now = 1000.0;
    // 240 fps 來源、30 張一窗＝125 ms：沒有上限時一秒可能跳 8 次，這裡任一秒最多 2 次
    Guard g;
    const Conditions c = fifo(480.5, 240.0, 2);
    int fired = 0;
    double windowStart = now;
    int inSecond = 0;
    for (int i = 0; i < 240 * 5; ++i, now += 1000.0 / 240.0) {
        if (now - windowStart >= 1000.0) {
            CHECK(inSecond <= Guard::kMaxSkipsPerSec);
            inSecond = 0;
            windowStart = now;
        }
        const bool skip = g.observe(c, 4, now);
        if (skip) {
            fired++;
            inSecond++;
        }
    }
    CHECK(inSecond <= Guard::kMaxSkipsPerSec);
    CHECK(fired >= 1);
}

static void testBaselineLearning()
{
    double now = 1000.0;
    // 視窗合成讓平常值就是 2：少送沒用，學到門檻 3 之後不再一直誤跳
    Guard g;
    const int fired = feed(g, fifo(), 2, now, 200);
    CHECK(fired <= 2);
    CHECK(g.threshold() == 3);
    CHECK(feed(g, fifo(), 2, now, 50) == 0);
    // reset 後重新從門檻 2 學
    g.reset();
    CHECK(g.threshold() == 2);
    CHECK(g.lastMin() == -1);
}

static void testMinimizedRestore()
{
    double now = 1000.0;
    Guard g;
    const Conditions c = fifo();
    // 最小化前只累積了不完整的一段，還不足以判斷墊高
    for (int i = 0; i < Guard::kWindow - 5; ++i) {
        CHECK(!g.observe(c, 4, now));
        now += 1000.0 / 60.0;
    }
    // 最小化再還原：重新開始，不拿最小化前的資料接續
    g.reset();
    CHECK(g.lastMin() == -1);
    for (int i = 0; i < Guard::kWindow - 1; ++i) {
        CHECK(!g.observe(c, 0, now));
        now += 1000.0 / 60.0;
    }
    CHECK(!g.observe(c, 0, now));
    now += 1000.0 / 60.0;
    CHECK(feed(g, c, 0, now, 20) == 0);
    // 還原後真的又長期墊高，才重新跳一次
    CHECK(feed(g, c, 4, now, 1) == 1);
}

static void testInvalidQueueClearsWindow()
{
    double now = 1000.0;
    Guard g;
    const Conditions c = fifo();
    for (int i = 0; i < Guard::kWindow - 1; ++i) {
        CHECK(!g.observe(c, 4, now));
        now += 1000.0 / 60.0;
    }
    // 這一段快滿了，但這張不知道佇列深度：這一段不算，重新等滿一個視窗
    CHECK(!g.observe(c, -1, now));
    now += 1000.0 / 60.0;
    CHECK(!g.observe(c, 4, now));
    now += 1000.0 / 60.0;
    CHECK(feed(g, c, 4, now, 1) == 1);
}

int main()
{
    testApplies();
    testEstimate();
    testNormalAndOccasional();
    testLongTermBacklog();
    testDisabledConditions();
    testSkipCap();
    testBaselineLearning();
    testMinimizedRestore();
    testInvalidQueueClearsWindow();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
