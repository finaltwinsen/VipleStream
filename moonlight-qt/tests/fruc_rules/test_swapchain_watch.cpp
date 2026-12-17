// §SWAPCHAIN-WATCH 單元測試（swapchain_watch.h）：假時鐘，60 fps 的 renderFrame，檢查什麼時候會請 session 重建。
#include "check.h"
#include "swapchain_watch.h"

#include <cstdint>
#include <vector>

using namespace SwapchainWatch;

namespace {

constexpr uint64_t kFrameMs = 16;

struct Run {
    uint64_t now;
    Backoff* backoff;
    Watch watch;
    int recreates = 0;
    int failing = 0;
    int hiddenLogs = 0;
    int recovered = 0;
    uint64_t firstRecreateMs = 0;

    Run(uint64_t start, Backoff& b) : now(start), backoff(&b) {}

    void note(Event e)
    {
        switch (e) {
        case Event::Failing: failing++; break;
        case Event::Hidden: hiddenLogs++; break;
        case Event::Recovered: recovered++; break;
        case Event::Recreate:
            recreates++;
            if (!firstRecreateMs) {
                firstRecreateMs = now;
            }
            backoff->noteRecreate(now);
            break;
        case Event::Nothing: break;
        }
    }
    void fail(uint64_t ms, bool hidden)
    {
        for (const uint64_t end = now + ms; now < end; now += kFrameMs) {
            note(watch.onFailure(hidden, now, *backoff));
        }
    }
    void ok(uint64_t ms)
    {
        for (const uint64_t end = now + ms; now < end; now += kFrameMs) {
            note(watch.onPresented());
        }
    }
};

// 大小沒變、一直失效（顯示器休眠喚醒、換顯示模式）：寬限過後請求一次，之後不重複
void testStaleSameSize()
{
    Backoff b;
    Run r(100000, b);
    r.ok(2000);
    const uint64_t t0 = r.now;
    r.fail(5000, false);
    CHECK(r.failing == 1);
    CHECK(r.recreates == 1);
    CHECK(r.firstRecreateMs - t0 >= 500 && r.firstRecreateMs - t0 < 500 + 2 * kFrameMs);
    CHECK(r.watch.abandoned() && r.watch.requested());
}

// 視窗大小真的改變：session 幾十毫秒內就會重建（這個 renderer 被銷毀），這裡不搶著做
void testResizeHandledBySession()
{
    Backoff b;
    Run r(100000, b);
    r.ok(1000);
    r.fail(200, false);
    CHECK(r.recreates == 0);
    CHECK(r.failing == 1);
}

// 最小化十分鐘：surface 0×0，不請求、log 只寫一次；還原後仍失效才重建
void testMinimizeThenStillStale()
{
    Backoff b;
    Run r(100000, b);
    r.ok(1000);
    r.fail(600000, true);
    CHECK(r.recreates == 0);
    CHECK(r.hiddenLogs == 1);
    CHECK(!r.watch.abandoned());
    const uint64_t shown = r.now;
    r.fail(3000, false);
    CHECK(r.recreates == 1);
    CHECK(r.firstRecreateMs - shown >= 500);  // 寬限從看得到的時候起算，不是從最小化起算
}

// 最小化還原後舊的 swapchain 又能用：不重建
void testMinimizeThenRecovers()
{
    Backoff b;
    Run r(100000, b);
    r.ok(1000);
    r.fail(30000, true);
    r.fail(100, false);
    r.ok(1000);
    CHECK(r.recreates == 0);
    CHECK(r.recovered == 1);
    // 又壞一次要重新計時
    r.fail(300, false);
    CHECK(r.recreates == 0);
    r.fail(400, false);
    CHECK(r.recreates == 1);
}

// 斷斷續續失敗：中間有一張成功就重新算，不會累積成重建
void testIntermittent()
{
    Backoff b;
    Run r(100000, b);
    for (int i = 0; i < 200; ++i) {
        r.fail(320, false);
        r.ok(32);
    }
    CHECK(r.recreates == 0);
}

// 只拿到部分 image：不能再用。看得到就立刻請求；剛好在最小化時發生要等視窗回來
void testPartialAcquire()
{
    {
        Backoff b;
        Run r(100000, b);
        r.watch.abandon();
        r.note(r.watch.onFailure(false, r.now, b));
        CHECK(r.recreates == 1);
    }
    {
        Backoff b;
        Run r(100000, b);
        r.watch.abandon();
        r.fail(20000, true);
        CHECK(r.recreates == 0);
        CHECK(r.watch.abandoned() && !r.watch.requested());
        // 已經放棄：就算 present 回報成功也不能恢復使用
        CHECK(r.watch.onPresented() == Event::Nothing);
        CHECK(r.watch.abandoned());
        r.fail(100, false);
        CHECK(r.recreates == 1);
    }
}

// 顯示器睡著：每次重建出來的 renderer 又馬上失效。間隔要拉長，穩定之後再歸零
void testBackoffAcrossInstances()
{
    Backoff b;
    uint64_t now = 100000;
    std::vector<uint64_t> gaps;
    for (int i = 0; i < 6; ++i) {
        Run r(now, b);
        const uint64_t start = now;
        r.fail(20000, false);
        CHECK(r.recreates == 1);
        gaps.push_back(r.firstRecreateMs - start);
        now = r.firstRecreateMs + 800;  // 重建花的時間
    }
    CHECK(gaps[0] >= 500 && gaps[0] < 600);
    CHECK(gaps[1] >= 1000 && gaps[1] < 1100);
    CHECK(gaps[2] >= 3000 && gaps[2] < 3100);
    CHECK(gaps[3] >= 10000 && gaps[3] < 10100);
    CHECK(gaps[4] >= 10000 && gaps[4] < 10100);
    CHECK(gaps[5] >= 10000 && gaps[5] < 10100);

    // 部分 acquire 在短時間內重複發生也要拉開，不可以一直立刻重建
    {
        Run r(now, b);
        r.watch.abandon();
        r.fail(5000, false);
        CHECK(r.recreates == 0);
    }
    // 穩定 30 秒以上：下一次從頭算
    now += 60000;
    {
        Run r(now, b);
        const uint64_t start = now;
        r.fail(2000, false);
        CHECK(r.firstRecreateMs - start < 600);
    }
}

// acquire 照給、只有 present 回報失效的驅動：acquire 成功不算恢復（呼叫端只在 present 成功時呼叫 onPresented）
void testPresentOnlyFailure()
{
    Backoff b;
    Run r(100000, b);
    r.ok(500);
    r.fail(1000, false);
    CHECK(r.recreates == 1);
}

// 事件佇列滿、沒送出去：下一幀再試，不會因為已經標記而永遠停住
void testRequestRetry()
{
    Backoff b;
    Watch w;
    uint64_t now = 100000;
    Event e = Event::Nothing;
    while (e != Event::Recreate) {
        e = w.onFailure(false, now, b);
        now += kFrameMs;
    }
    w.requestFailed();
    CHECK(!w.requested());
    CHECK(w.onFailure(false, now, b) == Event::Recreate);
    CHECK(w.onFailure(false, now + kFrameMs, b) == Event::Nothing);
}

// 開機不久（時間值很小）也要能正常計時
void testSmallClock()
{
    Backoff b;
    Run r(0, b);
    r.fail(400, false);
    CHECK(r.recreates == 0);
    r.fail(400, false);
    CHECK(r.recreates == 1);
}

} // namespace

int main()
{
    testStaleSameSize();
    testResizeHandledBySession();
    testMinimizeThenStillStale();
    testMinimizeThenRecovers();
    testIntermittent();
    testPartialAcquire();
    testBackoffAcrossInstances();
    testPresentOnlyFailure();
    testRequestRetry();
    testSmallClock();
    return report("swapchain_watch");
}
