// §VR-RATE-GAMEHALF（2026-12-28）離線測試：遊戲自己穩定跑在面板的一半時降半速＋補幀、升回全速的規則。
// 測 xrrateauto.h 的 AutoRate（沒有模式表的那條路）與 xrmodes.h 的 ModeLadder（模式表那條路）。
// 不連 Qt／OpenXR。建置見 build.sh。
#include "streaming/xr/xrmodes.h"
#include "streaming/xr/xrrateauto.h"

#include <cstdio>
#include <vector>

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        ++g_Checks;                                                     \
        if (!(c)) {                                                     \
            g_Fail++;                                                   \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #c);    \
            std::printf(__VA_ARGS__);                                   \
            std::printf("\n");                                          \
        }                                                               \
    } while (0)

namespace {

constexpr uint64_t kSec = 1000000ull;
constexpr uint64_t kPeriodUs = 6944;  // 144 Hz

// 一段「遊戲以 gap 序列出畫格」的餵法：每張新影像前有 gap－1 格重複，hostSlots＝gap－1（少出的格全歸 host，
// 與 HostCadence 在穩定出幀時的歸因相同）。gap 序列由產生器給（每張一格）。
struct Feed {
    xrrate::AutoRate a;
    uint64_t now = 1000000;
    bool synth = true;
    // 最近送出的要求
    xrrate::AutoRate::Request lastReq{};
    int downs = 0, ups = 0;
    uint64_t gameHalfDownAtUs = 0, upAtUs = 0, probeFailAtUs = 0, lastDownAtUs = 0;

    void slot(bool newFrame, uint32_t host = 0)
    {
        now += kPeriodUs;
        a.setGameHalfSynth(synth);
        a.onSlot(newFrame, now, false, false, host);
        const auto r = a.poll(now);
        if (r.div == 2 && !r.retry) {
            lastReq = r;
            if (r.reason == xrrate::AutoRate::Reason::GameHalf && gameHalfDownAtUs == 0) {
                gameHalfDownAtUs = now;
            }
            if (r.reason == xrrate::AutoRate::Reason::GameHalfProbeFail) {
                probeFailAtUs = now;
            }
            ++downs;
            lastDownAtUs = now;
            a.onApplied(2, true, now);
        }
        else if (r.div == 1 && !r.retry) {
            lastReq = r;
            if (upAtUs == 0) {
                upAtUs = now;
            }
            ++ups;
            a.onApplied(1, true, now);
        }
    }

    // 依 gap 序列餵 nframes 張新影像（div 維持呼叫端當下的狀態；半速時呼叫端改給固定節奏）
    void frames(const std::vector<int>& gaps)
    {
        for (int g : gaps) {
            for (int i = 0; i < g - 1; ++i) {
                slot(false);
            }
            slot(true, static_cast<uint32_t>(g - 1));
        }
    }

    void secondsOf(int seconds, int gap)
    {
        const int n = 144 * seconds / gap;
        frames(std::vector<int>(static_cast<size_t>(n), gap));
    }

    // 半速餵到試升要求出現為止（upAtUs 由呼叫端先清零）：每張佔 2 格，hostSlots 歸零
    // （div=2 時 HostCadence 的期望也是 2 格一張）
    bool halfUntilUp(int maxSeconds)
    {
        for (int s = 0; s < maxSeconds && upAtUs == 0; ++s) {
            for (int i = 0; i < 72; ++i) {
                slot(false);
                slot(true);
                if (upAtUs != 0) {
                    return true;
                }
            }
        }
        return upAtUs != 0;
    }
};

std::vector<int> gapsForFps(int fps, int seconds)
{
    // Bresenham：累積誤差換成每張的間隔（100 fps 對 144 Hz 給 1／2 交錯）
    std::vector<int> gs;
    int acc = 0;
    const int total = fps * seconds;
    for (int i = 0; i < total; ++i) {
        acc += 144;
        int g = acc / fps;
        acc -= g * fps;
        if (g < 1) {
            g = 1;
        }
        gs.push_back(g);
    }
    return gs;
}

// ── AutoRate 本體 ──

void testStableHalfDown()
{
    Feed f;
    f.a.reset(f.now);
    f.secondsOf(40, 2);  // 穩定 72 fps（40 秒內只會降一次，還沒到試升）
    CHECK(f.a.gameHalfDowns() == 1, "stable 72/144: game-half down happened (%u)", f.a.gameHalfDowns());
    CHECK(f.gameHalfDownAtUs != 0 && f.gameHalfDownAtUs - 1000000ull >= 20 * kSec &&
              f.gameHalfDownAtUs - 1000000ull <= 40 * kSec,
          "down after at least 10 s of valid windows past the start settle (at %llu s)",
          static_cast<unsigned long long>((f.gameHalfDownAtUs - 1000000ull) / kSec));
    CHECK(f.lastReq.reason == xrrate::AutoRate::Reason::GameHalf, "reason is GameHalf");
    CHECK(f.a.div() == 2, "half rate applied");
    CHECK(f.a.upDwellAfter(xrrate::AutoRate::Reason::GameHalf) == 30 * kSec, "first retry after 30 s (%llu s)",
          static_cast<unsigned long long>(f.a.upDwellAfter(xrrate::AutoRate::Reason::GameHalf) / kSec));
}

void testNoDownCases()
{
    // 100/144（69%）：不降（區間外）
    {
        Feed f;
        f.a.reset(f.now);
        f.frames(gapsForFps(100, 60));
        CHECK(f.a.gameHalfDowns() == 0 && f.downs == 0, "100/144 must not go to half rate (downs %d)", f.downs);
    }
    // 讀取畫面：約 20 fps、間隔 7 格（長空窗）
    {
        Feed f;
        f.a.reset(f.now);
        f.secondsOf(60, 7);
        CHECK(f.a.gameHalfDowns() == 0 && f.downs == 0, "loading screen (~20 fps, gaps of 7) must not go to half rate");
    }
    // 忽快忽慢：間隔 1／3 交錯，平均剛好一半，但間隔不是 2 格
    {
        Feed f;
        f.a.reset(f.now);
        std::vector<int> gs;
        for (int i = 0; i < 72 * 60 / 2; ++i) {
            gs.push_back(1);
            gs.push_back(3);
        }
        f.frames(gs);
        CHECK(f.a.gameHalfDowns() == 0 && f.downs == 0, "erratic 1/3 gaps averaging half must not go to half rate");
    }
    // 補幀不可用（設定不是自動／雙卡整場補不了）：穩定 72 也不降
    {
        Feed f;
        f.synth = false;
        f.a.reset(f.now);
        f.secondsOf(60, 2);
        CHECK(f.a.gameHalfDowns() == 0 && f.downs == 0, "no synthesis available: stable 72 must not go to half rate");
    }
    // 只有一個 5 秒窗是穩定一半、下一窗恢復全速（短暫場景）：不降
    {
        Feed f;
        f.a.reset(f.now);
        f.secondsOf(20, 2);            // 穩定期之後約 1 個有效窗
        f.secondsOf(40, 1);            // 恢復 144
        CHECK(f.a.gameHalfDowns() == 0, "one half window then full rate must not go to half rate");
    }
}

// 遊戲一直是 72：試升→第一個窗判失敗→退回，等待 30→60→120→240（上限不再加倍）
void testProbeFailDoubling()
{
    Feed f;
    f.a.reset(f.now);
    f.secondsOf(35, 2);
    CHECK(f.a.div() == 2 && f.a.gameHalfDowns() == 1, "down to half (div %d)", f.a.div());
    uint64_t expectedDwell = 30 * kSec;
    for (int cycle = 0; cycle < 4; ++cycle) {
        // 半速等滿等待（n 個有效窗要 30 秒以上，另外留餘裕）
        f.upAtUs = 0;
        f.probeFailAtUs = 0;
        const uint64_t halfProbeStart = f.lastDownAtUs;  // 等待從半速套用那一刻起算
        f.halfUntilUp(static_cast<int>(expectedDwell / kSec) + 60);
        CHECK(f.upAtUs != 0, "cycle %d: probe up happened", cycle);
        CHECK(f.upAtUs - halfProbeStart >= expectedDwell, "cycle %d: waited at least %llu s (%llu s)",
              cycle, static_cast<unsigned long long>(expectedDwell / kSec),
              static_cast<unsigned long long>((f.upAtUs - halfProbeStart) / kSec));
        // 試升後遊戲仍是 72：第一個窗（約 5 秒）就判失敗
        const uint64_t upAt = f.now;
        f.secondsOf(15, 2);
        CHECK(f.probeFailAtUs != 0 && f.probeFailAtUs - upAt <= 6 * kSec, "cycle %d: probe failed on the first window (%llu s)",
              cycle, static_cast<unsigned long long>((f.probeFailAtUs - upAt) / kSec));
        CHECK(f.a.div() == 2, "cycle %d: back at half rate", cycle);
        const uint64_t want = (std::min)(expectedDwell * 2, 240 * kSec);
        CHECK(f.a.gameHalfDwellUs() == want, "cycle %d: dwell doubled to %llu s (got %llu s)", cycle,
              static_cast<unsigned long long>(want / kSec), static_cast<unsigned long long>(f.a.gameHalfDwellUs() / kSec));
        expectedDwell = want;
    }
    CHECK(f.a.gameHalfProbeFails() == 4, "four probe fails counted (%u)", f.a.gameHalfProbeFails());
}

// 降後遊戲恢復 144：試升撐過、留住全速，等待歸零
void testRecoveryHolds()
{
    Feed f;
    f.a.reset(f.now);
    f.secondsOf(35, 2);
    CHECK(f.a.div() == 2, "down first");
    f.upAtUs = 0;
    CHECK(f.halfUntilUp(120), "probe up happened");
    CHECK(f.ups >= 1 && f.a.div() == 1, "probe up applied (ups %d div %d)", f.ups, f.a.div());
    f.secondsOf(120, 1);  // 恢復 144 fps，並撐過 30 秒試升期
    CHECK(f.a.div() == 1, "stays at full rate after recovery");
    CHECK(f.a.gameHalfProbeFails() == 0, "no probe fail after recovery");
    CHECK(f.a.gameHalfDwellUs() == 30 * kSec, "dwell reset to 30 s after a successful probe (%llu s)",
          static_cast<unsigned long long>(f.a.gameHalfDwellUs() / kSec));
    CHECK(!f.a.gameHalfHalf(), "no longer in the game-half half-rate state");
}

// ── ModeLadder ──

xrrate::Window stableHalfWin()
{
    xrrate::Window w;
    w.slotCount = 720;
    w.newFrames = 360;
    w.gaps = 360;
    w.gapsTwo = 360;
    w.gapsLong = 0;
    w.hostRep = 360;
    w.shortRep = 0;
    w.stalls = 0;
    return w;
}

xrrate::Window fullWin()
{
    xrrate::Window w;
    w.slotCount = 720;
    w.newFrames = 720;
    w.gaps = 720;
    w.gapsTwo = 0;
    return w;
}

xrrate::Window synthCalmWin()
{
    xrrate::Window w;
    w.slotCount = 720;
    w.newFrames = 360;  // div=2 時每張佔 2 格，hostRep 約 0：stableHalf 不成立
    w.gaps = 360;
    w.gapsTwo = 360;
    w.hostRep = 0;
    return w;
}

struct LadderFeed {
    xrrate::ModeLadder ml;
    uint64_t now = 1000000;
    void window(const xrrate::Window& w)
    {
        now += 5 * kSec;
        ml.onWindow(w, now);
    }
    void windows(const xrrate::Window& w, int n)
    {
        for (int i = 0; i < n; ++i) {
            window(w);
        }
    }
    void arrive(float hz, int div)
    {
        now += kSec;
        ml.onActual(hz, div, false, now);
    }
    xrrate::ModeLadder::Step poll()
    {
        ml.onActual(m_ActHz, m_ActDiv, false, now);
        return ml.poll(now);
    }
    float m_ActHz = 144.0f;
    int m_ActDiv = 1;
};

xrrate::ModeLadder::Caps fixedCaps(bool synth)
{
    xrrate::ModeLadder::Caps c;
    c.startHz = 144.0f;
    c.panelSwitch = false;
    c.fixedHz = 144.0f;
    c.half = true;
    c.synth = synth;
    c.synthLow = true;
    return c;
}

void testLadderGameHalf()
{
    // 補幀可用、表上有 144/72＋補幀（面板換不了時表只剩全速與半速＋補幀兩列）
    LadderFeed f;
    f.ml.configure(fixedCaps(true), 144.0f, 1, f.now);
    CHECK(f.ml.count() == 2 && f.ml.mode(1).div == 2 && f.ml.mode(1).synth, "chain is 144 + 144/72+synth (count %d)", f.ml.count());
    f.windows(stableHalfWin(), 2);
    auto st = f.poll();
    CHECK(st.kind == xrrate::ModeLadder::Step::Kind::Div && st.div == 2 && st.cause == xrrate::ModeLadder::Cause::GameHalf,
          "stable half for 10 s: div step with GameHalf cause");
    CHECK(f.ml.gameHalfActive() && f.ml.gameHalfDowns() == 1, "pair is active");
    CHECK(xrrate::ModeLadder::sameHz(f.ml.target().hz, 144.0f), "same panel rate (no panel change)");

    // 到半速＋補幀：平靜夠久 → 直接升回原模式（不是表上往上一個）
    f.m_ActDiv = 2;
    f.arrive(144.0f, 2);
    f.windows(synthCalmWin(), 9);
    st = f.poll();
    CHECK(st.kind == xrrate::ModeLadder::Step::Kind::Div && st.div == 1, "calm synth mode tries full rate after dwell");
    CHECK(f.ml.gameHalfActive(), "pair still active during the probe");

    // 試升後遊戲仍是 72：第一個窗判失敗 → 直接回半速＋補幀，等待加倍到 60 秒
    f.m_ActDiv = 1;
    f.arrive(144.0f, 1);
    f.window(stableHalfWin());
    st = f.poll();
    CHECK(st.kind == xrrate::ModeLadder::Step::Kind::Div && st.div == 2 && st.cause == xrrate::ModeLadder::Cause::GameHalf,
          "first window still at half: straight back to half+synth");
    CHECK(f.ml.gameHalfProbeFails() == 1 && f.ml.gameHalfDwellUs() == 60 * kSec, "probe fail counted, dwell 60 s (fails %u dwell %llu s)",
          f.ml.gameHalfProbeFails(), static_cast<unsigned long long>(f.ml.gameHalfDwellUs() / kSec));
    f.m_ActDiv = 2;
    f.arrive(144.0f, 2);

    // 再升一次（等 60 秒那組）：這次遊戲恢復 144，撐過試升留住、等待歸零
    f.windows(synthCalmWin(), 16);
    st = f.poll();
    CHECK(st.kind == xrrate::ModeLadder::Step::Kind::Div && st.div == 1, "second probe up after the doubled dwell");
    f.m_ActDiv = 1;
    f.arrive(144.0f, 1);
    f.windows(fullWin(), 9);  // 45 秒 > 試升期
    st = f.poll();
    CHECK(f.ml.index() == 0 && f.ml.target().div == 1, "recovered game stays at full rate");
    CHECK(!f.ml.gameHalfActive() && f.ml.gameHalfDwellUs() == 30 * kSec, "pair cleared, dwell reset to 30 s");
}

void testLadderNoSynth()
{
    // 補幀不可用：表上沒有半速＋補幀列（只剩全速與不補幀半速），穩定一半不降
    LadderFeed f;
    f.ml.configure(fixedCaps(false), 144.0f, 1, f.now);
    bool anySynth = false;
    for (int i = 0; i < f.ml.count(); ++i) {
        anySynth = anySynth || f.ml.mode(i).synth;
    }
    CHECK(!anySynth, "no synth modes in chain when synthesis is unavailable (count %d)", f.ml.count());
    f.windows(stableHalfWin(), 8);
    const auto st = f.poll();
    CHECK(st.kind == xrrate::ModeLadder::Step::Kind::None && !f.ml.gameHalfActive(), "stable half with no synth: no move");
    CHECK(f.ml.gameHalfDowns() == 0, "no game-half downs");
}

void testLadderSkipsPanelModes()
{
    // 面板可換：表是 144/144 > 120/120 > 144/72＋補幀。遊戲跑一半時直接到半速＋補幀（跳過 120/120），
    // 升回也直接回 144/144（不經過 120/120）
    LadderFeed f;
    xrrate::ModeLadder::Caps c;
    c.startHz = 144.0f;
    c.panelSwitch = true;
    c.rungs[0] = 144.0f;
    c.rungs[1] = 120.0f;
    c.nRungs = 2;
    c.half = true;
    c.synth = true;
    c.synthLow = true;
    f.ml.configure(c, 144.0f, 1, f.now);
    CHECK(f.ml.count() >= 3, "chain has at least the synth mode (count %d)", f.ml.count());
    f.windows(stableHalfWin(), 7);  // 下一步要換面板的模式停留 30 秒，之後才判
    auto st = f.poll();
    CHECK(st.kind == xrrate::ModeLadder::Step::Kind::Div && st.div == 2, "div step at the same panel (not a panel step to 120)");
    CHECK(f.ml.target().div == 2 && f.ml.target().synth && xrrate::ModeLadder::sameHz(f.ml.target().hz, 144.0f),
          "target is 144/72+synth (%.0f Hz div %d synth %d)", static_cast<double>(f.ml.target().hz), f.ml.target().div,
          f.ml.target().synth ? 1 : 0);
    f.m_ActDiv = 2;
    f.arrive(144.0f, 2);
    f.windows(synthCalmWin(), 9);
    st = f.poll();
    CHECK(st.kind == xrrate::ModeLadder::Step::Kind::Div && st.div == 1, "probe up is a div step (stays at 144 Hz)");
}

}  // namespace

int main()
{
    testStableHalfDown();
    testNoDownCases();
    testProbeFailDoubling();
    testRecoveryHolds();
    testLadderGameHalf();
    testLadderNoSynth();
    testLadderSkipsPanelModes();
    std::printf("%s: %d checks, %d failure(s)\n", g_Fail ? "FAILED" : "PASSED", g_Checks, g_Fail);
    return g_Fail ? 1 : 0;
}
