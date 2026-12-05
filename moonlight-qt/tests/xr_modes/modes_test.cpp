// VipleStream 2.0 §VR-MODES（2026-12-05）：模式表的純邏輯單元測試（不連 Qt、不連 OpenXR）。
// 測 streaming/xr/xrmodes.h 的 xrrate::ModeLadder（表的子集合、往下往上、遲滯、失敗記憶、退避、切換的步驟），
// 以及它用到的 AutoRate／HzLadder 新入口（setExternal／takeWindow／forceUp、modeSwitch）。
// 建置：g++ -std=c++17 -I../../app modes_test.cpp -o modes_test（見 build.sh）
#include "streaming/xr/xrmodes.h"
#include "streaming/xr/xrratehz.h"
#include "streaming/xr/xrsynthguard.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using xrrate::AutoRate;
using xrrate::HzLadder;
using xrrate::Mode;
using xrrate::ModeLadder;
using xrrate::ModeRow;

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        ++g_Checks;                                                        \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

namespace {

constexpr uint64_t kSec = 1000000ull;
constexpr uint64_t kMs = 1000ull;

ModeLadder::Caps caps(float startHz, bool panel = true, bool synth = true, bool half = true, bool synthLow = true)
{
    ModeLadder::Caps c;
    c.startHz = startHz;
    const float std4[] = {144.0f, 120.0f, 90.0f, 72.0f};
    for (float hz : std4) {
        if (hz <= startHz + 0.5f) {
            c.rungs[static_cast<size_t>(c.nRungs++)] = hz;
        }
    }
    c.panelSwitch = panel;
    c.fixedHz = startHz;
    c.synth = synth;
    c.half = half;
    c.synthLow = synthLow;
    return c;
}

std::string chainOf(const ModeLadder::Caps& c, const ModeRow* table = xrrate::kModeTable, int rows = xrrate::kModeRows)
{
    std::array<Mode, ModeLadder::kMaxModes> out {};
    const int n = ModeLadder::buildChain(table, rows, c, out);
    std::string s;
    for (int i = 0; i < n; ++i) {
        s += (i ? " > " : "");
        s += ModeLadder::name(out[static_cast<size_t>(i)]).s;
    }
    return s;
}

// 模擬執行端：換更新率要 panelDelay（面板＋host），換分頻要 divDelay
struct Sim {
    ModeLadder L;
    ModeLadder::Caps c;
    uint64_t nowUs = 1000 * kSec;
    float hz = 144.0f;
    int div = 1;
    bool hzWorks = true;     // false＝面板換不了（這一步失敗後能力變成 panelSwitch＝false）
    bool divWorks = true;    // false＝host 拒絕半速
    bool stuck = false;      // 執行端收了要求卻一直不動也不回報
    uint64_t panelDelayUs = 3 * kSec;
    uint64_t divDelayUs = 100 * kMs;
    // 進行中的一步
    ModeLadder::Step pending;
    uint64_t doneAtUs = 0;
    std::vector<ModeLadder::Step> steps;
    std::vector<std::string> msgs;
    int hzSteps = 0, divSteps = 0;
    // window() 交出去的每個視窗另外帶這麼多「§VR-SWAP-REUSE 自己決定不補的格」（Window::bareReuse；不進判斷）
    uint32_t reuseEach = 0;

    explicit Sim(const ModeLadder::Caps& caps_, bool manual = false, const ModeRow* table = xrrate::kModeTable,
                 int rows = xrrate::kModeRows)
        : c(caps_)
    {
        hz = caps_.startHz;
        L.configure(c, hz, div, nowUs, manual, table, rows);
    }

    bool busy() const { return pending.kind != ModeLadder::Step::Kind::None && !stuck; }

    void tick(uint64_t dtUs = 100 * kMs)
    {
        nowUs += dtUs;
        if (pending.kind != ModeLadder::Step::Kind::None && !stuck && nowUs >= doneAtUs) {
            if (pending.kind == ModeLadder::Step::Kind::Hz) {
                if (hzWorks) {
                    hz = pending.hz;
                }
                else {
                    c.panelSwitch = false;
                    c.fixedHz = hz;
                }
            }
            else {
                if (divWorks) {
                    div = pending.div;
                }
                else {
                    c.half = false;
                }
            }
            pending = ModeLadder::Step();
        }
        L.onActual(hz, div, busy(), nowUs);
        if (!busy()) {
            L.setCaps(c, nowUs);
        }
        const ModeLadder::Step s = L.poll(nowUs);
        if (s.kind != ModeLadder::Step::Kind::None) {
            steps.push_back(s);
            (s.kind == ModeLadder::Step::Kind::Hz ? hzSteps : divSteps)++;
            pending = s;
            doneAtUs = nowUs + (s.kind == ModeLadder::Step::Kind::Hz ? panelDelayUs : divDelayUs);
        }
        while (const char* m = L.takeMsg()) {
            msgs.emplace_back(m);
        }
    }

    // 過 5 秒並結算一個視窗：短重複 rep 格、host 的 QP（×10；0＝沒有）、斷流次數、頭盔端佔的格數、
    // 一張影像多停 ≥4 格的段數、沒有補幀可顯示的格數（後兩個是補幀模式看的訊號）
    void window(uint32_t rep, int qpX10, uint32_t stalls = 0, uint32_t headset = 0, uint32_t holds = 0, uint32_t bare = 0)
    {
        for (int i = 0; i < 50; ++i) {
            tick();
            if (i % 10 == 9 && qpX10 > 0) {
                L.onQp(qpX10, nowUs);
            }
        }
        xrrate::Window w;
        w.shortRep = rep;
        w.stalls = stalls;
        w.headsetRep = headset;
        w.holds = holds;
        w.bareRep = bare;
        w.bareReuse = reuseEach;
        w.slotCount = 700;
        L.onWindow(w, nowUs);
        tick();
    }
    // 過 5 秒並交一個 AutoRate 實際結算出來的視窗（端到端的案例用）
    void windowFrom(const xrrate::Window& w, int qpX10)
    {
        for (int i = 0; i < 50; ++i) {
            tick();
            if (i % 10 == 9 && qpX10 > 0) {
                L.onQp(qpX10, nowUs);
            }
        }
        L.onWindow(w, nowUs);
        tick();
    }
    void windows(int n, uint32_t rep, int qpX10, uint32_t holds = 0, uint32_t bare = 0)
    {
        for (int i = 0; i < n; ++i) {
            window(rep, qpX10, 0, 0, holds, bare);
        }
    }
    // 給同樣的視窗直到目標變成 mode（最多 maxWindows 個）；到了之後不再多給——切換後的第一個視窗、畫質的核對都從
    // 這裡之後算。回傳到了沒
    bool until(const char* mode, int maxWindows, uint32_t rep, int qpX10, uint32_t holds = 0, uint32_t bare = 0)
    {
        for (int i = 0; i < maxWindows && cur() != mode; ++i) {
            window(rep, qpX10, 0, 0, holds, bare);
        }
        settle();
        return cur() == mode && settled();
    }
    // 兩種模式都撐不住的線路：1:1 看得到的重複格多、補幀看得到的長停頓多
    void bad(int n, int qpX10)
    {
        windows(n, 20, qpX10, 6, 4);
    }
    void settle(int ticks = 80)
    {
        for (int i = 0; i < ticks; ++i) {
            tick();
        }
    }
    // 從某個模式開始（測單一模式用）：執行端已經在那個更新率與分頻
    void startAt(float hz_, int div_)
    {
        hz = hz_;
        div = div_;
        L.configure(c, hz, div, nowUs, false);
    }
    std::string cur() const { return ModeLadder::name(L.target()).s; }
    bool settled() const { return !L.inFlight() && L.atTarget(); }
    bool said(const char* text) const
    {
        for (const std::string& m : msgs) {
            if (m.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

// 使用者 12-05 舉例的順序：144 > 120 > 72＋補幀 > 90 > 60＋補幀 > 72 > 45＋補幀
const ModeRow kUserExample[] = {
    {0.0f, 1, false}, {120.0f, 1, false}, {0.0f, 2, true}, {90.0f, 1, false}, {120.0f, 2, true}, {72.0f, 1, false}, {90.0f, 2, true},
};
// 12-05 查核前的順序（72＋補幀排在 120 前面）：留著驗「只換表、規則不變」，以及不換面板的那一對（全速 ↔ 半速＋補幀）的機制
const ModeRow kSynthFirst[] = {
    {0.0f, 1, false}, {0.0f, 2, true}, {120.0f, 1, false}, {90.0f, 1, false}, {90.0f, 2, true}, {72.0f, 1, false}, {0.0f, 2, false},
};
const int kSynthFirstRows = static_cast<int>(sizeof(kSynthFirst) / sizeof(kSynthFirst[0]));

void testChains()
{
    // 使用者例子的順序：1:1 的 120 在 72＋補幀前面
    CHECK(chainOf(caps(144)) == "144/144 > 120/120 > 144/72+synth > 90/45+synth", "%s", chainOf(caps(144)).c_str());
    // host 的向量不會跟著更新率換預算（舊 host）：沒有「降面板＋補幀」
    CHECK(chainOf(caps(144, true, true, true, false)) == "144/144 > 120/120 > 144/72+synth", "%s",
          chainOf(caps(144, true, true, true, false)).c_str());
    // 不能補幀：1:1 的階梯，底是 72
    CHECK(chainOf(caps(144, true, false)) == "144/144 > 120/120 > 90/90 > 72/72", "%s", chainOf(caps(144, true, false)).c_str());
    // host 不肯半速：一樣是 1:1 的階梯
    CHECK(chainOf(caps(144, true, true, false)) == "144/144 > 120/120 > 90/90 > 72/72", "%s", chainOf(caps(144, true, true, false)).c_str());
    // 面板換不了：只剩不必換面板的模式
    CHECK(chainOf(caps(144, false)) == "144/144 > 144/72+synth", "%s", chainOf(caps(144, false)).c_str());
    CHECK(chainOf(caps(144, false, false)) == "144/144 > 144/72 plain", "%s", chainOf(caps(144, false, false)).c_str());
    CHECK(chainOf(caps(144, false, false, false)) == "144/144", "%s", chainOf(caps(144, false, false, false)).c_str());
    // 各開場更新率
    CHECK(chainOf(caps(120)) == "120/120 > 120/60+synth > 90/45+synth", "%s", chainOf(caps(120)).c_str());
    CHECK(chainOf(caps(120, true, false)) == "120/120 > 90/90 > 72/72", "%s", chainOf(caps(120, true, false)).c_str());
    CHECK(chainOf(caps(120, false, false)) == "120/120", "%s (no plain half below 72 fps)", chainOf(caps(120, false, false)).c_str());
    CHECK(chainOf(caps(90)) == "90/90 > 90/45+synth", "%s", chainOf(caps(90)).c_str());
    CHECK(chainOf(caps(90, true, false)) == "90/90 > 72/72", "%s", chainOf(caps(90, true, false)).c_str());
    CHECK(chainOf(caps(72)) == "72/72", "%s (36 fps is below the host minimum)", chainOf(caps(72)).c_str());
    // 面板被釘在不是開場的更新率（使用者在頭盔上改成 90）
    ModeLadder::Caps pinned = caps(144, false);
    pinned.fixedHz = 90.0f;
    CHECK(chainOf(pinned) == "90/90 > 90/45+synth", "%s", chainOf(pinned).c_str());
    pinned.synthLow = false;
    CHECK(chainOf(pinned) == "90/90", "%s", chainOf(pinned).c_str());
    // 面板沒有 120 Hz 這個更新率
    ModeLadder::Caps no120 = caps(144, true, false);
    no120.rungs = {144.0f, 90.0f, 72.0f};
    no120.nRungs = 3;
    CHECK(chainOf(no120) == "144/144 > 90/90 > 72/72", "%s", chainOf(no120).c_str());
    ModeLadder::Caps no120s = caps(144);
    no120s.rungs = {144.0f, 90.0f, 72.0f};
    no120s.nRungs = 3;
    CHECK(chainOf(no120s) == "144/144 > 144/72+synth > 90/45+synth", "%s", chainOf(no120s).c_str());
    // 量到的更新率不是整數（143.9）也認得
    ModeLadder::Caps c1439 = caps(144);
    c1439.startHz = 143.9f;
    c1439.rungs[0] = 143.9f;
    CHECK(chainOf(c1439) == "144/144 > 120/120 > 144/72+synth > 90/45+synth", "%s", chainOf(c1439).c_str());
    // 使用者例子的完整順序（多一列 60＋補幀）：只改表，規則不變
    const int n = static_cast<int>(sizeof(kUserExample) / sizeof(kUserExample[0]));
    CHECK(chainOf(caps(144), kUserExample, n) == "144/144 > 120/120 > 144/72+synth > 120/60+synth > 90/45+synth", "%s",
          chainOf(caps(144), kUserExample, n).c_str());
    CHECK(chainOf(caps(144, true, false), kUserExample, n) == "144/144 > 120/120 > 90/90 > 72/72", "%s",
          chainOf(caps(144, true, false), kUserExample, n).c_str());
    // 查核前的順序：一樣只是換表
    CHECK(chainOf(caps(144), kSynthFirst, kSynthFirstRows) == "144/144 > 144/72+synth > 90/45+synth", "%s",
          chainOf(caps(144), kSynthFirst, kSynthFirstRows).c_str());
}

void testPureFunctions()
{
    Mode m144 {144.0f, 1, false, 0}, m120 {120.0f, 1, false, 1}, m72s {144.0f, 2, true, 2}, m60s {120.0f, 2, true, -1},
        m45s {90.0f, 2, true, 4}, m90 {90.0f, 1, false, 3}, m72 {72.0f, 1, false, 5};
    // 預估 QP：幀率減半 −4.5，補幀 +1.5（12-05 量測表的平均）
    CHECK(ModeLadder::predictQpX10(320, m144, m72s) == 290, "%d", ModeLadder::predictQpX10(320, m144, m72s));
    CHECK(ModeLadder::predictQpX10(290, m72s, m144) == 320, "%d", ModeLadder::predictQpX10(290, m72s, m144));
    CHECK(ModeLadder::predictQpX10(340, m144, m45s) == 279, "%d", ModeLadder::predictQpX10(340, m144, m45s));
    CHECK(ModeLadder::predictQpX10(300, m144, m90) == 269, "%d", ModeLadder::predictQpX10(300, m144, m90));
    CHECK(ModeLadder::predictQpX10(300, m72s, m45s) == 269, "%d", ModeLadder::predictQpX10(300, m72s, m45s));
    CHECK(ModeLadder::predictQpX10(320, m144, m120) == 308, "%d", ModeLadder::predictQpX10(320, m144, m120));
    // 量測表（同 20 Mbps 酬載的 QP）：往上的預估不可以比實際樂觀超過 1（不然升上去又掉下來）、也不要悲觀超過 3
    struct Pair {
        Mode from, to;
        int qFrom, qTo;
    };
    const Pair up[] = {{m45s, m72s, 232, 246}, {m72s, m120, 246, 258}, {m120, m144, 258, 272}, {m90, m120, 250, 258}, {m72, m90, 229, 250}};
    for (const Pair& x : up) {
        const int err = ModeLadder::predictQpX10(x.qFrom, x.from, x.to) - x.qTo;
        CHECK(err >= -10 && err <= 30, "%s -> %s: predicted %d, measured %d", ModeLadder::name(x.from).s, ModeLadder::name(x.to).s,
              ModeLadder::predictQpX10(x.qFrom, x.from, x.to), x.qTo);
    }
    CHECK(ModeLadder::cheap(m144, m72s) && !ModeLadder::cheap(m72s, m45s) && ModeLadder::cheap(m90, m45s), "cheap");

    // 內容年齡的估計式對 12-05 的量測（p50，ms；以 144/72＋補幀為基準比差）
    struct Age {
        Mode m;
        double measured;
    };
    const Age ages[] = {{m144, 82.8}, {m120, 89.4}, {m72s, 72.1}, {m60s, 76.4}, {m90, 90.3}, {m45s, 84.0}, {m72, 98.9}};
    for (const Age& a : ages) {
        const double est = ModeLadder::relAgeMs(a.m, 144.0f) - ModeLadder::relAgeMs(m72s, 144.0f) + 72.1;
        CHECK(std::fabs(est - a.measured) <= 3.0, "%s: estimated %.1f ms, measured %.1f", ModeLadder::name(a.m).s, est, a.measured);
    }
    // 「體驗不比現在差」：只有面板降一階的 1:1（年齡多不到 7 ms、真影像的幀率不低於 74%）
    CHECK(ModeLadder::neutral(m144, m120, 144.0f), "144/144 -> 120/120 is neutral (+6.6 ms measured, one rung)");
    CHECK(ModeLadder::neutral(m120, m90, 144.0f), "120/120 -> 90/90 is neutral");
    CHECK(!ModeLadder::neutral(m90, m72, 144.0f), "90/90 -> 72/72 costs 9 ms");
    CHECK(!ModeLadder::neutral(m144, m72s, 144.0f), "144/144 -> 144/72+synth halves the real frames");
    CHECK(!ModeLadder::neutral(m120, m72s, 144.0f), "120/120 -> 144/72+synth: 120 -> 72 real frames");
    CHECK(!ModeLadder::neutral(m72s, m45s, 144.0f), "144/72+synth -> 90/45+synth: +12 ms and 72 -> 45 real frames");
    CHECK(!ModeLadder::neutral(m144, m90, 144.0f), "144/144 -> 90/90 is two rungs");

    using K = ModeLadder::Step::Kind;
    // 只差一樣
    CHECK(ModeLadder::planStep(144, 1, m72s).kind == K::Div && ModeLadder::planStep(144, 1, m72s).div == 2, "144/144 -> 144/72");
    CHECK(ModeLadder::planStep(144, 2, m144).kind == K::Div && ModeLadder::planStep(144, 2, m144).div == 1, "144/72 -> 144/144");
    CHECK(ModeLadder::planStep(144, 2, m45s).kind == K::Hz && ModeLadder::planStep(144, 2, m45s).hz == 90.0f, "144/72 -> 90/45: hz at half rate");
    CHECK(ModeLadder::planStep(144, 1, m90).kind == K::Hz, "144/144 -> 90/90");
    CHECK(ModeLadder::planStep(90, 2, m45s).kind == K::None && ModeLadder::planStep(143.9f, 1, m144).kind == K::None, "already there");
    // 兩樣都差
    CHECK(ModeLadder::planStep(144, 1, m45s).kind == K::Div, "144/144 -> 90/45: divider first (lighter at once)");
    CHECK(ModeLadder::planStep(72, 1, m72s).kind == K::Hz, "72/72 -> 144/72: 36 fps is refused, so the rate first");
    CHECK(ModeLadder::planStep(90, 2, m144).kind == K::Hz, "90/45 -> 144/144: rate first, never 90/90 then 144/144 the long way");
    CHECK(ModeLadder::planStep(90, 2, m72).kind == K::Div, "90/45 -> 72/72: 72 Hz at half is refused, so the divider first");
    CHECK(ModeLadder::planStep(120, 1, m45s).kind == K::Div, "120/120 -> 90/45: divider first");
    // 新順序的第二步：120/120 ↔ 144/72＋補幀（兩樣都換；都不經過 144/144）
    CHECK(ModeLadder::planStep(120, 1, m72s).kind == K::Div, "120/120 -> 144/72: divider first (120/60), then the rate");
    CHECK(ModeLadder::planStep(144, 2, m120).kind == K::Hz, "144/72 -> 120/120: rate first (120/60), then the divider");
}

// 撐不住：144/144 → 120/120（換面板）→ 144/72＋補幀（兩步）→ 90/45＋補幀 → 底，不再動。
// 補幀的模式不看晚一格到的重複格（查核問題 1）
void testRepeatDown()
{
    Sim s(caps(144));
    s.windows(4, 3, 240);
    CHECK(s.cur() == "144/144" && s.steps.empty(), "calm: %s", s.cur().c_str());
    s.windows(3, 20, 240);  // 15 秒 60 格
    s.settle();
    CHECK(s.cur() == "120/120" && s.settled(), "%s", s.cur().c_str());
    CHECK(s.hzSteps == 1 && s.divSteps == 0, "one panel step: hz=%d div=%d", s.hzSteps, s.divSteps);
    CHECK(s.L.cheapSwitches() == 0 && s.L.panelSwitches() == 1 && s.L.downs() == 1, "counters");
    CHECK(s.L.failCause(0) == ModeLadder::Cause::Repeat && s.L.blockedSecs(0, s.nowUs) > 100, "failure memory on 144/144: %u s",
          s.L.blockedSecs(0, s.nowUs));
    // 120/120 還是一樣差：剛換過面板，至少停留 30 秒
    s.windows(4, 20, 240);
    CHECK(s.cur() == "120/120" && s.hzSteps == 1, "not yet: 30 s in the current mode after a panel switch");
    s.windows(3, 20, 240);
    s.settle();
    CHECK(s.cur() == "144/72+synth" && s.settled(), "%s", s.cur().c_str());
    CHECK(s.hzSteps == 2 && s.divSteps == 1 && s.steps[1].kind == ModeLadder::Step::Kind::Div && s.steps[2].kind == ModeLadder::Step::Kind::Hz &&
              s.steps[2].hz == 144.0f,
          "two steps: divider first (120/60), then the rate (hz=%d div=%d)", s.hzSteps, s.divSteps);
    // 補幀：晚一格到的重複格再多（每 15 秒 150 格，12-05 量測的線路是 125～168）也不算撐不住
    const uint32_t downs = s.L.downs();
    // （QP 31：預估回 120/120 是 32.8，不會去試上面的模式，這裡只看會不會往下）
    s.windows(60, 50, 310, 1, 1);
    CHECK(s.cur() == "144/72+synth" && s.L.downs() == downs && s.L.ups() == 0, "late-by-one repeats alone do not push a synthesis mode down: %s", s.cur().c_str());
    // 看得到的長停頓多了才算：3 個視窗合計 ≥ 15、至少 2 個各 ≥ 4
    s.window(50, 240, 0, 0, 3, 0);
    s.window(50, 240, 0, 0, 3, 0);
    s.window(50, 240, 0, 0, 3, 0);
    CHECK(s.cur() == "144/72+synth", "9 long holds in 15 s is below the line");
    s.window(50, 240, 0, 0, 6, 0);
    s.window(50, 240, 0, 0, 6, 0);
    s.settle();
    CHECK(s.cur() == "90/45+synth" && s.settled() && s.L.atBottom(), "%s", s.cur().c_str());
    CHECK(s.L.failCause(2) == ModeLadder::Cause::Stall, "cause: visible stalls");
    CHECK(s.said("long holds=15"), "the log line names the signal that was judged");
    // 底：再差也不動
    const size_t before = s.steps.size();
    for (int i = 0; i < 12; ++i) {
        s.window(60, 340, 0, 0, 8, 20);
    }
    CHECK(s.cur() == "90/45+synth" && s.steps.size() == before, "no action below the bottom: %s", s.cur().c_str());
    CHECK(s.L.bottomHolds() >= 5, "bottom holds counted: %u", s.L.bottomHolds());
    int bottomMsgs = 0;
    for (const std::string& m : s.msgs) {
        bottomMsgs += m.find("nothing below") != std::string::npos ? 1 : 0;
    }
    CHECK(bottomMsgs >= 1 && bottomMsgs <= 2, "bottom logged at most once a minute: %d", bottomMsgs);

    // 沒有補幀可顯示的格（同一張真的影像再顯示一格）用和 1:1 的重複格同一組門檻
    Sim b(caps(144));
    b.startAt(144.0f, 2);
    CHECK(b.cur() == "144/72+synth", "%s", b.cur().c_str());
    b.windows(8, 40, 240, 0, 9);
    CHECK(b.cur() == "144/72+synth", "27 bare slots in 15 s: holds");
    b.windows(4, 40, 240, 0, 20);
    b.settle();
    CHECK(b.cur() == "90/45+synth", "60 bare slots in 15 s: %s", b.cur().c_str());
}

// 中斷（斷流多）不觸發；頭盔端跟不上照降、等待 5 分鐘
void testOutageAndHeadset()
{
    Sim s(caps(144));
    for (int i = 0; i < 8; ++i) {
        s.window(25, 240, 3);
    }
    CHECK(s.cur() == "144/144", "outage windows do not trigger: %s", s.cur().c_str());
    s.window(20, 240, 0, 18);
    s.window(20, 240, 0, 18);
    s.window(20, 240, 0, 18);
    s.settle();
    CHECK(s.cur() == "120/120", "%s", s.cur().c_str());
    CHECK(s.L.failCause(0) == ModeLadder::Cause::Headset && s.L.blockedSecs(0, s.nowUs) > 290, "headset: %u s", s.L.blockedSecs(0, s.nowUs));
    s.windows(40, 0, 180);  // 200 秒平靜、畫質很好
    CHECK(s.cur() == "120/120", "still waiting out the 5 minutes: %s", s.cur().c_str());
    s.windows(25, 0, 180);
    CHECK(s.cur() == "144/144", "tried after 5 minutes: %s", s.cur().c_str());
    // 補幀的模式：中斷的視窗一樣不判
    Sim t(caps(144));
    t.startAt(144.0f, 2);
    for (int i = 0; i < 10; ++i) {
        t.window(30, 240, 4, 0, 8, 10);
    }
    CHECK(t.cur() == "144/72+synth" && t.L.downs() == 0, "outage windows do not trigger in a synthesis mode either");
}

// 失敗記憶與退避（不換面板的那一對，用查核前的順序）：因重複格降下來的，畫質再好也要等；試升失敗直接回原模式、
// 等待加倍；撐過就還原
void testFailureMemoryAndBackoff()
{
    Sim s(caps(144), false, kSynthFirst, kSynthFirstRows);
    s.windows(4, 2, 200);
    s.windows(3, 20, 200);
    s.settle(5);
    CHECK(s.cur() == "144/72+synth" && s.L.cheapSwitches() == 1, "%s", s.cur().c_str());
    const uint64_t downAt = s.nowUs;
    // 畫質很有餘裕，但 60 秒內不升
    while (s.nowUs - downAt < 55 * kSec) {
        s.window(0, 170);
        CHECK(s.cur() == "144/72+synth", "no upgrade on quality headroom alone at %llu s",
              static_cast<unsigned long long>((s.nowUs - downAt) / kSec));
    }
    s.windows(3, 0, 170);
    CHECK(s.cur() == "144/144" && s.L.ups() == 1, "tried after the wait: %s", s.cur().c_str());
    s.settle(5);
    CHECK(s.L.probing(s.nowUs), "probing");
    // 試升失敗：最近兩個視窗的密度到了平時的門檻（合計 ≥ 30、最新 ≥ 10）就判，直接回 144/72＋補幀
    s.window(15, 170);
    CHECK(s.cur() == "144/144", "15 in one window is not enough on its own");
    s.window(16, 170);
    s.settle(5);
    CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 1, "probe failed: %s fails=%u", s.cur().c_str(), s.L.probeFails());
    CHECK(s.L.blockedSecs(0, s.nowUs) > 110 && s.L.blockedSecs(0, s.nowUs) <= 120, "wait doubled to 120 s: %u", s.L.blockedSecs(0, s.nowUs));
    const uint64_t failAt = s.nowUs;
    while (s.nowUs - failAt < 115 * kSec) {
        s.window(0, 170);
    }
    CHECK(s.cur() == "144/72+synth", "still blocked: %s", s.cur().c_str());
    s.windows(3, 0, 170);
    CHECK(s.cur() == "144/144" && s.L.ups() == 2, "second try: %s", s.cur().c_str());
    s.settle(5);
    s.window(15, 170);
    s.window(15, 170);
    s.settle(5);
    CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 2 && s.L.blockedSecs(0, s.nowUs) > 230, "doubled again: %u s",
          s.L.blockedSecs(0, s.nowUs));
    // 第三次撐過 probe：等待還原
    const uint64_t fail2 = s.nowUs;
    while (s.cur() != "144/144" && s.nowUs - fail2 < 400 * kSec) {
        s.window(0, 170);
    }
    CHECK(s.cur() == "144/144" && s.nowUs - fail2 >= 235 * kSec, "third try after %llu s",
          static_cast<unsigned long long>((s.nowUs - fail2) / kSec));
    s.windows(8, 2, 200);
    CHECK(s.cur() == "144/144" && !s.L.probing(s.nowUs) && s.L.blockedSecs(0, s.nowUs) == 0, "held: memory cleared");
    // 之後再降：等待從頭算（60 秒），不是 480
    s.windows(3, 20, 200);
    s.settle(5);
    CHECK(s.cur() == "144/72+synth" && s.L.blockedSecs(0, s.nowUs) <= 60, "fresh wait: %u s", s.L.blockedSecs(0, s.nowUs));
}

// 從底試升（要換面板）：平靜用補幀自己的訊號；失敗直接回底，等待 120 → 240 秒
void testProbeFromBottom()
{
    Sim s(caps(144));
    s.windows(4, 2, 200);
    s.bad(30, 200);
    s.settle();
    CHECK(s.cur() == "90/45+synth" && s.L.downs() == 3, "%s after %u downs", s.cur().c_str(), s.L.downs());
    const uint64_t t0 = s.nowUs;
    // 線路變好了，但晚一格到的重複格還是每 5 秒 12 格（90/45＋補幀在量測的線路上是 5～20）：補幀的平靜不看它。
    // QP 30 → 預估到 144/72＋補幀是 33.1 > 32.5：畫質會頂到上限附近就不升
    s.windows(30, 12, 300, 0, 4);
    CHECK(s.cur() == "90/45+synth", "no upgrade when the predicted QP is near saturation: %s", s.cur().c_str());
    // QP 28.6（10 Mbps 酬載在 90/45＋補幀量到的）→ 預估 31.7 ≤ 32.5：回得去（查核問題 3 的後半）
    s.until("144/72+synth", 7, 12, 286, 0, 4);
    CHECK(s.cur() == "144/72+synth" && s.settled(), "one mode up: %s after %llu s", s.cur().c_str(),
          static_cast<unsigned long long>((s.nowUs - t0) / kSec));
    CHECK(s.steps.back().kind == ModeLadder::Step::Kind::Hz && s.steps.back().hz == 144.0f && s.div == 2, "panel back up at half rate");
    CHECK(s.L.probing(s.nowUs), "probing");
    // 換過面板：第一個視窗不算（host 還在重新鎖定節拍）；之後試升失敗看補幀的訊號——最新一個視窗長停頓 ≥ 4、
    // 和前一個合計 ≥ 10（和平時 15 秒 15 段同樣的密度）
    s.window(60, 315, 0, 0, 14, 0);
    CHECK(s.cur() == "144/72+synth" && s.L.panelSkips() >= 1, "the first window after the panel change is not judged");
    s.window(60, 315, 0, 0, 4, 0);
    CHECK(s.cur() == "144/72+synth", "one window is not enough");
    s.window(60, 315, 0, 0, 5, 0);
    CHECK(s.cur() == "144/72+synth", "4 + 5 holds in 10 s is below the everyday density (was a failure before 12-06)");
    s.window(60, 315, 0, 0, 6, 0);
    s.settle();
    CHECK(s.cur() == "90/45+synth" && s.L.probeFails() == 1, "straight back to the bottom: %s", s.cur().c_str());
    CHECK(s.L.blockedSecs(2, s.nowUs) > 220, "wait doubled to 240 s: %u", s.L.blockedSecs(2, s.nowUs));
    CHECK(s.L.failCause(2) == ModeLadder::Cause::Stall, "cause remembered");
    // 平靜的條件：長停頓每 5 秒 4 段（> 3）就不算平靜，等再久也不試
    s.windows(80, 12, 250, 4, 0);
    CHECK(s.cur() == "90/45+synth" && s.L.ups() == 1, "not calm: %s", s.cur().c_str());
}

// 畫質：流暢與跟手第一。QP ≥ 31 只走「體驗不比現在差」的模式；頂到上限才一次一步往下；降下來的回得去
void testQualityDown()
{
    {
        // 144/144 QP 32 → 120/120（面板降一階的 1:1，預估 30.8）；在 120/120 QP 32 不再動（往下就是真影像減半）
        Sim s(caps(144));
        s.windows(5, 2, 250);  // 開場 20 秒的 QP 不算
        s.windows(4, 2, 320);
        s.settle();
        CHECK(s.cur() == "120/120", "QP 32: %s", s.cur().c_str());
        CHECK(s.L.blockedSecs(0, s.nowUs) == 0 && s.L.failCause(0) == ModeLadder::Cause::Quality, "quality: no timed block");
        // 往下之後 QP 變好了（32 → 30）：核對通過，留在 120/120；之後內容變難、QP 又回到 32 也不再動
        s.windows(6, 2, 300);
        CHECK(s.cur() == "120/120" && s.said("helped") && !s.L.qualityDownOff(), "the step is confirmed: %s", s.cur().c_str());
        s.windows(120, 2, 320);
        CHECK(s.cur() == "120/120" && s.L.downs() == 1 && s.L.ups() == 0, "QP 32 at 120/120 for 10 minutes: stays: %s", s.cur().c_str());
        // 線路變好：QP 25 → 預估回 144/144 是 26.2 ≤ 27
        s.windows(8, 2, 250);
        CHECK(s.cur() == "144/144" && s.L.ups() == 1, "up on headroom: %s", s.cur().c_str());
    }
    {
        // 頂到上限：一次一步。每一步之後 QP 有變好（核對通過）才留下；之後內容變難又頂到上限，再一步
        Sim s(caps(144));
        s.windows(5, 2, 250);
        s.windows(4, 2, 360);
        s.settle();
        CHECK(s.cur() == "120/120" && s.L.downs() == 1, "saturated: one step: %s", s.cur().c_str());
        s.windows(6, 2, 340);
        CHECK(s.cur() == "120/120" && !s.L.qualityDownOff(), "QP 36 -> 34: the step is kept: %s", s.cur().c_str());
        s.until("144/72+synth", 8, 2, 360);
        CHECK(s.cur() == "144/72+synth" && s.L.downs() == 2, "saturated again: next step: %s", s.cur().c_str());
        s.windows(6, 2, 340, 1, 1);
        s.until("90/45+synth", 8, 2, 360, 1, 1);
        CHECK(s.cur() == "90/45+synth" && s.L.downs() == 3, "saturated again: %s", s.cur().c_str());
        s.windows(6, 2, 340, 0, 2);
        CHECK(s.cur() == "90/45+synth" && s.L.qualityReverts() == 0, "kept: %s", s.cur().c_str());
        const size_t n = s.steps.size();
        s.windows(30, 2, 360, 0, 2);
        CHECK(s.cur() == "90/45+synth" && s.steps.size() == n && s.L.bottomHolds() > 0, "bottom");
        // 畫質降下來的回得去：QP 30 → 預估 33.1 還太接近上限；QP 29 → 預估 32.1 ≤ 32.5
        s.windows(30, 2, 300, 0, 2);
        CHECK(s.cur() == "90/45+synth", "QP 30 at the bottom: predicted too close to saturation: %s", s.cur().c_str());
        s.windows(8, 2, 290, 0, 2);
        s.settle();
        CHECK(s.cur() == "144/72+synth" && s.L.ups() == 1, "QP 29: back up: %s", s.cur().c_str());
        // 上去之後量到 QP 32.5（預估 32.1）：不是上限，不會又掉下來
        s.windows(60, 2, 325, 1, 1);
        CHECK(s.cur() == "144/72+synth" && s.L.downs() == 3 && s.L.probeFails() == 0, "holds at QP 32.5: %s", s.cur().c_str());
    }
    {
        // 查核問題 3：10 Mbps 酬載、沒有停頓問題的線路在 144/72＋補幀（QP 31.5）——不可以被畫質推到 90/45＋補幀
        Sim s(caps(144));
        s.startAt(144.0f, 2);
        s.windows(120, 48, 315, 1, 1);  // 10 分鐘；晚一格到的重複格照量測的每 15 秒 144 格
        CHECK(s.cur() == "144/72+synth" && s.L.downs() == 0, "10 Mbps at 144/72+synth: stays (%s, downs=%u)", s.cur().c_str(), s.L.downs());
        // 同一條線路從開場走：144/144 QP 35.8（頂到上限）→ 120/120 QP 31.7 → 停在那裡，不再往下
        Sim t(caps(144));
        const int qp10[] = {358, 317, 315, 286};  // 12-05 量測：同 10 Mbps 酬載各模式的 QP
        for (int i = 0; i < 120; ++i) {
            t.window(2, qp10[t.L.index()], 0, 0, 1, 1);
        }
        CHECK(t.cur() == "120/120" && t.L.downs() == 1 && t.L.ups() == 0, "10 Mbps from the start: %s downs=%u ups=%u", t.cur().c_str(),
              t.L.downs(), t.L.ups());
    }
    {
        // 不能補幀的 1:1 階梯：QP 32 → 120（降一階）→ 還是 32 → 90（降一階，年齡差不多）→ 72 要多 9 ms，不走
        Sim s(caps(144, true, false));
        s.windows(5, 2, 250);
        s.windows(4, 2, 320);
        s.settle();
        CHECK(s.cur() == "120/120", "%s", s.cur().c_str());
        s.windows(6, 2, 300);  // 往下有用（核對通過），之後 QP 又變差
        s.until("90/90", 8, 2, 320);
        CHECK(s.cur() == "90/90", "%s", s.cur().c_str());
        s.windows(6, 2, 300);
        s.windows(60, 2, 320);
        CHECK(s.cur() == "90/90" && s.L.downs() == 2, "90/90 -> 72/72 only when saturated: %s", s.cur().c_str());
        s.until("72/72", 8, 2, 360);
        CHECK(s.cur() == "72/72" && s.L.atBottom(), "saturated: %s", s.cur().c_str());
        s.windows(6, 2, 330);  // 往下前 4 個視窗的平均是 35：要好 1.5 以上才留下
        CHECK(s.cur() == "72/72" && s.L.qualityReverts() == 0, "kept: %s", s.cur().c_str());
        const size_t n = s.steps.size();
        s.windows(10, 30, 360);
        CHECK(s.steps.size() == n && s.cur() == "72/72", "72 is the floor without synthesis");
        // 往上一次一個模式
        s.windows(60, 0, 200);
        CHECK(s.steps.size() > n && s.steps[n].kind == ModeLadder::Step::Kind::Hz && s.steps[n].hz == 90.0f, "first step up is 90");
    }
    {
        // 120 Hz 開場：120/120 → 120/60＋補幀是真影像減半，QP 33 不走；頂到上限才走
        Sim s(caps(120));
        s.windows(5, 2, 250);
        s.windows(60, 2, 330);
        CHECK(s.cur() == "120/120" && s.L.downs() == 0, "%s", s.cur().c_str());
        s.windows(4, 2, 360);
        s.settle(5);
        CHECK(s.cur() == "120/60+synth", "%s", s.cur().c_str());
    }
}

// 穩定的線路：小量的重複格與中等的 QP，5 分鐘不切換
void testStableLine()
{
    Sim s(caps(144));
    const uint32_t reps[] = {3, 7, 0, 9, 4, 12, 2, 6, 8, 1};
    for (int i = 0; i < 60; ++i) {
        s.window(reps[i % 10], 260 + (i % 5) * 10);
    }
    CHECK(s.steps.empty() && s.cur() == "144/144", "no switch in 5 minutes: %zu steps", s.steps.size());
    // 120/120 上、QP 在 27～32 之間晃：不升不降
    Sim t(caps(144));
    t.windows(4, 2, 250);
    t.windows(3, 20, 250);
    t.settle();
    CHECK(t.cur() == "120/120", "%s", t.cur().c_str());
    const size_t n = t.steps.size();
    for (int i = 0; i < 60; ++i) {
        t.window(reps[i % 10], 270 + (i % 6) * 10);
    }
    CHECK(t.steps.size() == n && t.cur() == "120/120", "stays: %zu steps", t.steps.size() - n);
}

// 12-05 量測的線路（RTT 26～28 ms、幾乎沒有補不回的幀）每個模式每 10 秒的實測數字。rep＝預期外的重複格
// （lateNet 的增量）、holds＝一張影像多停 ≥4 格的段數（repRun ge5）、bare＝沒有補幀可顯示的格（repeat − synth shown）。
// 來源：頭盔 log 的 [VIPLE-VR-MTP10] 與 [VIPLE-XR] 10s video，第 40 秒之後（1:1 的 holds 用 ge5，是下限）
struct Meas {
    uint32_t rep, holds, bare;
};
const Meas kLine144[] = {{57, 1, 0}, {78, 0, 0}, {62, 0, 0}, {71, 2, 0}, {38, 0, 0}, {51, 1, 0}, {47, 0, 0}};
const Meas kLine120[] = {{12, 0, 0}, {9, 0, 0}, {8, 0, 0}, {11, 0, 0}, {6, 0, 0}, {10, 0, 0}, {19, 1, 0}};
const Meas kLine72s[] = {{113, 5, 3}, {68, 3, 0}, {100, 3, 2}, {93, 2, 3}, {108, 0, 0}, {95, 0, 0}, {111, 4, 0}};
const Meas kLine45s[] = {{28, 0, 2}, {10, 0, 12}, {25, 0, 10}, {41, 0, 8}, {32, 0, 1}, {15, 1, 10}, {11, 0, 11}};
// 同一晚線路差的幾場（144/144 與 144/72＋補幀取自同一場的前段，90/45＋補幀取自後段）
const Meas kBad144[] = {{233, 11, 0}, {273, 18, 0}, {218, 14, 0}};
const Meas kBad72s[] = {{513, 49, 41}, {477, 42, 53}, {377, 21, 6}};
const Meas kBad45s[] = {{189, 8, 22}, {244, 16, 35}, {222, 10, 16}, {231, 11, 39}, {215, 6, 9}, {217, 5, 26}};
// 查核的正常碼率場次（QP 21～25，但補幀常補不成）的 144/72＋補幀
const Meas kMid72s[] = {{187, 10, 61}, {142, 5, 77}};

template <size_t N> Meas measAt(const Meas (&a)[N], int i)
{
    return a[static_cast<size_t>(i) % N];
}

// 依目前的模式餵一個 10 秒（兩個視窗，各取那 10 秒實測數字的一半；每個視窗都重新看現在在哪個模式——切換後 AutoRate
// 會清掉舊模式量到的視窗）。good＝量測的線路、否則是線路差的那幾場。qpByIdx＝各模式的 QP（×10，依 chain 的位置）
void feed10s(Sim& s, bool good, int i, const int* qpByIdx)
{
    for (int half = 0; half < 2; ++half) {
        const Mode m = s.L.target();
        Meas x;
        if (m.synth) {
            x = m.fps() > 60.0f ? (good ? measAt(kLine72s, i) : measAt(kBad72s, i)) : (good ? measAt(kLine45s, i) : measAt(kBad45s, i));
        }
        else {
            x = m.hz > 130.0f ? (good ? measAt(kLine144, i) : measAt(kBad144, i)) : (good ? measAt(kLine120, i) : measAt(kBad144, i));
        }
        const int qp = qpByIdx[(std::min)(s.L.index(), 3)];
        if (half == 0) {
            s.window(x.rep / 2, qp, 0, 0, x.holds / 2, x.bare / 2);
        }
        else {
            s.window(x.rep - x.rep / 2, qp, 0, 0, x.holds - x.holds / 2, x.bare - x.bare / 2);
        }
    }
}

// 查核問題 1：量測的那條線路上，自動場次 10 分鐘只到 120/120；補幀的兩個模式各自放 10 分鐘都不會被判成撐不住；
// 線路真的差會一路降下去，線路變好回得來
void testMeasuredLine()
{
    const int qp20[] = {286, 275, 262, 244};  // 主場（酬載約 17 Mbps）各模式量到的 QP
    {
        Sim s(caps(144));
        int maxIdx = 0;
        for (int i = 0; i < 60; ++i) {
            feed10s(s, true, i, qp20);
            maxIdx = (std::max)(maxIdx, s.L.index());
        }
        CHECK(s.cur() == "120/120" && maxIdx == 1, "measured line, 10 minutes: %s (lowest index %d, downs=%u ups=%u)", s.cur().c_str(), maxIdx,
              s.L.downs(), s.L.ups());
        CHECK(s.L.panelSwitches() <= 1, "one panel switch in 10 minutes: %u", s.L.panelSwitches());
        std::printf("replay measured line, auto from 144/144, 10 min: ends at %s, lowest mode reached #%d, downs=%u ups=%u probeFails=%u\n",
                    s.cur().c_str(), maxIdx + 1, s.L.downs(), s.L.ups(), s.L.probeFails());
    }
    {
        // 畫質很有餘裕（QP 低）的同一條線路：會試著回 144/144、撐不住直接回 120/120，從頭到尾不低於 120/120
        const int qpLow[] = {240, 230, 220, 200};
        Sim s(caps(144));
        int maxIdx = 0;
        for (int i = 0; i < 60; ++i) {
            feed10s(s, true, i, qpLow);
            maxIdx = (std::max)(maxIdx, s.L.index());
        }
        CHECK(maxIdx == 1 && s.L.index() <= 1, "never below 120/120: lowest index %d, now %s", maxIdx, s.cur().c_str());
        CHECK(s.L.ups() == s.L.probeFails() && s.L.ups() <= 3, "tries of 144/144 are rationed by the backoff: ups=%u probeFails=%u", s.L.ups(),
              s.L.probeFails());
        std::printf("replay measured line with QP headroom, 10 min: ends at %s, lowest #%d, tries of 144/144=%u (failed=%u)\n",
                    s.cur().c_str(), maxIdx + 1, s.L.ups(), s.L.probeFails());
    }
    {
        // 144/72＋補幀單獨放在量測的線路上 10 分鐘：不會被判撐不住（查核前的條件：每 15 秒 125～168 格 ≥ 45，一定掉）
        Sim s(caps(144));
        s.startAt(144.0f, 2);
        const int qpStay[] = {286, 300, 262, 244};  // 平靜的那幾段會往上試 120/120（那不算）；這裡只看會不會往下
        for (int i = 0; i < 60; ++i) {
            feed10s(s, true, i, qpStay);
            CHECK(s.L.index() <= 2, "144/72+synth on the measured line went down at %d s", i * 10);
        }
        CHECK(s.L.downs() == 0, "144/72+synth on the measured line: downs=%u", s.L.downs());
        std::printf("replay measured line, 144/72+synth alone, 10 min: downs=%u, ends at %s\n", s.L.downs(), s.cur().c_str());
    }
    {
        // 90/45＋補幀單獨放在量測的線路上：不會在底被判撐不住，而且回得去（144/72＋補幀或更上面）
        Sim s(caps(144));
        s.startAt(90.0f, 2);
        CHECK(s.cur() == "90/45+synth" && s.L.atBottom(), "%s", s.cur().c_str());
        int firstUp = -1;
        for (int i = 0; i < 60; ++i) {
            feed10s(s, true, i, qp20);
            if (firstUp < 0 && s.L.index() < 3) {
                firstUp = (i + 1) * 10;
            }
        }
        CHECK(s.L.bottomHolds() == 0, "90/45+synth on the measured line is not judged failing: %u", s.L.bottomHolds());
        CHECK(firstUp > 0 && firstUp <= 200 && s.L.index() <= 2, "and it gets back up: first at %d s, now %s", firstUp, s.cur().c_str());
        std::printf("replay measured line, from 90/45+synth, 10 min: bottomHolds=%u, first step up at %d s, ends at %s (downs=%u ups=%u)\n",
                    s.L.bottomHolds(), firstUp, s.cur().c_str(), s.L.downs(), s.L.ups());
    }
    {
        // 線路真的差（12-05 晚上那幾場的數字）：會一路降到底
        Sim s(caps(144));
        const int qpBad[] = {250, 240, 230, 220};
        int atBottom = -1;
        for (int i = 0; i < 30 && atBottom < 0; ++i) {
            feed10s(s, false, i, qpBad);
            if (s.L.atBottom() && s.settled()) {
                atBottom = (i + 1) * 10;
            }
        }
        CHECK(atBottom > 0 && atBottom <= 180, "bad line: at the bottom after %d s (%s)", atBottom, s.cur().c_str());
        std::printf("replay bad line (12-05 night), auto from 144/144: at %s after %d s, downs=%u\n", s.cur().c_str(), atBottom, s.L.downs());
        for (int i = 0; i < 12; ++i) {
            feed10s(s, false, i, qpBad);
        }
        CHECK(s.L.atBottom() && s.L.bottomHolds() > 0 && s.L.ups() == 0, "stays at the bottom while the line is bad");
        // 線路變回量測時的樣子：回得來——回到 120/120（這條線路 144/144 本來就撐不住），不會卡在底
        const uint32_t downsBefore = s.L.downs();
        int back120 = -1;
        for (int i = 0; i < 90; ++i) {
            feed10s(s, true, i, qpBad);
            if (back120 < 0 && s.L.index() <= 1) {
                back120 = (i + 1) * 10;
            }
        }
        CHECK(back120 > 0 && s.L.index() <= 1, "line recovered: back at 120/120 after %d s, now %s", back120, s.cur().c_str());
        std::printf("replay bad line then the measured line: back at 120/120 after %d s; 15 min later at %s (downs since=%u, ups=%u, probeFails=%u)\n",
                    back120, s.cur().c_str(), s.L.downs() - downsBefore, s.L.ups(), s.L.probeFails());
    }
    {
        // 線路變成完全乾淨：一路回到 144/144
        Sim s(caps(144));
        s.windows(4, 2, 200);
        s.bad(30, 200);
        s.settle();
        CHECK(s.L.atBottom(), "%s", s.cur().c_str());
        s.windows(200, 0, 200);
        CHECK(s.cur() == "144/144" && s.L.ups() == 3 && s.L.probeFails() == 0, "clean line: back to the top: %s ups=%u", s.cur().c_str(),
              s.L.ups());
    }
    {
        // 各模式單獨重放 3 分鐘：會不會被判成撐不住，印出來給報告用
        struct Case {
            const char* name;
            float hz;
            int div;
            const Meas* m;
            size_t n;
            bool expectFail;
        };
        const Case cases[] = {
            {"144/72+synth, measured line", 144, 2, kLine72s, sizeof(kLine72s) / sizeof(Meas), false},
            {"90/45+synth, measured line", 90, 2, kLine45s, sizeof(kLine45s) / sizeof(Meas), false},
            {"144/72+synth, bad night", 144, 2, kBad72s, sizeof(kBad72s) / sizeof(Meas), true},
            {"90/45+synth, bad night", 90, 2, kBad45s, sizeof(kBad45s) / sizeof(Meas), true},
            {"144/72+synth, audit run where synthesis was often missing", 144, 2, kMid72s, sizeof(kMid72s) / sizeof(Meas), true},
        };
        for (const Case& k : cases) {
            Sim s(caps(144));
            s.startAt(k.hz, k.div);
            const int start = s.L.index();
            for (int i = 0; i < 18; ++i) {
                const Meas x = k.m[static_cast<size_t>(i) % k.n];
                // QP 30：不觸發畫質，也不夠往上（只看停頓的判定）
                s.window(x.rep / 2, 300, 0, 0, x.holds / 2, x.bare / 2);
                s.window(x.rep - x.rep / 2, 300, 0, 0, x.holds - x.holds / 2, x.bare - x.bare / 2);
            }
            const bool failed = s.L.index() > start || s.L.bottomHolds() > 0;
            CHECK(failed == k.expectFail, "%s: judged failing=%d, expected %d", k.name, failed ? 1 : 0, k.expectFail ? 1 : 0);
            std::printf("replay 3 min, %s: %s\n", k.name, failed ? "judged NOT holding" : "holds");
        }
    }
}

// log：還沒有 QP 視窗時不印「QP 0.0 -> predicted 負數」（查核的小問題）
void testLogWithoutQp()
{
    Sim s(caps(144));
    s.windows(4, 3, 0);
    s.windows(3, 20, 0);
    s.settle();
    CHECK(s.cur() == "120/120", "%s", s.cur().c_str());
    CHECK(s.said("encoder QP not measured yet") && !s.said("QP 0.0") && !s.said("predicted -"), "no made-up QP in the log");
    Sim t(caps(144));
    t.windows(4, 3, 240);
    t.windows(3, 20, 240);
    t.settle();
    CHECK(t.said("encoder QP 24.0 -> predicted 22.8"), "the QP is printed when it is known");
}

// 能力中途變了：面板換不了、host 拒絕半速、一步一直沒走完
void testCapsChanges()
{
    {
        // 往 120/120 的那一步面板換不了 → 只剩 144 Hz 的兩個模式；之後撐不住走 144/72＋補幀，那就是底
        Sim s(caps(144));
        s.hzWorks = false;
        s.windows(4, 2, 240);
        s.windows(3, 20, 240);
        s.settle();
        CHECK(s.L.count() == 2 && s.cur() == "144/144" && s.settled(), "panel cannot switch: %s (%d modes)", s.cur().c_str(), s.L.count());
        s.windows(4, 20, 240);
        s.settle(5);
        CHECK(s.cur() == "144/72+synth" && s.settled() && s.L.atBottom(), "%s", s.cur().c_str());
        const size_t n = s.steps.size();
        s.windows(8, 60, 240, 8, 4);
        CHECK(s.steps.size() == n && s.L.atBottom() && s.L.bottomHolds() > 0, "bottom of the reduced set: no more steps");
    }
    {
        // host 拒絕半速 → 1:1 的階梯；人留在 120/120，之後往 90/90
        Sim s(caps(144));
        s.divWorks = false;
        s.windows(4, 2, 240);
        s.windows(3, 20, 240);
        s.settle();
        CHECK(s.cur() == "120/120", "%s", s.cur().c_str());
        s.windows(8, 20, 240);
        s.settle(20);
        CHECK(s.L.count() == 4 && s.cur() == "120/120" && s.settled(), "half refused: %s (%d modes)", s.cur().c_str(), s.L.count());
        s.windows(8, 20, 240);
        s.settle();
        CHECK(s.cur() == "90/90", "then the 1:1 ladder: %s", s.cur().c_str());
    }
    {
        // 執行端收了要求卻沒有動靜：60 秒後放棄，留在實際的模式
        Sim s(caps(144));
        s.stuck = true;
        s.windows(4, 2, 240);
        s.windows(3, 20, 240);
        CHECK(s.L.inFlight() && s.cur() == "120/120", "in flight");
        for (int i = 0; i < 700; ++i) {
            s.tick();
        }
        CHECK(!s.L.inFlight() && s.cur() == "144/144" && s.L.stepFails() == 1, "gave up: %s", s.cur().c_str());
        CHECK(s.steps.size() >= 5 && s.steps.size() <= 14, "resent every 5 s, not every slot: %zu", s.steps.size());
    }
    {
        // 使用者在頭盔上把面板改成 90：這一場只在 90 上全速 ↔ 半速
        Sim s(caps(144));
        s.windows(4, 2, 240);
        s.hz = 90.0f;
        s.c.panelSwitch = false;
        s.c.fixedHz = 90.0f;
        s.L.onExternalChange(s.nowUs);
        s.settle(5);
        CHECK(s.L.count() == 2 && s.cur() == "90/90" && s.steps.empty(), "pinned at 90: %s", s.cur().c_str());
        s.windows(4, 20, 240);
        s.settle(5);
        CHECK(s.cur() == "90/45+synth" && s.hzSteps == 0, "%s", s.cur().c_str());
    }
}

// dev 的時間表：manual，不自己決定；表外的組合也走得到，步驟和自動的一樣
void testManual()
{
    Sim s(caps(144), true);
    s.bad(6, 360);
    CHECK(s.steps.empty() && s.cur() == "144/144", "manual: no decisions");
    CHECK(s.L.forceTarget(144, 2, s.nowUs), "144s");
    s.settle(5);
    CHECK(s.hz == 144.0f && s.div == 2 && s.settled(), "144/72");
    CHECK(!s.L.forceTarget(144, 2, s.nowUs), "already there");
    CHECK(s.L.forceTarget(120, 1, s.nowUs), "120");
    s.settle();
    CHECK(s.hz == 120.0f && s.div == 1 && s.settled(), "120/120: hz=%.0f div=%d", static_cast<double>(s.hz), s.div);
    CHECK(s.steps[1].kind == ModeLadder::Step::Kind::Hz && s.steps[2].kind == ModeLadder::Step::Kind::Div, "rate at half first, then the divider");
    CHECK(s.L.forceTarget(90, 2, s.nowUs), "90s");
    s.settle();
    CHECK(s.hz == 90.0f && s.div == 2 && s.settled(), "90/45");
    CHECK(s.L.forceTarget(72, 1, s.nowUs), "72 (not in this session's set)");
    s.settle();
    CHECK(s.hz == 72.0f && s.div == 1 && s.settled(), "72/72");
    CHECK(s.L.forceTarget(144, 1, s.nowUs), "144");
    s.settle();
    CHECK(s.hz == 144.0f && s.div == 1 && s.settled() && s.L.downs() == 0 && s.L.ups() == 0, "back at 144/144, no automatic moves counted");
}

// 使用者例子的完整順序（只換表）：144 → 120 → 144/72＋補幀 → 120/60＋補幀
void testUserExampleOrder()
{
    const int n = static_cast<int>(sizeof(kUserExample) / sizeof(kUserExample[0]));
    Sim s(caps(144), false, kUserExample, n);
    s.bad(7, 240);
    s.settle();
    CHECK(s.cur() == "120/120" && s.L.panelSwitches() == 1, "%s", s.cur().c_str());
    s.bad(7, 240);
    s.settle();
    CHECK(s.cur() == "144/72+synth" && s.L.panelSwitches() == 2, "%s", s.cur().c_str());
    s.bad(7, 240);
    s.settle();
    CHECK(s.cur() == "120/60+synth" && s.L.panelSwitches() == 3, "%s", s.cur().c_str());
}

// AutoRate 的兩個新計數（補幀模式的訊號）：holds＝一張影像多停 ≥4 格的段數、bareRep＝沒有補幀可顯示的格
void testSynthSignals()
{
    AutoRate a;
    uint64_t now = 100 * kSec;
    a.reset(now);
    a.setExternal(true);
    a.forceDown(false);
    a.poll(now);
    a.onApplied(2, true, now);
    // 半速＋補幀、144 Hz：每張影像顯示兩格（真的、補出來的）。每 10 張有一張晚一格到（補出來的那一格多停一格）、
    // 每 100 張有一張多停 5 格、每 50 張有一張沒補成（第二格是同一張真的影像）
    uint32_t holds = 0, bare = 0, rep = 0, wins = 0;
    for (int f = 0; f < 72 * 120; ++f) {
        const int extra = f % 100 == 99 ? 5 : (f % 10 == 9 ? 1 : 0);
        const bool noSynth = f % 50 == 25;
        now += 6944;
        a.onSlot(true, now);
        now += 6944;
        a.onSlot(false, now, false, false, 0, noSynth);  // 該有的第二格
        for (int e = 0; e < extra; ++e) {
            now += 6944;
            a.onSlot(false, now, false, false, 0, noSynth);
        }
        xrrate::Window w;
        if (a.takeWindow(&w)) {
            ++wins;
            holds += w.holds;
            bare += w.bareRep;
            rep += w.shortRep;
        }
    }
    // 每個 5 秒視窗約 350 張：長停頓 3～4 段、沒補成 7 格、晚到的重複格約 31＋17 格
    CHECK(wins >= 20, "windows: %u", wins);
    const double perWin = 1.0 / wins;
    CHECK(holds * perWin > 2.5 && holds * perWin < 4.5, "long holds per window: %.1f", holds * perWin);
    CHECK(bare * perWin > 5.0 && bare * perWin < 9.0, "bare slots per window: %.1f (a late-by-one repeat showing the synthesized frame is not bare)",
          bare * perWin);
    CHECK(rep * perWin > 40.0, "late repeats per window: %.1f - the old signal that tripped on every remote line", rep * perWin);
    // 長的停頓裡沒有補幀的格只算前幾格（不讓一次斷流把 bareRep 灌滿）
    AutoRate b;
    now = 100 * kSec;
    b.reset(now);
    b.setExternal(true);
    b.forceDown(false);
    b.poll(now);
    b.onApplied(2, true, now);
    uint32_t maxBare = 0, stalls = 0;
    for (int f = 0; f < 72 * 60; ++f) {
        now += 6944;
        b.onSlot(true, now);
        const int n = f % 200 == 199 ? 60 : 1;  // 每 200 張停 60 格（約 0.4 秒）
        for (int e = 0; e < n; ++e) {
            now += 6944;
            b.onSlot(false, now, false, false, 0, n > 1);
        }
        xrrate::Window w;
        if (b.takeWindow(&w)) {
            maxBare = (std::max)(maxBare, w.bareRep);
            stalls += w.stalls;
        }
    }
    CHECK(maxBare <= 2 * (AutoRate::kShortRunSlots + 2) && stalls >= 5, "a long stall adds at most a few bare slots: max %u per window, stalls %u",
          maxBare, stalls);
}

// 把場次帶到底（90/45＋補幀），再給平靜的視窗直到它試升到 144/72＋補幀（要換面板）並到位
void toProbeFromBottom(Sim& s, int qpX10 = 250)
{
    s.windows(4, 2, 200);
    s.bad(30, 200);
    s.settle();
    for (int i = 0; i < 60 && s.cur() != "144/72+synth"; ++i) {
        s.window(12, qpX10, 0, 0, 0, 4);
    }
    s.settle();
}

// 12-06 B1：試升期間的快速判定不可以比平時「撐不住」的門檻嚴（同樣的每秒密度）
void testProbeNotStricter()
{
    // 常數：2 個視窗的合計＝平時 3 個視窗合計的 2/3（無條件進位），最新一個＝平時「各 ≥」
    CHECK(ModeLadder::kSynthHoldProbeSum == 10 && ModeLadder::kBareProbeSum == 30 && ModeLadder::kRepProbeSum == 30, "sums %u %u %u",
          ModeLadder::kSynthHoldProbeSum, ModeLadder::kBareProbeSum, ModeLadder::kRepProbeSum);
    CHECK(ModeLadder::kSynthHoldProbeSum * 3 >= ModeLadder::kSynthHoldSum * 2 && ModeLadder::kBareProbeSum * 3 >= ModeLadder::kBareSum * 2 &&
              ModeLadder::kRepProbeSum * 3 >= AutoRate::kDownSum * 2,
          "the 10 s density is never below the 15 s one");
    CHECK(ModeLadder::kSynthHoldProbe >= ModeLadder::kSynthHoldEach && ModeLadder::kBareProbe >= ModeLadder::kBareEach &&
              ModeLadder::kRepProbe >= AutoRate::kDownEach,
          "the newest window needs at least the everyday per-window count");
    {
        // 補幀的模式、長停頓每 5 秒 4 段（12-05 晚上 144/72＋補幀平時每個視窗 0～7 段、中位數 3～4）：平時 15 秒 12 段不算
        // 撐不住，試升的 60 秒也要撐得過（舊規則 4＋4 ≥ 8 第二個視窗就判失敗）
        Sim s(caps(144));
        toProbeFromBottom(s);
        CHECK(s.cur() == "144/72+synth" && s.L.probing(s.nowUs), "on trial: %s", s.cur().c_str());
        s.windows(14, 60, 280, 4, 6);
        CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 0 && !s.L.probing(s.nowUs),
              "4 holds per window survives the trial: %s probeFails=%u", s.cur().c_str(), s.L.probeFails());
        CHECK(s.L.blockedSecs(2, s.nowUs) == 0, "survived: memory cleared");
    }
    {
        // 密度到了平時的門檻（5＋5＝10 段／10 秒）：第二個算數的視窗就判
        Sim s(caps(144));
        toProbeFromBottom(s);
        s.window(60, 280, 0, 0, 0, 0);  // 換面板後的第一個視窗（不算）
        s.window(60, 280, 0, 0, 5, 0);
        CHECK(s.cur() == "144/72+synth", "5 holds alone: not yet");
        s.window(60, 280, 0, 0, 5, 0);
        s.settle();
        CHECK(s.cur() == "90/45+synth" && s.L.probeFails() == 1, "5 + 5: failed: %s", s.cur().c_str());
    }
    {
        // 只有一個視窗時它自己要到合計（9 不夠、10 才判）
        Sim s(caps(144));
        toProbeFromBottom(s);
        s.window(60, 280, 0, 0, 0, 0);
        s.window(60, 280, 0, 0, 9, 0);
        CHECK(s.cur() == "144/72+synth", "9 holds in the only window: not yet");
        Sim t(caps(144));
        toProbeFromBottom(t);
        t.window(60, 280, 0, 0, 0, 0);
        t.window(60, 280, 0, 0, 10, 0);
        t.settle();
        CHECK(t.cur() == "90/45+synth" && t.L.probeFails() == 1, "10 holds in the only window: failed: %s", t.cur().c_str());
    }
    {
        // 沒有補幀可顯示的格：14＋15 不判（舊規則 ≥ 12 且合計 ≥ 22 會判）、15＋15 判
        Sim s(caps(144));
        toProbeFromBottom(s);
        s.window(60, 280, 0, 0, 0, 0);
        s.window(60, 280, 0, 0, 0, 14);
        s.window(60, 280, 0, 0, 0, 15);
        CHECK(s.cur() == "144/72+synth", "14 + 15 bare slots: below the everyday density");
        s.window(60, 280, 0, 0, 0, 15);
        s.settle();
        CHECK(s.cur() == "90/45+synth" && s.L.probeFails() == 1, "15 + 15: failed: %s", s.cur().c_str());
    }
    {
        // 1:1（不換面板的那一對，查核前的順序）：12＋12 不判（舊規則會判；平時要 15 秒 45 格）、之後 15＋15 判
        Sim s(caps(144), false, kSynthFirst, kSynthFirstRows);
        s.windows(4, 2, 200);
        s.windows(3, 20, 200);
        s.settle(5);
        for (int i = 0; i < 40 && s.cur() != "144/144"; ++i) {
            s.window(0, 170);
        }
        s.settle(5);
        CHECK(s.cur() == "144/144" && s.L.probing(s.nowUs) && s.L.panelSkips() == 0, "cheap trial, nothing skipped: %s", s.cur().c_str());
        s.window(12, 170);
        s.window(12, 170);
        CHECK(s.cur() == "144/144" && s.L.probeFails() == 0, "12 + 12 repeats: below the everyday density");
        s.window(15, 170);
        s.window(15, 170);
        s.settle(5);
        CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 1, "15 + 15: failed: %s", s.cur().c_str());
    }
}

// 12-06 B2：換面板後的第一個視窗不算（12-05 a6 場 272 秒的試升：切換後 5～10 秒的那個視窗長停頓 14 段、沒有補幀的格 38、
// 晚到的重複格 90——host 換更新率後 latch 與擷取節拍重新鎖定的那 10 秒）
void testPanelSettleWindow()
{
    Sim s(caps(144));
    toProbeFromBottom(s, 208);
    CHECK(s.cur() == "144/72+synth" && s.L.probing(s.nowUs), "on trial: %s", s.cur().c_str());
    const uint32_t skipsBefore = s.L.panelSkips();
    s.window(90, 216, 0, 0, 14, 38);
    CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 0, "a6 replay: the window that killed the trial is not judged: %s", s.cur().c_str());
    CHECK(s.L.panelSkips() == skipsBefore + 1 && s.said("first window after the panel change is not judged"), "logged once");
    // 之後照那一場 144/72＋補幀平時的樣子（每個視窗長停頓 0～7、沒有補幀的格 5～14）：撐過 60 秒
    const uint32_t holds[] = {4, 2, 5, 0, 7, 3, 4, 2, 6, 3, 0, 5, 4};
    for (uint32_t h : holds) {
        s.window(74, 230, 0, 0, h, 9);
    }
    CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 0 && !s.L.probing(s.nowUs), "trial survived: %s fails=%u", s.cur().c_str(),
          s.L.probeFails());
    // 只略過一個：下一個視窗照算（14 段自己就到合計）
    Sim t(caps(144));
    toProbeFromBottom(t, 208);
    t.window(90, 216, 0, 0, 14, 38);
    t.window(90, 216, 0, 0, 14, 0);
    t.settle();
    CHECK(t.cur() == "90/45+synth" && t.L.probeFails() == 1, "only one window is skipped: %s", t.cur().c_str());
    // 往下、換過面板的那一步也一樣：到位後第一個視窗不進歷史（要再 3 個才判得出撐不住）
    Sim d(caps(144));
    d.windows(4, 2, 200);
    d.windows(3, 20, 200);
    d.settle();
    CHECK(d.cur() == "120/120" && d.L.panelSwitches() == 1, "%s", d.cur().c_str());
    const uint32_t before = d.L.panelSkips();
    d.window(40, 200);
    CHECK(d.L.panelSkips() == before + 1, "skipped after a downward panel switch too");
    // 沒換面板的切換不略過
    Sim c(caps(144), false, kSynthFirst, kSynthFirstRows);
    c.windows(4, 2, 200);
    c.windows(3, 20, 200);
    c.settle(5);
    CHECK(c.cur() == "144/72+synth" && c.L.cheapSwitches() == 1, "%s", c.cur().c_str());
    c.window(2, 200, 0, 0, 1, 1);
    CHECK(c.L.panelSkips() == 0, "no skip without a panel change");
}

// 12-06 B3：因畫質往下的那一步，到位約 20 秒後 QP 沒有好至少 1.5 就回原模式，這一場不再因畫質往下
void testQualityCheck()
{
    {
        // 12-05 晚上 q14 場（碼率釘 14 Mbps）：144/72＋補幀 QP 35.7 → 90/45＋補幀 QP 36.6
        Sim s(caps(144));
        s.startAt(144.0f, 2);
        s.windows(5, 50, 357, 2, 2);
        s.windows(4, 50, 357, 2, 2);
        s.settle();
        CHECK(s.cur() == "90/45+synth" && s.L.downs() == 1 && s.L.qualityCheckPending(), "saturated: down: %s", s.cur().c_str());
        const uint64_t at = s.nowUs;
        while (s.cur() == "90/45+synth" && s.nowUs - at < 60 * kSec) {
            s.window(15, 366, 0, 0, 1, 2);
        }
        s.settle();
        CHECK(s.cur() == "144/72+synth" && s.settled(), "QP did not improve: back: %s", s.cur().c_str());
        CHECK((s.nowUs - at) / kSec >= 8 && (s.nowUs - at) / kSec <= 32, "about 20 s after the step (8 s of it before this point): %llu s",
              static_cast<unsigned long long>((s.nowUs - at) / kSec));
        CHECK(s.L.qualityReverts() == 1 && s.L.qualityDownOff() && !s.L.qualityCheckPending(), "quality steps are off for the session");
        CHECK(s.said("stepping down did not improve the picture") && s.said("no longer moves the mode down"), "logged");
        CHECK(!s.L.probing(s.nowUs) && s.L.probeFails() == 0 && s.L.ups() == 0, "going back is not a trial");
        // 之後 10 分鐘 QP 一直頂著：不再往下
        const size_t n = s.steps.size();
        s.windows(120, 50, 357, 2, 2);
        CHECK(s.cur() == "144/72+synth" && s.steps.size() == n && s.L.downs() == 1, "stays for 10 minutes: %s downs=%u", s.cur().c_str(),
              s.L.downs());
        // 停頓的那一條照常
        s.bad(6, 357);
        s.settle();
        CHECK(s.cur() == "90/45+synth" && s.L.downs() == 2, "stalls still move it down: %s", s.cur().c_str());
    }
    {
        // 門檻：好 1.4 不夠（回去）、好 1.5 留下
        Sim a(caps(144));
        a.windows(5, 2, 250);
        a.windows(4, 2, 320);
        a.settle();
        CHECK(a.cur() == "120/120", "%s", a.cur().c_str());
        a.windows(6, 2, 306);
        a.settle();
        CHECK(a.cur() == "144/144" && a.L.qualityReverts() == 1 && a.L.qualityDownOff(), "1.4 better is not enough: %s", a.cur().c_str());
        a.windows(60, 2, 330);
        CHECK(a.cur() == "144/144" && a.L.downs() == 1, "QP 33 at 144/144 afterwards: stays: %s", a.cur().c_str());
        Sim b(caps(144));
        b.windows(5, 2, 250);
        b.windows(4, 2, 320);
        b.settle();
        b.windows(6, 2, 305);
        b.settle();
        CHECK(b.cur() == "120/120" && b.L.qualityReverts() == 0 && !b.L.qualityDownOff() && b.said("helped"), "1.5 better is kept: %s",
              b.cur().c_str());
    }
    {
        // host 之後沒有再給 QP：核對不了，留在新的模式、不停用
        Sim s(caps(144));
        s.windows(5, 2, 250);
        s.windows(4, 2, 320);
        s.settle();
        s.windows(12, 2, 0);
        CHECK(s.cur() == "120/120" && !s.L.qualityDownOff() && !s.L.qualityCheckPending(), "no QP after the step: %s", s.cur().c_str());
    }
    {
        // 因停頓往下的不核對
        Sim s(caps(144));
        s.windows(4, 2, 200);
        s.windows(3, 20, 200);
        s.settle();
        CHECK(s.cur() == "120/120" && !s.L.qualityCheckPending(), "no check after a step for repeats");
        s.windows(8, 2, 200);
        CHECK(s.cur() == "120/120" && s.L.qualityReverts() == 0, "%s", s.cur().c_str());
    }
}

// 12-06 B4：沒有補幀可顯示的格分原因（只給 log 用；判斷不分）
void testBareBy()
{
    using xrsynth::NoSynth;
    // 補成了
    CHECK(xrsynth::noSynthAfterPass(true, true, false, false, true) == NoSynth::None, "synthesized");
    // 用 host 的向量：這一張的沒收到／前一張的沒收到所以沒得核對 → 向量
    CHECK(xrsynth::noSynthAfterPass(false, true, false, false, false) == NoSynth::Vectors, "this frame's vectors did not arrive");
    CHECK(xrsynth::noSynthAfterPass(false, true, true, false, true) == NoSynth::Vectors, "nothing to check against");
    // host 重送上一張（本來就沒有向量）、向量在但別的原因沒補、不用 host 的向量 → 其他
    CHECK(xrsynth::noSynthAfterPass(false, true, false, true, false) == NoSynth::Other, "repeat marker");
    CHECK(xrsynth::noSynthAfterPass(false, true, true, false, false) == NoSynth::Other, "vectors present, not used");
    CHECK(xrsynth::noSynthAfterPass(false, false, false, false, false) == NoSynth::Other, "local estimation");
    xrsynth::BareBy by;
    by.add(NoSynth::Vectors);
    by.add(NoSynth::Vectors);
    by.add(NoSynth::Pending);
    by.add(NoSynth::Skipped);
    by.add(NoSynth::Other);
    by.add(NoSynth::None);  // 讀到的時候剛好換了一張：算其他
    CHECK(by.vectors == 2 && by.pending == 1 && by.skipped == 1 && by.other == 2 && by.late() == 2 && by.total() == 6,
          "vectors=%u pending=%u skipped=%u other=%u", by.vectors, by.pending, by.skipped, by.other);
    // 2.0.437：§VR-SWAP-REUSE 自己決定不補的格另外一欄，只有它不進判斷
    by.add(NoSynth::Reuse);
    by.add(NoSynth::Reuse);
    by.add(NoSynth::Reuse);
    CHECK(by.reuse == 3 && by.skipped == 1 && by.late() == 5 && by.total() == 9 && by.judged() == 6, "reuse=%u skipped=%u judged=%u",
          by.reuse, by.skipped, by.judged());
    CHECK(!xrsynth::bareJudged(NoSynth::Reuse), "our own swapchain skip is not a sign of a line that cannot keep up");
    CHECK(xrsynth::bareJudged(NoSynth::Skipped) && xrsynth::bareJudged(NoSynth::Vectors) && xrsynth::bareJudged(NoSynth::Pending) &&
              xrsynth::bareJudged(NoSynth::Other) && xrsynth::bareJudged(NoSynth::None),
          "everything else still counts (the user sees the real picture held for one more slot)");
}

// 2.0.437：§VR-SWAP-REUSE 自己略過補幀的格不算進模式表的判斷（往下、平靜、試升失敗三處）。
// 2.0.436 真頭盔：144/72＋補幀三次往下與唯一一次試升失敗全部是沒有補幀的格 46～101／15 秒（長停頓 4～11），其中大半是
// 這一種；那個模式只撐 30～45 秒。補幀運算來不及（Skipped）與向量沒到（Vectors）照舊算。

// 半速＋補幀、144 Hz 的一段串流：每 perNoSynth 張有一張沒補成（原因 why），經過 XrContext 那兩行的分類餵給 AutoRate，
// 結算出來的視窗交給 sink。每 10 張另有一張晚一格到（補出來的那一格多停一格：不是 bare）
template <typename Sink>
void feedSynthStream(AutoRate& a, uint64_t& now, int frames, int perNoSynth, xrsynth::NoSynth why, Sink&& sink)
{
    for (int f = 0; f < frames; ++f) {
        const bool noSynth = perNoSynth > 0 && f % perNoSynth == perNoSynth / 2;
        // xrcontext.cpp：bare＝不是新影像、正在補幀、沒有補出來的影像可顯示；算不算看原因
        const bool bareCounts = noSynth && xrsynth::bareJudged(why);
        const bool bareReuse = noSynth && !bareCounts;
        now += 6944;
        a.onSlot(true, now);
        now += 6944;
        a.onSlot(false, now, false, false, 0, bareCounts, bareReuse);
        if (f % 10 == 9) {
            now += 6944;
            a.onSlot(false, now, false, false, 0, false, false);
        }
        xrrate::Window w;
        if (a.takeWindow(&w)) {
            sink(w);
        }
    }
}

AutoRate halfRateExternal(uint64_t now)
{
    AutoRate a;
    a.reset(now);
    a.setExternal(true);
    a.forceDown(false);
    a.poll(now);
    a.onApplied(2, true, now);
    return a;
}

void testReuseNotJudged()
{
    using xrsynth::NoSynth;
    // 1. AutoRate 的計數：Reuse 進 bareReuse、不進 bareRep；其餘照舊進 bareRep
    {
        uint64_t now = 100 * kSec;
        AutoRate a = halfRateExternal(now);
        uint32_t bare = 0, reuse = 0, wins = 0;
        feedSynthStream(a, now, 72 * 60, 12, NoSynth::Reuse, [&](const xrrate::Window& w) {
            ++wins;
            bare += w.bareRep;
            reuse += w.bareReuse;
        });
        CHECK(wins >= 8 && bare == 0 && reuse >= wins * 25, "reuse skips: bareRep=%u bareReuse=%u in %u windows", bare, reuse, wins);
        now = 100 * kSec;
        AutoRate b = halfRateExternal(now);
        bare = reuse = wins = 0;
        feedSynthStream(b, now, 72 * 60, 12, NoSynth::Skipped, [&](const xrrate::Window& w) {
            ++wins;
            bare += w.bareRep;
            reuse += w.bareReuse;
        });
        CHECK(wins >= 8 && reuse == 0 && bare >= wins * 25, "busy skips: bareRep=%u bareReuse=%u in %u windows", bare, reuse, wins);
        // 長停頓裡 bareReuse 也只數前幾格（和 bareRep 同一個算法）
        now = 100 * kSec;
        AutoRate c = halfRateExternal(now);
        uint32_t maxReuse = 0;
        for (int f = 0; f < 72 * 60; ++f) {
            now += 6944;
            c.onSlot(true, now);
            const int n = f % 200 == 199 ? 60 : 1;
            for (int e = 0; e < n; ++e) {
                now += 6944;
                c.onSlot(false, now, false, false, 0, false, n > 1);
            }
            xrrate::Window w;
            if (c.takeWindow(&w)) {
                maxReuse = (std::max)(maxReuse, w.bareReuse);
                CHECK(w.bareRep == 0, "nothing judged");
            }
        }
        CHECK(maxReuse >= 1 && maxReuse <= 2 * (AutoRate::kShortRunSlots + 2), "a long stall adds at most a few: %u", maxReuse);
    }
    // 2. 往下（端到端）：144/72＋補幀、每 12 張有一張沒補成（每 5 秒約 30 格，15 秒約 90 格＝2.0.436 那幾次的量）。
    //    原因是 §VR-SWAP-REUSE → 3 分鐘都不往下（平靜滿 60 秒之後還會往上試 120/120）；同樣的量原因是補幀運算來不及
    //    或向量沒到 → 照舊往下
    for (const NoSynth why : {NoSynth::Reuse, NoSynth::Skipped, NoSynth::Vectors, NoSynth::Pending, NoSynth::Other}) {
        Sim s(caps(144));
        s.startAt(144.0f, 2);
        CHECK(s.cur() == "144/72+synth", "starts at %s", s.cur().c_str());
        uint64_t now = 100 * kSec;
        AutoRate a = halfRateExternal(now);
        uint32_t maxBare = 0, maxReuse = 0;
        feedSynthStream(a, now, 72 * 180, 12, why, [&](const xrrate::Window& w) {
            maxBare = (std::max)(maxBare, w.bareRep);
            maxReuse = (std::max)(maxReuse, w.bareReuse);
            if (s.cur() == "144/72+synth") {
                s.windowFrom(w, 260);
            }
        });
        s.settle();
        if (why == NoSynth::Reuse) {
            CHECK(s.cur() == "120/120" && s.L.downs() == 0 && s.L.ups() == 1,
                  "reuse skips (%u per window) do not move the mode down, and the line counts as calm: %s downs=%u ups=%u", maxReuse,
                  s.cur().c_str(), s.L.downs(), s.L.ups());
            CHECK(maxBare == 0 && maxReuse >= 25, "per window: bare=%u reuse=%u", maxBare, maxReuse);
        }
        else {
            CHECK(s.cur() == "90/45+synth" && s.L.downs() == 1, "why=%d (%u bare per window) still moves the mode down: %s downs=%u",
                  static_cast<int>(why), maxBare, s.cur().c_str(), s.L.downs());
            CHECK(s.said("slots with no synthesized frame=") && s.said("own swapchain skips 0, not judged"), "the reason line names both counts");
        }
    }
    // 3. 往下的那一行把兩種數字都印出來（reuse 很多、另外真的撐不住時）
    {
        Sim s(caps(144));
        s.startAt(144.0f, 2);
        s.reuseEach = 31;
        s.until("90/45+synth", 10, 60, 260, 0, 16);
        CHECK(s.cur() == "90/45+synth" && s.said("slots with no synthesized frame=48") && s.said("own swapchain skips 93, not judged"),
              "both counts in the step line: %s", s.cur().c_str());
    }
    // 4. 試升：到位後每個視窗 reuse 30 格、其餘 6 格（長停頓 2 段）→ 不算失敗、撐過試升期；同樣 30 格是算數的那一種 → 失敗
    {
        Sim s(caps(144));
        toProbeFromBottom(s);
        CHECK(s.cur() == "144/72+synth" && s.L.probing(s.nowUs), "on trial: %s", s.cur().c_str());
        s.reuseEach = 30;
        s.windows(14, 60, 280, 2, 6);
        CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 0 && !s.L.probing(s.nowUs),
              "reuse skips do not fail the trial: %s probeFails=%u", s.cur().c_str(), s.L.probeFails());
        Sim t(caps(144));
        toProbeFromBottom(t);
        t.window(60, 280, 0, 0, 0, 0);  // 換面板後的第一個視窗（不算）
        t.windows(2, 60, 280, 2, 30);
        t.settle();
        CHECK(t.cur() == "90/45+synth" && t.L.probeFails() == 1, "the same count of judged slots does: %s probeFails=%u", t.cur().c_str(),
              t.L.probeFails());
    }
    // 5. 平靜：在底（90/45＋補幀）每個視窗 reuse 30 格、其餘 4 格 → 照樣算平靜、會試升；30 格是算數的那一種 → 不試升
    {
        Sim s(caps(144));
        s.reuseEach = 30;
        toProbeFromBottom(s);
        CHECK(s.cur() == "144/72+synth" && s.L.ups() == 1, "calm despite reuse skips: %s ups=%u", s.cur().c_str(), s.L.ups());
        Sim t(caps(144));
        t.windows(4, 2, 200);
        t.bad(30, 200);
        t.settle();
        CHECK(t.cur() == "90/45+synth", "at the bottom: %s", t.cur().c_str());
        const uint32_t upsBefore = t.L.ups();
        t.windows(60, 12, 250, 0, 30);
        CHECK(t.cur() == "90/45+synth" && t.L.ups() == upsBefore, "30 judged slots per window is not calm: %s", t.cur().c_str());
    }
}

// AutoRate／HzLadder 的新入口
void testExecutors()
{
    // AutoRate：外部控制時不自己決定，視窗照交
    AutoRate a;
    uint64_t now = 100 * kSec;
    a.reset(now);
    a.setExternal(true);
    int wins = 0;
    uint32_t lastRep = 0;
    for (int slot = 0; slot < 144 * 60; ++slot) {
        now += 6944;
        a.onSlot(slot % 10 != 0, now);  // 每 10 格重複一格
        xrrate::Window w;
        if (a.takeWindow(&w)) {
            ++wins;
            lastRep = w.shortRep;
        }
        CHECK(a.poll(now).div == 0, "no own decision at slot %d", slot);
    }
    CHECK(wins >= 8 && lastRep > 50, "windows handed out: %d (last %u repeats)", wins, lastRep);
    CHECK(!a.forceUp(), "already at full rate");
    CHECK(a.forceDown(false), "forceDown");
    AutoRate::Request r = a.poll(now);
    CHECK(r.div == 2 && a.pending(), "request sent");
    a.onApplied(2, true, now);
    CHECK(a.div() == 2 && !a.pending() && !a.probing(now), "applied");
    for (int slot = 0; slot < 144 * 120; ++slot) {
        now += 6944;
        a.onSlot(slot % 2 == 0, now);
        CHECK(a.poll(now).div == 0, "half rate, calm for 2 minutes: still no own decision");
    }
    CHECK(a.forceUp(), "forceUp");
    r = a.poll(now);
    CHECK(r.div == 1, "up request");
    a.onApplied(1, true, now);
    CHECK(a.div() == 1 && !a.probing(now), "no AutoRate probe under external control");
    // 更新率剛換完的那一格排的分頻要求不可以被 noteRateChanged 清掉
    CHECK(a.forceDown(false), "queued");
    a.noteRateChanged(now);
    CHECK(a.poll(now).div == 2, "still sent after the refresh rate changed");
    a.onApplied(2, true, now);
    CHECK(a.forceUp(), "queued up");
    a.noteRateChanged(now);
    CHECK(a.poll(now).div == 1, "still sent");
    a.onApplied(1, true, now);
    // 不是外部控制：行為和原本一樣（會自己降）
    AutoRate b;
    now = 100 * kSec;
    b.reset(now);
    bool decided = false;
    for (int slot = 0; slot < 144 * 60 && !decided; ++slot) {
        now += 6944;
        b.onSlot(slot % 10 != 0, now);
        decided = b.poll(now).div == 2;
    }
    CHECK(decided, "legacy AutoRate still decides on its own");

    // HzLadder：半速中也能換更新率，只要一半不低於 host 的下限
    HzLadder h;
    now = 200 * kSec;
    h.configure(nullptr, 0, 144.0f, now, true, true);
    h.onPanel(144.0f, now);
    now += 3 * kSec;
    HzLadder::Action q = h.poll(now);
    CHECK(q.kind == HzLadder::Action::Kind::SendHost && q.reason == HzLadder::Reason::Query, "query");
    h.onHostReply(q.seq, true, 144.0f, true, now);
    h.setStreamState(2, true);
    h.poll(now);
    CHECK(!h.forceSwitch(90.0f, now), "the dev entry still refuses at half rate");
    CHECK(!h.modeSwitch(72.0f, now, HzLadder::Reason::RepeatDown), "72 Hz at half rate would be 36 fps");
    CHECK(h.modeSwitch(90.0f, now, HzLadder::Reason::RepeatDown), "90 Hz at half rate is 45 fps");
    HzLadder::Action p = h.poll(now);
    CHECK(p.kind == HzLadder::Action::Kind::RequestPanel && p.hz == 90.0f && p.path == HzLadder::PanelPath::Settings, "panel first");
    h.onPanelRequestResult(true, now);
    now += 3 * kSec;
    h.onPanel(90.0f, now);
    HzLadder::Action sh = h.poll(now);
    CHECK(sh.kind == HzLadder::Action::Kind::SendHost && sh.hz == 90.0f, "then the host");
    h.onHostReply(sh.seq, true, 90.0f, true, now);
    CHECK(h.state() == HzLadder::State::Idle && HzLadder::sameHz(h.hostHz(), 90.0f), "switched at half rate");
    // manual：自己不做決定（QP 很差也不動）
    for (int i = 0; i < 400; ++i) {
        now += 100 * kMs;
        if (i % 10 == 0) {
            h.onHostStatus(90.0f, true, 360, now);
        }
        CHECK(h.poll(now).kind == HzLadder::Action::Kind::None, "manual ladder makes no decision");
    }
}

}  // namespace

int main()
{
    testChains();
    testPureFunctions();
    testRepeatDown();
    testOutageAndHeadset();
    testFailureMemoryAndBackoff();
    testProbeFromBottom();
    testQualityDown();
    testStableLine();
    testMeasuredLine();
    testLogWithoutQp();
    testSynthSignals();
    testProbeNotStricter();
    testPanelSettleWindow();
    testQualityCheck();
    testBareBy();
    testReuseNotJudged();
    testCapsChanges();
    testManual();
    testUserExampleOrder();
    testExecutors();
    std::printf("%s: %d checks, %d failed\n", g_Fail == 0 ? "PASS" : "FAIL", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
