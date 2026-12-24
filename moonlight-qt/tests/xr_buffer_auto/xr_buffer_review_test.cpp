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

void testIdleAndGenerationGap()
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
    check(a.wantShed(lastShown, newestAfterIdle, idleEnd, 1),
          "stale pre-idle shed window fires on resume after a gap");

    // generation 換掉時 seq 一樣連續增加；新的 current() 也可能拿舊的 shed 視窗判斷。
    xrbuf::AutoDepth g;
    g.reset(2);
    g.depth = 2;
    t = 60000000ull;
    lastShown = 600;
    for (int i = 0; i < 440; ++i) {
        const uint64_t shown = lastShown + 1;
        g.winUs = t - 1000;
        g.sinceUs = t - 1000;
        g.step(shown, lastShown, shown + 2, t, 1);
        lastShown = shown;
        t += kP;
    }
    check(g.wantShed(lastShown, lastShown + 3, t + kP, 1),
          "shed rule has no generation input and fires on the first new-generation frame");

    // 對照 xrvideo.cpp:4380-4384 的候選掃描：只檢查 c.generation != 0，沒比對最新世代。
    struct Pub {
        uint64_t seq;
        uint64_t generation;
        float aspect;
    };
    const std::vector<Pub> ring = {{13, 2, 1.0f}, {12, 1, 1.0f}, {11, 1, 1.0f}, {10, 1, 1.0f}};
    auto findInRing = [](const std::vector<Pub>& r, uint64_t want, bool checkGen, uint64_t newestGen) -> int {
        for (const Pub& c : r) {
            if (c.seq == want && c.aspect > 0.0f && c.generation != 0 && (!checkGen || c.generation == newestGen)) {
                return static_cast<int>(c.generation);
            }
        }
        return 0;
    };
    const uint64_t newestSeq = 13;  // 新世代剛發布第一張，上一格顯示 10，深度 2 想挑 11
    const uint64_t want = xrbuf::pick(10, newestSeq, 2);
    check(want == 11, "model: depth 2 wants seq 11 after new generation publish");
    check(findInRing(ring, want, false, 2) == 1, "model: current() scan returns an old-generation frame");
    check(findInRing(ring, want, true, 2) == 0, "model: adding c.generation == m_Published.generation rejects it");
}

void testRelatchPairingModel()
{
    // 照 xrcontext.cpp:6826-6845 的 push 與 6896-6906 的 pop 寫成的離線模型。
    struct Model {
        std::vector<uint32_t> mtp10s, age10s, s2d, d2r, r2g, g2l, l2p;
        bool lastWasRepeat = false;
        bool lastAgePushed = false;
        bool lastSegPushed = false;
        bool windowRolled = false;
        uint64_t lastSeq = 0;

        void onLatch(uint64_t seq, bool mtpOk, bool segOk)
        {
            lastAgePushed = false;
            lastSegPushed = false;
            windowRolled = false;
            if (seq == lastSeq) {
                lastWasRepeat = true;
                return;
            }
            lastWasRepeat = false;
            lastSeq = seq;
            if (mtpOk) {
                mtp10s.push_back(10000);
                age10s.push_back(10000);
                lastAgePushed = true;
                if (segOk) {
                    s2d.push_back(100);
                    d2r.push_back(200);
                    r2g.push_back(300);
                    g2l.push_back(400);
                    l2p.push_back(500);
                    lastSegPushed = true;
                }
            }
        }

        void roll10s()
        {
            mtp10s.clear();
            age10s.clear();
            s2d.clear();
            d2r.clear();
            r2g.clear();
            g2l.clear();
            l2p.clear();
            windowRolled = true;
        }

        void relatch(uint64_t seq, bool mtpOk, bool segOk, bool alsoPopMtp)
        {
            const bool rolled = windowRolled;
            if (lastAgePushed && !age10s.empty()) {
                age10s.pop_back();
            }
            if (lastSegPushed) {
                for (std::vector<uint32_t>* v : {&s2d, &d2r, &r2g, &g2l, &l2p}) {
                    if (!v->empty()) {
                        v->pop_back();
                    }
                }
            }
            if (alsoPopMtp && lastAgePushed && !rolled && !mtp10s.empty()) {
                mtp10s.pop_back();  // 建議修法：原本那張的 MTP 也要一起拿掉
            }
            onLatch(seq, mtpOk, segOk);
        }
    };

    Model m;
    m.onLatch(10, true, true);
    check(m.mtp10s.size() == 1 && m.s2d.size() == 1 && m.l2p.size() == 1, "model: first latch records MTP + 5 stages");
    m.relatch(11, true, true, false);
    check(m.mtp10s.size() == 2 && m.s2d.size() == 1 && m.d2r.size() == 1 && m.r2g.size() == 1 && m.g2l.size() == 1 &&
              m.l2p.size() == 1,
          "model: current relatch leaves the old frame in mtp10sUs (2 vs 1 segments)");
    check(m.age10s.size() == 1, "model: age10s is popped like the five stages");

    Model fixed;
    fixed.onLatch(10, true, true);
    fixed.relatch(11, true, true, true);
    check(fixed.mtp10s.size() == 1 && fixed.s2d.size() == 1, "model: popping mtp10sUs keeps samples paired");

    Model segMissing;
    segMissing.onLatch(10, false, false);
    segMissing.relatch(11, true, true, false);
    check(segMissing.mtp10s.size() == 1 && segMissing.s2d.size() == 1, "model: old no-MTP frame does not pollute the window");

    Model rolled;
    rolled.onLatch(10, true, true);
    rolled.roll10s();
    rolled.relatch(11, true, true, false);
    check(rolled.mtp10s.size() == 1 && rolled.s2d.size() == 1, "model: after a 10 s roll only the new frame is present");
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
    testIdleAndGenerationGap();
    testRelatchPairingModel();
    testOverflowAndWrap();
    printf(g_fail ? "RESULT FAIL (%d)\n" : "RESULT PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
