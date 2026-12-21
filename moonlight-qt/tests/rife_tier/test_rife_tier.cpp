// §RIFE-TIER-BLIND 單元測試（rifetierpolicy.h）：RIFE 太慢時整場改用一般補幀的判定。
// Sim 照 vkfruc.cpp 的用法跑：60 筆的環、每幀判一次、Remeasure／DemoteToT2 時清空樣本。
#include "rifetierpolicy.h"

#include <cstdio>

using namespace RifeTierPolicy;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

constexpr double kBudget60 = 1000.0 / 60.0;
constexpr double kBudget30 = 1000.0 / 30.0;
// 60 fps 下「明顯太慢」與「放得下」的代表值：門檻是預算的 0.90＝15 ms
constexpr double kSlow60 = 24.0;   // GTX 1660 Ti 推論 256 的實測範圍內
constexpr double kFits60 = 13.8;   // QUALITY 檔位的設計值：docs/J.3.e.X_path_b.md，RTX 3060 筆電版推論 256x128 的五段 GPU 時間合計，
                                   // 60 fps 來源顯示 124 fps、沒有掉格。餵進來的口徑：單一命令緩衝的路徑是同樣的五段相加；
                                   // 非同步運算的路徑只算 preCmd＋cmpCmd（少了 warp 與複製約 0.6 ms，不含 render pass）
static_assert(kSlow60 > kBudget60 * kRifeChainDemoteRatio);
static_assert(kFits60 < kBudget60 * kRifeChainDemoteRatio);
static_assert(kFits60 > kBudget60 * kDefaultDemoteRatio);  // 舊規則會誤降的範圍

struct Sim {
    static constexpr int kRing = 60;
    Judge  judge;
    double fps = 60.0;
    double ring[kRing] = {};
    int    filled = 0;
    int    idx = 0;
    double ms = 1000.0;      // 時鐘從不是 0 的地方開始
    int    demotedAt = -1;   // 第幾幀定案（從 RIFE 打開起算）
    int    frame = 0;

    Action run(double chainMs, double decodeMs = 0.3, bool rife = true)
    {
        ring[idx] = chainMs;
        idx = (idx + 1) % kRing;
        if (filled < kRing) {
            filled++;
        }
        double mean = 0.0;
        double partial = 0.0;
        if (filled >= kRing) {
            for (double v : ring) {
                mean += v;
            }
            mean /= kRing;
        } else {
            for (int i = 0; i < filled; ++i) {  // 清掉之後從第 0 格寫起
                partial += ring[i];
            }
            partial /= filled;
        }
        const Action a = judge.step({ rife, decodeMs, mean, filled >= kRing, filled, partial, 1000.0 / fps, (std::int64_t)ms });
        lastAction = a;
        if (a == Action::UseDefault) {
            usedDefault++;
        }
        if (a == Action::WarmingUp || a == Action::Remeasure || a == Action::DemoteToT2) {
            filled = 0;
            idx = 0;
        }
        if (a == Action::DemoteToT2 && demotedAt < 0) {
            demotedAt = frame;
        }
        frame++;
        // 一張就比一幀久的卡：判定是每算完一張才跑一次，時間照耗時走
        const double step = 1000.0 / fps;
        ms += (paceByChain && chainMs > step) ? chainMs : step;
        return a;
    }

    bool   paceByChain = false;
    int    usedDefault = 0;   // 交給一般規則的幀數
    Action lastAction = Action::Hold;
};

// GTX 1660 Ti 那種 24～27 ms（60 fps）：3 秒暖機＋兩個視窗後定案，約 5.7 秒
void testSlowCardDemotes()
{
    Sim s;
    for (int f = 0; f < 600 && s.demotedAt < 0; ++f) {
        s.run(26.85);
    }
    // 夾到 128 之後如果仍在 16 ms 以上（超過一幀）也要降
    Sim edge;
    for (int f = 0; f < 600 && edge.demotedAt < 0; ++f) {
        edge.run(16.2);
    }
    CHECK(edge.demotedAt > 0);
    CHECK(s.demotedAt > 0);
    CHECK(s.demotedAt >= 180 + 2 * (59 + 20) - 2);
    CHECK(s.demotedAt <= 180 + 2 * (59 + 20) + 4);
}

// 30 fps：預算 33.3 ms、門檻 30 ms。32 ms 要降；26.85 ms（60 fps 時太慢的那張卡）在 30 fps 放得下
void testThirtyFps()
{
    Sim slow;
    slow.fps = 30.0;
    for (int f = 0; f < 600 && slow.demotedAt < 0; ++f) {
        slow.run(32.0);
    }
    CHECK(slow.demotedAt > 0);

    Sim fits;
    fits.fps = 30.0;
    for (int f = 0; f < 600; ++f) {
        fits.run(26.85);
    }
    CHECK(fits.demotedAt < 0);
}

// 60 fps、chain 13.8 ms：超過舊的 0.40 門檻但放得進預算，暖機之後每一幀都要是 Hold
void testFitsBudgetHolds()
{
    Sim s;
    for (int f = 0; f < 1200; ++f) {
        const Action a = s.run(kFits60);
        if (f > 185) {
            CHECK(a == Action::Hold);
        }
    }
    CHECK(s.demotedAt < 0);
}

// 剛打開 RIFE 的 3 秒時脈還沒升上來：頭 2.9 秒是穩定後的兩倍，不可以定案
void testColdStartIgnored()
{
    Sim s;
    for (int f = 0; f < 1200; ++f) {
        s.run(f < 174 ? 2.0 * kFits60 : kFits60);
    }
    CHECK(s.demotedAt < 0);
}

// 一次長停頓會讓 60 筆平均連續 60 幀超標：只重量，不定案。之後又隔一陣子再一次也不算「連續兩個視窗」
void testOneStallDoesNotDemote()
{
    Sim s;
    for (int f = 0; f < 3000; ++f) {
        const bool stall = (f == 400 || f == 1500 || f == 2400);
        s.run(stall ? 400.0 : 10.7);  // 平常 10.7 ms，一筆 400 ms 讓 60 筆平均變成 17.2 ms
    }
    CHECK(s.demotedAt < 0);
}

// 一秒內五筆 33 ms 的掉格也一樣
void testShortBurstDoesNotDemote()
{
    Sim s;
    for (int f = 0; f < 3000; ++f) {
        const bool burst = (f % 900) >= 400 && (f % 900) < 460 && (f % 12) == 0;
        s.run(burst ? 40.0 : 10.7);
    }
    CHECK(s.demotedAt < 0);
}

// chain 明顯太慢時，解碼偶爾的尖峰不可以把計數打斷到永遠數不到 20
void testDecodeSpikesDoNotHideSlowChain()
{
    Sim s;
    for (int f = 0; f < 900 && s.demotedAt < 0; ++f) {
        s.run(kSlow60, (f % 15) < 8 ? 10.0 : 0.3);
    }
    CHECK(s.demotedAt > 0);
}

// 解碼太慢而 RIFE 放得下：走一般規則，不標成 RIFE 太慢。
// §RIFE-TIER-FLAP：暖機與收樣本的期間先不交給一般規則（量出 chain 放得下之後才交）
void testHighDecodeUsesDefault()
{
    Sim s;
    for (int f = 0; f < 600; ++f) {
        const Action a = s.run(2.0, 10.0);
        if (f < 179) {
            CHECK(a == Action::WarmingUp);
        } else if (f > 181 + 60) {
            CHECK(a == Action::UseDefault);
        } else {
            CHECK(a != Action::Remeasure && a != Action::DemoteToT2);
        }
    }
    CHECK(s.demotedAt < 0);
    CHECK(s.usedDefault > 300);
}

// 樣本沒收滿（不寫樣本的路徑）→ 暖機後一直 Hold
void testNoSamplesHolds()
{
    Judge j;
    for (int f = 0; f < 600; ++f) {
        const Action a = j.step({ true, 0.3, 0.0, false, 0, 0.0, kBudget60, (std::int64_t)(f * 16) });
        CHECK(a == (f * 16 < 3000 ? Action::WarmingUp : Action::Hold));
    }
}

// RIFE 關掉又打開：暖機與視窗都重新算
void testReopenStartsOver()
{
    Sim s;
    for (int f = 0; f < 260; ++f) {  // 已經過了第一個太慢的視窗
        s.run(kSlow60);
    }
    CHECK(s.demotedAt < 0);
    CHECK(s.run(2.0, 0.3, false) == Action::UseDefault);
    const int reopened = s.frame;
    for (int f = 0; f < 900 && s.demotedAt < 0; ++f) {
        s.run(kSlow60);
    }
    CHECK(s.demotedAt - reopened >= 180 + 2 * (59 + 20) - 2);
}

// 三倍補幀太慢時呼叫端先退兩倍、RIFE 照開：定案過一次之後要從頭再量兩個視窗，不可以下一幀又定案
void testKeepsMeasuringAfterVerdictIfRifeStaysOn()
{
    Sim s;
    for (int f = 0; f < 600 && s.demotedAt < 0; ++f) {
        s.run(kSlow60);
    }
    CHECK(s.demotedAt > 0);
    const int first = s.demotedAt;
    // 兩倍放得下：之後一直是 Hold
    for (int f = 0; f < 600; ++f) {
        CHECK(s.run(kFits60) == Action::Hold);
    }
    // 兩倍仍然放不下：再過兩個完整的視窗才第二次定案（不重新暖機）
    Sim t;
    for (int f = 0; f < 600 && t.demotedAt < 0; ++f) {
        t.run(kSlow60);
    }
    CHECK(t.demotedAt == first);
    t.demotedAt = -1;
    const int from = t.frame;
    for (int f = 0; f < 600 && t.demotedAt < 0; ++f) {
        t.run(kSlow60);
    }
    CHECK(t.demotedAt > 0);
    CHECK(t.demotedAt - from >= 2 * (59 + 20) - 2);
    CHECK(t.demotedAt - from <= 2 * (59 + 20) + 4);
}

// 補幀倍數變了（restart）：第一個視窗已經超標也要從頭數，不重新暖機
void testRestartCountsTwoWindowsAgain()
{
    Sim s;
    int remeasuredAt = -1;
    for (int f = 0; f < 600 && remeasuredAt < 0; ++f) {
        if (s.run(kSlow60) == Action::Remeasure) {
            remeasuredAt = s.frame;
        }
    }
    CHECK(remeasuredAt > 0);
    CHECK(s.demotedAt < 0);
    // 呼叫端：倍數變了，丟掉樣本並 restart
    s.judge.restart((std::int64_t)s.ms);
    s.filled = 0;
    s.idx = 0;
    const int from = s.frame;
    for (int f = 0; f < 600 && s.demotedAt < 0; ++f) {
        const Action a = s.run(kSlow60);
        CHECK(a != Action::WarmingUp);
    }
    CHECK(s.demotedAt > 0);
    CHECK(s.demotedAt - from >= 2 * (59 + 20) - 2);
    // 沒有 restart 的對照組：只要再一個視窗
    Sim u;
    remeasuredAt = -1;
    for (int f = 0; f < 600 && remeasuredAt < 0; ++f) {
        if (u.run(kSlow60) == Action::Remeasure) {
            remeasuredAt = u.frame;
        }
    }
    const int ufrom = u.frame;
    for (int f = 0; f < 600 && u.demotedAt < 0; ++f) {
        u.run(kSlow60);
    }
    CHECK(u.demotedAt - ufrom <= (59 + 20) + 4);
}

// 邊界：預算不合法走一般規則；恰好等於門檻不觸發
void testBoundaries()
{
    Judge bad;
    CHECK(bad.step({ true, 0.3, 24.0, true, 60, 0.0, 0.0, 10000 }) == Action::UseDefault);

    Judge exact;
    CHECK(exact.step({ true, 0.3, 0.0, false, 0, 0.0, kBudget60, 0 }) == Action::WarmingUp);
    for (int f = 0; f < 200; ++f) {
        CHECK(exact.step({ true, 0.3, kBudget60 * kRifeChainDemoteRatio, true, 60, 0.0, kBudget60, 4000 + f * 16 }) == Action::Hold);
    }

    // 連 19 幀超標後恢復一幀 → 重新數
    Judge reset;
    reset.step({ true, 0.3, 0.0, false, 0, 0.0, kBudget30, 0 });
    for (int f = 0; f < 19; ++f) {
        CHECK(reset.step({ true, 0.3, 32.0, true, 60, 0.0, kBudget30, 4000 + f }) == Action::Hold);
    }
    CHECK(reset.step({ true, 0.3, 10.0, true, 60, 0.0, kBudget30, 4020 }) == Action::Hold);
    for (int f = 0; f < 19; ++f) {
        CHECK(reset.step({ true, 0.3, 32.0, true, 60, 0.0, kBudget30, 4100 + f }) == Action::Hold);
    }
    CHECK(reset.step({ true, 0.3, 32.0, true, 60, 0.0, kBudget30, 4200 }) == Action::Remeasure);
}

// ── §RIFE-TIER-FLAP（2.1.73）──

// 三倍補幀那種「RIFE 一慢解碼延遲就跟著高」的路徑：從打開那一刻起解碼延遲就超過兩幀。
// 2.1.72 的實測是每 11 秒被一般規則打掉一次、永遠判不出來；現在定案之前一幀都不可以交給一般規則
void testSlowChainWithHighDecodeStillReachesVerdict()
{
    Sim s;
    s.fps = 40.0;                      // 預算 25 ms、門檻 22.5 ms
    for (int f = 0; f < 900 && s.demotedAt < 0; ++f) {
        s.run(23.54, 84.5);            // 實測：chain 23.54 ms、解碼延遲 50～85 ms
    }
    CHECK(s.demotedAt > 0);
    CHECK(s.usedDefault == 0);
    // 暖機 3 秒（120 幀）＋兩個視窗
    CHECK(s.demotedAt >= 120 + 2 * (59 + 20) - 2);
    CHECK(s.demotedAt <= 120 + 2 * (59 + 20) + 4);
}

// 第一個視窗超標、正在重量時解碼延遲才衝高（實測第 15 秒那一下）：不可以被打斷
void testRemeasureNotPreemptedByDecode()
{
    Sim s;
    s.fps = 40.0;
    bool remeasuring = false;
    for (int f = 0; f < 900 && s.demotedAt < 0; ++f) {
        const Action a = s.run(23.54, remeasuring ? 50.32 : 0.3);
        if (a == Action::Remeasure) {
            remeasuring = true;
        }
    }
    CHECK(remeasuring);
    CHECK(s.demotedAt > 0);
    CHECK(s.usedDefault == 0);
}

// 一張要 100 ms 的卡（60 fps）：一秒只收得到 10 筆，60 筆的環要 6 秒才滿。
// 等過頭（2 秒）就拿已收到的平均當一個超標的視窗，兩個視窗定案：暖機 3 秒＋2 秒＋2 秒，約 7 秒
void testStarvedSamplesAreEvidence()
{
    Sim s;
    s.paceByChain = true;
    const double t0 = s.ms;
    double demotedMs = -1.0;
    for (int f = 0; f < 400 && s.demotedAt < 0; ++f) {
        s.run(100.0, 120.0);
        if (s.demotedAt >= 0) {
            demotedMs = s.ms - t0;
        }
    }
    CHECK(s.demotedAt > 0);
    CHECK(s.usedDefault == 0);
    CHECK(demotedMs >= 6900.0);
    CHECK(demotedMs <= 7500.0);
}

// 主機沒送幾張影像（一秒 5 張）而補幀本身放得下：樣本收不滿不是證據。
// 解碼延遲高 → 等過頭之後照舊走一般規則；解碼延遲正常 → 一直 Hold。兩種都不可以定案
void testFewFramesAreNotEvidence()
{
    for (int pass = 0; pass < 2; ++pass) {
        Judge j;
        const double decode = pass == 0 ? 10.0 : 0.3;
        int usedDefault = 0;
        int firstDefaultMs = -1;
        for (int n = 0; n < 150; ++n) {      // 30 秒，每 200 ms 一張
            const int nowMs = 1000 + n * 200;
            const int samples = n < 15 ? 0 : (n - 15 > 59 ? 59 : n - 15);  // 暖機那 3 秒的樣本被丟掉；之後收不滿
            const Action a = j.step({ true, decode, 0.0, false, samples, 5.0, kBudget60, nowMs });
            CHECK(a != Action::Remeasure && a != Action::DemoteToT2);
            if (a == Action::UseDefault) {
                usedDefault++;
                if (firstDefaultMs < 0) {
                    firstDefaultMs = nowMs - 1000;
                }
            }
        }
        if (pass == 0) {
            CHECK(usedDefault > 0);
            CHECK(firstDefaultMs >= 3000 + 2000);   // 暖機＋等樣本的上限
            CHECK(firstDefaultMs <= 3000 + 2000 + 200);
        } else {
            CHECK(usedDefault == 0);
        }
    }
}

// 收樣本途中一次長停頓（切換視窗 1.8 秒）：等過頭時只有少數幾筆、平均很高，算一個超標的視窗；
// 之後恢復正常、樣本收滿而且放得下 → 歸零，不可以定案。隔一陣子再來一次也一樣
void testOneStallWhilePendingDoesNotDemote()
{
    Sim s;
    s.paceByChain = true;
    int remeasures = 0;
    for (int f = 0; f < 4000; ++f) {
        const bool stall = (f == 181 || f == 2000);   // 181＝暖機剛結束
        if (s.run(stall ? 1800.0 : 10.7) == Action::Remeasure) {
            remeasures++;
        }
    }
    CHECK(s.demotedAt < 0);
    CHECK(remeasures >= 1);
}

// 等樣本的時間上限：60 fps 是 2 秒，20 fps 是 90 幀＝4.5 秒；restart 之後重新起算
// §RIFE-TIER-EDGE：卡在門檻上的卡（GTX 1660 Ti、推論 256、40 fps 兩倍實測）：一個視窗 22.8 ms、重量的那個 20.1 ms，
// 門檻 22.5 ms。「連續兩個」湊不齊，但超標的視窗每 3 秒一次，累計 4 次要定案
void testEdgeCardReachesVerdict()
{
    Sim s;
    s.fps = 40.0;
    bool slowWindow = true;
    int remeasures = 0;
    for (int f = 0; f < 40 * 60 && s.demotedAt < 0; ++f) {
        const Action a = s.run(slowWindow ? 22.8 : 20.1);
        if (a == Action::Remeasure) {
            remeasures++;
            slowWindow = false;       // 重量的那個視窗放得下
        } else if (!slowWindow && s.filled >= Sim::kRing) {
            slowWindow = true;        // 收滿、判過放得下，下一個視窗又超標
        }
    }
    CHECK(s.demotedAt > 0);
    CHECK(remeasures == kRifeEdgeStrikes - 1);
    CHECK(s.demotedAt < 40 * 20);     // 20 秒內
}

// 相隔 18 秒的長停頓各算一次，中間隔超過 kRifeEdgeForgetMs 就不累計
void testSpacedStallsAreNotStrikes()
{
    Sim s;
    for (int f = 0; f < 60 * 120; ++f) {
        s.run(f > 300 && f % 1080 == 0 ? 400.0 : 10.7);
    }
    CHECK(s.demotedAt < 0);
}

void testVerdictWaitBound()
{
    CHECK(Judge::verdictWaitMs(kBudget60) == 2000);
    CHECK(Judge::verdictWaitMs(1000.0 / 20.0) == 4500);

    Judge j;
    CHECK(j.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 0 }) == Action::WarmingUp);
    CHECK(j.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 2999 }) == Action::WarmingUp);
    CHECK(j.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 3000 }) == Action::Hold);
    CHECK(j.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 4999 }) == Action::Hold);
    CHECK(j.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 5000 }) == Action::UseDefault);
    j.restart(5000);
    CHECK(j.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 6999 }) == Action::Hold);
    CHECK(j.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 7000 }) == Action::UseDefault);
    // 還在暖機時 restart：照樣從暖機結束起算
    Judge k;
    CHECK(k.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 0 }) == Action::WarmingUp);
    k.restart(1000);
    CHECK(k.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 4999 }) == Action::Hold);
    CHECK(k.step({ true, 10.0, 0.0, false, 0, 0.0, kBudget60, 5000 }) == Action::UseDefault);
    // 只有 3 筆（少於 kRifeStarvedMinSamples）再高也不算
    Judge few;
    few.step({ true, 0.3, 0.0, false, 0, 0.0, kBudget60, 0 });
    CHECK(few.step({ true, 0.3, 0.0, false, 3, 500.0, kBudget60, 6000 }) == Action::Hold);
    CHECK(few.step({ true, 0.3, 0.0, false, 4, 500.0, kBudget60, 6001 }) == Action::Remeasure);
}

} // namespace

int main()
{
    testSlowCardDemotes();
    testThirtyFps();
    testFitsBudgetHolds();
    testColdStartIgnored();
    testOneStallDoesNotDemote();
    testShortBurstDoesNotDemote();
    testDecodeSpikesDoNotHideSlowChain();
    testHighDecodeUsesDefault();
    testNoSamplesHolds();
    testReopenStartsOver();
    testKeepsMeasuringAfterVerdictIfRifeStaysOn();
    testRestartCountsTwoWindowsAgain();
    testBoundaries();
    testSlowChainWithHighDecodeStillReachesVerdict();
    testRemeasureNotPreemptedByDecode();
    testStarvedSamplesAreEvidence();
    testFewFramesAreNotEvidence();
    testOneStallWhilePendingDoesNotDemote();
    testVerdictWaitBound();
    testEdgeCardReachesVerdict();
    testSpacedStallsAreNotStrikes();
    std::printf("rife_tier: %d checks, %d failures - %s\n",
                g_checks, g_failures, g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
