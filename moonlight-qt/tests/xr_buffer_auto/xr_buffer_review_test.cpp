// §VR-BUFFER-SHED／§VR-MTP-SPLIT 審查的純邏輯測試（不連 Qt／SDL／OpenXR）。
// xrbuf::AutoDepth 與 refill_watch_t 是真的產品標頭／實作；XrVideo 與 XrContext 的部分是照原始碼順序
// 寫成的離線模型，用來固定「現在行為」的推演，不是編譯產品程式。
#include "../../app/streaming/xr/xrbufferauto.h"
#include "../../../Sunshine/src/vr/vr_latch.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
constexpr uint64_t kP = 6944;  // 144 Hz（µs，整數近似）
int g_fail = 0;

void check(bool ok, const char* what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_fail += ok ? 0 : 1;
}

void testDepthRoundTrip()
{
    // 2 → 1 的那一步：照 xrbufferauto.h step()，先跑 shed 追蹤，再判斷要退回 1。
    xrbuf::AutoDepth a;
    a.reset(2);
    a.depth = 2;
    const uint64_t t0 = 10000000ull;
    a.winUs = t0 - 31000000ull;  // 30 秒視窗到了
    a.sinceUs = t0 - 61000000ull;  // 切換後已住滿 60 秒
    a.starve = 0;
    check(a.step(101, 100, 103, t0, 1), "depth 2 drops to 1 after dwell");
    check(a.depth == 1, "depth is 1 after down transition");
    check(a.shedWinUs == t0 && a.shedN == 1 && a.shedLag2 == 1,
          "shed tracker is left populated on the transition step itself");

    // 下一格深度 1：step 的 else 會 resetShed；連續重複把 starve 推到 10 升回 2。
    uint64_t t = t0 + kP;
    a.step(101, 101, 103, t, 1);
    check(a.shedWinUs == 0 && a.shedN == 0 && a.shedLag2 == 0, "next depth-1 step clears shed state");
    int guard = 0;
    while (a.depth == 1 && guard++ < 20) {
        t += kP;
        a.step(101, 101, 103, t, 1);
    }
    check(a.depth == 2, "ten starved frames bring depth back to 2");
    check(a.shedWinUs == 0 && a.shedN == 0 && a.shedLag2 == 0, "no shed counter remains after going up to depth 2");

    // 回到深度 2 後必須重新累積滿 3 秒（而且八成落後 2 張）才會再跳。
    const uint64_t upAt = t;
    uint64_t lastShown = 101;
    uint64_t firstShedAt = 0;
    for (int i = 1; i <= 500 && firstShedAt == 0; ++i) {
        const uint64_t now = upAt + static_cast<uint64_t>(i) * kP;
        const uint64_t shown = lastShown + 1;
        const uint64_t newest = shown + 2;
        if (a.wantShed(lastShown, newest, now, 1)) {
            firstShedAt = now;
            break;
        }
        a.step(shown, lastShown, newest, now, 1);
        lastShown = shown;
    }
    check(firstShedAt != 0 && firstShedAt - upAt >= xrbuf::AutoDepth::kShedUs,
          "after re-entering depth 2 the shed window starts from zero (3 s)");
    check(a.sheds == 1 && a.ups == 1 && a.downs == 1, "lifetime counters only count real transitions/sheds");
}

void testHalfRateAndSynthClear()
{
    xrbuf::AutoDepth a;
    a.reset(2);
    a.depth = 2;
    uint64_t t = 20000000ull;
    uint64_t lastShown = 200;
    for (int i = 0; i < 440; ++i) {
        const uint64_t shown = lastShown + 1;
        a.step(shown, lastShown, shown + 2, t, 1);
        lastShown = shown;
        t += kP;
    }
    check(a.shedWinUs != 0 && a.shedN > 0, "full-rate lag-2 running fills the shed tracker");
    check(!a.wantShed(lastShown, lastShown + 3, t, 2), "half-rate (div=2) never asks to shed");
    a.step(lastShown + 1, lastShown, lastShown + 3, t + kP, 2);
    check(a.shedWinUs == 0 && a.shedN == 0 && a.shedLag2 == 0, "first half-rate step clears the shed tracker");

    // 再塞回一段完整的 shed 視窗，模擬補幀切回緩衝時 m_BufDepth=0 → reset()。
    a.depth = 2;
    a.sinceUs = t;
    a.starve = 0;
    lastShown = 500;
    for (int i = 0; i < 440; ++i) {
        a.winUs = t - 1000;
        const uint64_t shown = lastShown + 1;
        a.step(shown, lastShown, shown + 2, t, 1);
        lastShown = shown;
        t += kP;
    }
    check(a.shedWinUs != 0, "shed tracker populated again before synth-style reset");
    a.reset(2);
    check(a.depth == 1 && a.shedWinUs == 0 && a.shedN == 0 && a.shedLag2 == 0,
          "reset() (used when synth returns to buffered mode) clears depth and shed state");
    check(a.sheds == 0, "reset() keeps the lifetime shed count (not part of the rule)");
}

void testIdleGap()
{
    // 閒置時 frame thread 不呼叫 current()（shouldRender=false），所以 step() 不會被呼叫；
    // 回到顯示後同一個 wantShed 會把休息時間算進 now - shedWinUs。
    xrbuf::AutoDepth a;
    a.reset(2);
    a.depth = 2;
    uint64_t t = 30000000ull;
    uint64_t lastShown = 300;
    for (int i = 0; i < 440; ++i) {
        const uint64_t shown = lastShown + 1;
        a.winUs = t - 1000;   // 不讓中途觸發 30 秒視窗的深度判斷（只測 shed）
        a.sinceUs = t - 1000;
        a.step(shown, lastShown, shown + 2, t, 1);
        lastShown = shown;
        t += kP;
    }
    const uint64_t idleEnd = t + 5000000ull;
    const uint64_t newestAfterIdle = lastShown + 20;
    xrbuf::AutoDepth stale = a;
    check(stale.wantShed(lastShown, newestAfterIdle, idleEnd, 1), "without a reset the pre-idle window would fire on resume");
    a.resetShed();  // XrVideo::setDisplayIdle(false) 恢復顯示時呼叫
    check(!a.wantShed(lastShown, newestAfterIdle, idleEnd, 1), "resume starts counting from zero");

    // 短於 1 秒的畫面隱藏（還不會觸發 setDisplayIdle）：恢復時若沒清，2.9 秒的視窗加上 0.2 秒休息就會立刻跳張。
    // XrVideo::resetBufferShed() 在第一格沒有呼叫 current() 時就清掉。
    xrbuf::AutoDepth b;
    b.reset(2);
    b.depth = 2;
    uint64_t bt = 40000000ull;
    uint64_t bl = 400;
    for (int i = 0; i < 418; ++i) {  // 約 2.9 秒
        b.step(bl + 1, bl, bl + 3, bt, 1);
        bl++;
        bt += kP;
    }
    check(b.shedWinUs != 0, "short hide: window accumulated before hiding");
    const uint64_t shortResume = bt + 200000ull;
    xrbuf::AutoDepth noReset = b;
    check(noReset.wantShed(bl, bl + 3, shortResume, 1),
          "short hide without reset would fire on the first frame back");
    b.resetShed();  // XrVideo::resetBufferShed() 在第一次沒有 current() 的那一格呼叫
    check(!b.wantShed(bl, bl + 3, shortResume, 1), "short hide: reset clears the half-counted window");
}

// 跳完很快又要跳：等待時間加倍；隔夠久就還原
void testRepeatBackoff()
{
    using A = xrbuf::AutoDepth;
    A a;
    a.reset(2);
    a.depth = 2;
    uint64_t t = 10000000ull, seq = 300;
    auto waitForShed = [&]() {
        const uint64_t from = t;
        for (int i = 0; i < 20000; ++i) {
            a.winUs = a.sinceUs = t - 1000;  // 只測 shed，不讓 30 秒的深度判斷介入
            if (a.wantShed(seq, seq + 3, t, 1)) {
                a.resetShed();
                return t - from;
            }
            a.step(seq + 1, seq, seq + 3, t, 1);
            seq++;
            t += kP;
        }
        return uint64_t(0);
    };
    auto near = [](uint64_t v, uint64_t want) { return v >= want && v < want + 100000ull; };
    check(near(waitForShed(), A::kShedUs), "first drop after 3 s");
    check(near(waitForShed(), A::kShedUs * 2), "a drop soon after needs 6 s");
    check(near(waitForShed(), A::kShedUs * 4), "then 12 s");
    waitForShed();
    check(near(waitForShed(), A::kShedMaxUs) && near(waitForShed(), A::kShedMaxUs), "capped at 48 s");
    t += A::kShedAgainUs;
    check(near(waitForShed(), A::kShedUs), "back to 3 s after two quiet minutes");
}

void testOverflowAndWrap()
{
    const double days = 4294967296.0 / (144.0 * 86400.0);
    check(days > 340.0 && days < 350.0, "uint32 lag totals wrap after about 345 days at 144 Hz");

    vr::latch::refill_watch_t w;
    check(!w.on_report(0xfffffff0u, 0xfffffff0u, 1000000000ll), "wrap: first report seeds");
    check(!w.on_report(0xfffffff5u, 0xfffffff5u, 2000000000ll), "wrap: small delta before wrap");
    check(!w.on_report(10u, 20u, 3000000000ll), "wrap: lower totals are treated as a reset");
    check(w.last_lag1() == 0 && w.last_lag0() == 0, "wrap: reset clears the delta to zero");
    check(!w.on_report(10u, 164u, 4000000000ll), "wrap: first empty second after reset");
    check(w.on_report(10u, 308u, 5000000000ll), "wrap: two empty seconds after reset request refill again");
}

}  // namespace

int main()
{
    testDepthRoundTrip();
    testHalfRateAndSynthClear();
    testIdleGap();
    testRepeatBackoff();
    testOverflowAndWrap();
    printf(g_fail ? "RESULT FAIL (%d)\n" : "RESULT PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
