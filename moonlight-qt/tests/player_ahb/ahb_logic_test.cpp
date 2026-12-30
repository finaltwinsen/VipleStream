// Quest 影片播放器 AHB 路徑純邏輯的單元測試（playerahb.h，只用標準函式庫）。
// 跑法：bash moonlight-qt/tests/player_ahb/run.sh
#include "streaming/player/playerahb.h"

#include <cstdio>

using namespace playerahb;

namespace {

int g_Failed = 0;
int g_Checks = 0;

#define CHECK(cond) \
    do { \
        g_Checks++; \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_Failed++; \
        } \
    } while (0)

Expectation expAt(int serial, int64_t pts)
{
    Expectation e;
    e.serial = serial;
    e.pts = pts;
    e.bestEffort = pts;
    return e;
}

void testBudget()
{
    // maxImages 必須比「佇列＋解碼手上＋mailbox＋render 正在畫」多至少一個（生產者那一格）
    CHECK(maxImagesForQueue(4) == 8);
    CHECK(maxImagesForQueue(0) == 4);
    CHECK(maxImagesForQueue(4) > 4 + 1 + 1 + 1);
    CHECK(producerHasSlot(7, maxImagesForQueue(4)));
    CHECK(!producerHasSlot(8, maxImagesForQueue(4)));
    CHECK(!producerHasSlot(9, maxImagesForQueue(4)));
}

void testWaitPolicy()
{
    CHECK(waitMsFor(true) == kFirstWaitMs);
    CHECK(waitMsFor(false) == kWaitMs);
    CHECK(kFirstWaitMs > kWaitMs);
    CHECK(kWaitMs > 0);
    // 第一張都沒拿到就退；成功過要連續逾時夠多次
    CHECK(shouldFallBack(1, false));
    CHECK(!shouldFallBack(1, true));
    CHECK(!shouldFallBack(kMaxTimeoutRun - 1, true));
    CHECK(shouldFallBack(kMaxTimeoutRun, true));
}

void testColorGate()
{
    CHECK(ahbColorOk(kSpcBt709));
    CHECK(ahbColorOk(kSpcUnspecified));
    CHECK(ahbColorOk(kSpcSmpte170M));
    CHECK(ahbColorOk(kSpcBt470Bg));
    CHECK(!ahbColorOk(kSpcRgb));
    CHECK(!ahbColorOk(9));   // BT.2020 non-constant luminance
    CHECK(!ahbColorOk(10));  // BT.2020 constant luminance
    CHECK(!ahbColorOk(14));  // ICTCP
    CHECK(!ahbColorOk(7));   // 未知值也不開
}

void testFifoPairing()
{
    Pairing p;
    const uint64_t a = p.release(expAt(0, 100));
    const uint64_t b = p.release(expAt(0, 200));
    const uint64_t c = p.release(expAt(0, 300));
    CHECK(p.pending() == 3);
    const auto ea = p.acquire();
    const auto eb = p.acquire();
    const auto ec = p.acquire();
    CHECK(ea.has_value() && ea->id == a && ea->pts == 100);
    CHECK(eb.has_value() && eb->id == b && eb->pts == 200);
    CHECK(ec.has_value() && ec->id == c && ec->pts == 300);
    CHECK(!p.acquire().has_value());
    CHECK(p.empty());
}

void testDuplicatePts()
{
    // 兩張 pts 相同（例如 VFR 或時間戳被截斷）：靠順序配，不靠 pts，兩張分得清
    Pairing p;
    const uint64_t a = p.release(expAt(0, 100));
    const uint64_t b = p.release(expAt(0, 100));
    CHECK(a != b);
    const auto ea = p.acquire();
    const auto eb = p.acquire();
    CHECK(ea.has_value() && ea->id == a);
    CHECK(eb.has_value() && eb->id == b);
}

void testDroppedMiddle()
{
    // 中間一張逾時放棄：它晚到時取出丟掉，後面那張還是配到自己的影像（不錯位成放棄那張的畫面）
    Pairing p;
    p.release(expAt(0, 100));
    const uint64_t dropped = p.release(expAt(0, 200));
    p.release(expAt(0, 300));
    p.drop(dropped);
    const auto ea = p.acquire();
    CHECK(ea.has_value() && classify(*ea, 0) == AcquireAction::Deliver && ea->pts == 100);
    const auto eb = p.acquire();
    CHECK(eb.has_value() && classify(*eb, 0) == AcquireAction::DiscardDropped && eb->pts == 200);
    const auto ec = p.acquire();
    CHECK(ec.has_value() && classify(*ec, 0) == AcquireAction::Deliver && ec->pts == 300);
}

void testSeekLateImage()
{
    // seek 之後舊世代的影像才到：要丟掉，不可以顯示（position 已經是新的一段了）
    Pairing p;
    p.release(expAt(3, 100));
    const uint64_t fresh = p.release(expAt(4, 500));
    const auto old = p.acquire();
    CHECK(old.has_value() && classify(*old, 4) == AcquireAction::DiscardStale);
    const auto cur = p.acquire();
    CHECK(cur.has_value() && cur->id == fresh && classify(*cur, 4) == AcquireAction::Deliver);

    // 放棄過的舊世代：dropped 優先判（兩邊都是要丟的，原因不重要）
    Expectation both = expAt(3, 100);
    both.dropped = true;
    CHECK(classify(both, 4) == AcquireAction::DiscardDropped);
}

void testDropUnknownAndReset()
{
    Pairing p;
    const uint64_t a = p.release(expAt(0, 100));
    p.drop(a + 1000);  // 不存在的流水號：不動隊裡任何一筆
    CHECK(p.pending() == 1);
    const auto ea = p.acquire();
    CHECK(ea.has_value() && classify(*ea, 0) == AcquireAction::Deliver);
    p.release(expAt(0, 200));
    p.reset();
    CHECK(p.empty());
    CHECK(!p.acquire().has_value());
    // reset 之後流水號不能跟 reset 前的撞（drop 會用流水號找人）
    const uint64_t b = p.release(expAt(0, 300));
    CHECK(b != a);
}

void testReleaseClearsDroppedFlag()
{
    // 呼叫端給的 Expectation 若帶著 dropped=true（不該發生），release 時要清掉：
    // 這一張是剛釋放的，還沒逾時過
    Pairing p;
    Expectation e = expAt(0, 100);
    e.dropped = true;
    p.release(e);
    const auto got = p.acquire();
    CHECK(got.has_value() && !got->dropped && classify(*got, 0) == AcquireAction::Deliver);
}

}  // namespace

int main()
{
    testBudget();
    testWaitPolicy();
    testColorGate();
    testFifoPairing();
    testDuplicatePts();
    testDroppedMiddle();
    testSeekLateImage();
    testDropUnknownAndReset();
    testReleaseClearsDroppedFlag();
    std::printf("ahb_logic_test: %d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
