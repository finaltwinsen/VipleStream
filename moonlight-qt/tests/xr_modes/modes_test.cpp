// VipleStream 2.0 §VR-MODES（2026-12-05）：模式表的純邏輯單元測試（不連 Qt、不連 OpenXR）。
// 測 streaming/xr/xrmodes.h 的 xrrate::ModeLadder（表的子集合、往下往上、遲滯、失敗記憶、退避、切換的步驟），
// 以及它用到的 AutoRate／HzLadder 新入口（setExternal／takeWindow／forceUp、modeSwitch）。
// 建置：g++ -std=c++17 -I../../app modes_test.cpp -o modes_test（見 build.sh）
#include "streaming/xr/xrmodes.h"
#include "streaming/xr/xrratehz.h"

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

    // 過 5 秒並結算一個視窗：短重複 rep 格、host 的 QP（×10；0＝沒有）、斷流次數、頭盔端佔的格數
    void window(uint32_t rep, int qpX10, uint32_t stalls = 0, uint32_t headset = 0)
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
        w.slotCount = 700;
        L.onWindow(w, nowUs);
        tick();
    }
    void windows(int n, uint32_t rep, int qpX10)
    {
        for (int i = 0; i < n; ++i) {
            window(rep, qpX10);
        }
    }
    std::string cur() const { return ModeLadder::name(L.target()).s; }
    bool settled() const { return !L.inFlight() && L.atTarget(); }
};

// 使用者 12-05 舉例的順序：144 > 120 > 72＋補幀 > 90 > 60＋補幀 > 72 > 45＋補幀
const ModeRow kUserExample[] = {
    {0.0f, 1, false}, {120.0f, 1, false}, {0.0f, 2, true}, {90.0f, 1, false}, {120.0f, 2, true}, {72.0f, 1, false}, {90.0f, 2, true},
};

void testChains()
{
    CHECK(chainOf(caps(144)) == "144/144 > 144/72+synth > 90/45+synth", "%s", chainOf(caps(144)).c_str());
    // host 的向量不會跟著更新率換預算（舊 host）：沒有「降面板＋補幀」
    CHECK(chainOf(caps(144, true, true, true, false)) == "144/144 > 144/72+synth", "%s", chainOf(caps(144, true, true, true, false)).c_str());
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
    // 量到的更新率不是整數（143.9）也認得
    ModeLadder::Caps c1439 = caps(144);
    c1439.startHz = 143.9f;
    c1439.rungs[0] = 143.9f;
    CHECK(chainOf(c1439) == "144/144 > 144/72+synth > 90/45+synth", "%s", chainOf(c1439).c_str());
    // 換成使用者例子的順序：只改表，規則不變（90/90、72/72 排在 72 fps 的模式之後、串流沒有更低，所以走不到）
    const int n = static_cast<int>(sizeof(kUserExample) / sizeof(kUserExample[0]));
    CHECK(chainOf(caps(144), kUserExample, n) == "144/144 > 120/120 > 144/72+synth > 120/60+synth > 90/45+synth", "%s",
          chainOf(caps(144), kUserExample, n).c_str());
    CHECK(chainOf(caps(144, true, false), kUserExample, n) == "144/144 > 120/120 > 90/90 > 72/72", "%s",
          chainOf(caps(144, true, false), kUserExample, n).c_str());
}

void testPureFunctions()
{
    Mode m144 {144.0f, 1, false, 0}, m72s {144.0f, 2, true, 1}, m45s {90.0f, 2, true, 4}, m90 {90.0f, 1, false, 3}, m72 {72.0f, 1, false, 5};
    // 預估 QP：幀率減半 −6，補幀 +3
    CHECK(ModeLadder::predictQpX10(320, m144, m72s) == 290, "%d", ModeLadder::predictQpX10(320, m144, m72s));
    CHECK(ModeLadder::predictQpX10(290, m72s, m144) == 320, "%d", ModeLadder::predictQpX10(290, m72s, m144));
    CHECK(ModeLadder::predictQpX10(340, m144, m45s) == 269, "%d", ModeLadder::predictQpX10(340, m144, m45s));
    CHECK(ModeLadder::predictQpX10(300, m144, m90) == 259, "%d", ModeLadder::predictQpX10(300, m144, m90));
    CHECK(ModeLadder::predictQpX10(300, m72s, m45s) == 259, "%d", ModeLadder::predictQpX10(300, m72s, m45s));
    CHECK(ModeLadder::cheap(m144, m72s) && !ModeLadder::cheap(m72s, m45s) && ModeLadder::cheap(m90, m45s), "cheap");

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
}

// 重複格：開場 → 半速＋補幀（不換面板）→ 90/45＋補幀（換面板）→ 底，不再動
void testRepeatDown()
{
    Sim s(caps(144));
    s.windows(4, 3, 240);
    CHECK(s.cur() == "144/144" && s.steps.empty(), "calm: %s", s.cur().c_str());
    s.windows(3, 20, 240);  // 15 秒 60 格
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "144/72+synth" && s.settled(), "%s", s.cur().c_str());
    CHECK(s.hzSteps == 0 && s.divSteps == 1, "cheap: hz=%d div=%d", s.hzSteps, s.divSteps);
    CHECK(s.L.cheapSwitches() == 1 && s.L.panelSwitches() == 0 && s.L.downs() == 1, "counters");
    CHECK(s.L.failCause(0) == ModeLadder::Cause::Repeat && s.L.blockedSecs(0, s.nowUs) > 50, "failure memory on 144/144: %u s",
          s.L.blockedSecs(0, s.nowUs));
    // 半速＋補幀還是一樣差：再往下要換面板——在這個模式至少停留 30 秒
    s.windows(3, 20, 240);
    CHECK(s.cur() == "144/72+synth" && s.hzSteps == 0, "not yet: a panel step needs 30 s in the current mode");
    s.windows(3, 20, 240);
    for (int i = 0; i < 60; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "90/45+synth" && s.settled(), "%s", s.cur().c_str());
    CHECK(s.hzSteps == 1 && s.divSteps == 1 && s.steps.back().kind == ModeLadder::Step::Kind::Hz && s.steps.back().hz == 90.0f,
          "one step: hz at half rate (hz=%d div=%d)", s.hzSteps, s.divSteps);
    CHECK(s.L.panelSwitches() == 1 && s.L.atBottom(), "panel switch counted, at bottom");
    // 底：再差也不動
    const size_t before = s.steps.size();
    s.windows(12, 30, 340);
    CHECK(s.cur() == "90/45+synth" && s.steps.size() == before, "no action below the bottom: %s", s.cur().c_str());
    CHECK(s.L.bottomHolds() >= 5, "bottom holds counted: %u", s.L.bottomHolds());
    int bottomMsgs = 0;
    for (const std::string& m : s.msgs) {
        bottomMsgs += m.find("nothing below") != std::string::npos ? 1 : 0;
    }
    CHECK(bottomMsgs >= 1 && bottomMsgs <= 2, "bottom logged at most once a minute: %d", bottomMsgs);
}

// 中斷（斷流多）不觸發；頭盔端跟不上照降、等待 5 分鐘
void testOutageAndHeadset()
{
    Sim s(caps(144));
    for (int i = 0; i < 6; ++i) {
        s.window(25, 240, 3);
    }
    CHECK(s.cur() == "144/144", "outage windows do not trigger: %s", s.cur().c_str());
    s.window(20, 240, 0, 18);
    s.window(20, 240, 0, 18);
    s.window(20, 240, 0, 18);
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "144/72+synth", "%s", s.cur().c_str());
    CHECK(s.L.failCause(0) == ModeLadder::Cause::Headset && s.L.blockedSecs(0, s.nowUs) > 290, "headset: %u s", s.L.blockedSecs(0, s.nowUs));
    s.windows(40, 0, 180);  // 200 秒平靜、畫質很好
    CHECK(s.cur() == "144/72+synth", "still waiting out the 5 minutes: %s", s.cur().c_str());
    s.windows(25, 0, 180);
    CHECK(s.cur() == "144/144", "tried after 5 minutes: %s", s.cur().c_str());
}

// 失敗記憶與退避：因重複格降下來的，畫質再好也要等；試升失敗直接回原模式、等待加倍；撐過就還原
void testFailureMemoryAndBackoff()
{
    Sim s(caps(144));
    s.windows(4, 2, 200);
    s.windows(3, 20, 200);
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "144/72+synth", "%s", s.cur().c_str());
    const uint64_t downAt = s.nowUs;
    // 畫質很有餘裕（QP 17 → 預估 20），但 60 秒內不升
    while (s.nowUs - downAt < 55 * kSec) {
        s.window(0, 170);
        CHECK(s.cur() == "144/72+synth", "no upgrade on quality headroom alone at %llu s",
              static_cast<unsigned long long>((s.nowUs - downAt) / kSec));
    }
    s.windows(3, 0, 170);
    CHECK(s.cur() == "144/144" && s.L.ups() == 1, "tried after the wait: %s", s.cur().c_str());
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    CHECK(s.L.probing(s.nowUs), "probing");
    // 試升失敗：一個視窗就判，直接回 144/72＋補幀
    s.window(8, 170);
    s.window(15, 170);
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "144/72+synth" && s.L.probeFails() == 1, "probe failed: %s fails=%u", s.cur().c_str(), s.L.probeFails());
    CHECK(s.L.blockedSecs(0, s.nowUs) > 110 && s.L.blockedSecs(0, s.nowUs) <= 120, "wait doubled to 120 s: %u", s.L.blockedSecs(0, s.nowUs));
    const uint64_t failAt = s.nowUs;
    while (s.nowUs - failAt < 115 * kSec) {
        s.window(0, 170);
    }
    CHECK(s.cur() == "144/72+synth", "still blocked: %s", s.cur().c_str());
    s.windows(3, 0, 170);
    CHECK(s.cur() == "144/144" && s.L.ups() == 2, "second try: %s", s.cur().c_str());
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    s.window(15, 170);
    s.window(15, 170);
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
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
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "144/72+synth" && s.L.blockedSecs(0, s.nowUs) <= 60, "fresh wait: %u s", s.L.blockedSecs(0, s.nowUs));
}

// 從底試升（要換面板）失敗：直接回底；等待 120 → 240 秒
void testProbeFromBottom()
{
    Sim s(caps(144));
    s.windows(4, 2, 200);
    s.windows(3, 20, 200);
    s.windows(6, 20, 200);
    for (int i = 0; i < 60; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "90/45+synth", "%s", s.cur().c_str());
    const uint64_t t0 = s.nowUs;
    // QP 23 → 預估到 144/72＋補幀是 27.1 > 27：畫質沒有餘裕就不升
    s.windows(30, 0, 230);
    CHECK(s.cur() == "90/45+synth", "no upgrade without quality headroom: %s", s.cur().c_str());
    // QP 20 → 預估 24.1：可以；而且已經過了 120 秒
    s.windows(7, 0, 200);
    for (int i = 0; i < 60; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "144/72+synth" && s.settled(), "one mode up: %s after %llu s", s.cur().c_str(),
          static_cast<unsigned long long>((s.nowUs - t0) / kSec));
    CHECK(s.steps.back().kind == ModeLadder::Step::Kind::Hz && s.steps.back().hz == 144.0f && s.div == 2, "panel back up at half rate");
    // 試升失敗（畫質：換面板的 probe 是 60 秒，4 個視窗有 3 個 QP ≥ 31）
    s.windows(4, 3, 330);
    for (int i = 0; i < 60; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "90/45+synth" && s.L.probeFails() == 1, "straight back to the bottom: %s", s.cur().c_str());
    CHECK(s.L.blockedSecs(1, s.nowUs) > 220, "wait doubled to 240 s: %u", s.L.blockedSecs(1, s.nowUs));
    CHECK(s.L.failCause(1) == ModeLadder::Cause::Quality, "cause remembered");
}

// 畫質：便宜的一步預估 ≤ 30 就走；不夠就直接到預估夠好的；頂到上限先走便宜的一步
void testQualityDown()
{
    {
        Sim s(caps(144));
        s.windows(5, 2, 250);  // 開場 20 秒的 QP 不算
        s.windows(4, 2, 320);  // 144/72＋補幀預估 29.0
        for (int i = 0; i < 5; ++i) {
            s.tick();
        }
        CHECK(s.cur() == "144/72+synth", "QP 32: %s", s.cur().c_str());
        CHECK(s.L.blockedSecs(0, s.nowUs) == 0 && s.L.failCause(0) == ModeLadder::Cause::Quality, "quality: no timed block");
        // 那裡量到 QP 28：不再降，也不升（預估回 144/144 是 31）
        s.windows(30, 2, 280);
        CHECK(s.cur() == "144/72+synth" && s.L.downs() == 1 && s.L.ups() == 0, "holds: %s", s.cur().c_str());
        // 線路變好：QP 23 → 預估 26 ≤ 27
        s.windows(8, 2, 230);
        CHECK(s.cur() == "144/144" && s.L.ups() == 1, "up on headroom: %s", s.cur().c_str());
    }
    {
        Sim s(caps(144));
        s.windows(5, 2, 250);
        s.windows(4, 2, 345);  // 144/72＋補幀預估 31.5（還會再觸發）、90/45＋補幀預估 27.4
        for (int i = 0; i < 80; ++i) {
            s.tick();
        }
        CHECK(s.cur() == "90/45+synth" && s.settled(), "QP 34.5: %s", s.cur().c_str());
        CHECK(s.steps.size() == 2 && s.steps[0].kind == ModeLadder::Step::Kind::Div && s.steps[1].kind == ModeLadder::Step::Kind::Hz,
              "divider first, then the rate at half: %zu steps", s.steps.size());
    }
    {
        Sim s(caps(144));
        s.windows(5, 2, 250);
        s.windows(4, 2, 360);  // 頂到上限
        for (int i = 0; i < 5; ++i) {
            s.tick();
        }
        CHECK(s.cur() == "144/72+synth", "saturated: the cheap step first: %s", s.cur().c_str());
    }
    {
        // 不能補幀的 1:1 階梯：QP 32 → 120 預估 30.4 不夠、90 預估 27.9 夠
        Sim s(caps(144, true, false));
        s.windows(5, 2, 250);
        s.windows(4, 2, 320);
        for (int i = 0; i < 60; ++i) {
            s.tick();
        }
        CHECK(s.cur() == "90/90", "skips 120: %s", s.cur().c_str());
        // 往上一次一個模式：90 → 120（不是直接 144）
        s.windows(40, 0, 200);
        CHECK(s.cur() == "120/120" || s.cur() == "144/144", "%s", s.cur().c_str());
        CHECK(s.L.ups() >= 1 && s.steps[1].hz == 120.0f, "first step up is 120: %.0f", static_cast<double>(s.steps[1].hz));
    }
    {
        Sim s(caps(144, true, false));
        s.windows(5, 2, 250);
        s.windows(4, 2, 360);
        for (int i = 0; i < 60; ++i) {
            s.tick();
        }
        CHECK(s.cur() == "72/72" && s.L.atBottom(), "saturated, next step needs the panel anyway: straight to the bottom: %s", s.cur().c_str());
        const size_t n = s.steps.size();
        s.windows(10, 30, 360);
        CHECK(s.steps.size() == n && s.cur() == "72/72", "72 is the floor without synthesis");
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
    // 半速＋補幀上、QP 在 25～30 之間晃：不升不降
    Sim t(caps(144));
    t.windows(3, 20, 250);
    for (int i = 0; i < 5; ++i) {
        t.tick();
    }
    const size_t n = t.steps.size();
    for (int i = 0; i < 60; ++i) {
        t.window(reps[i % 10], 250 + (i % 6) * 10);
    }
    CHECK(t.steps.size() == n && t.cur() == "144/72+synth", "stays: %zu steps", t.steps.size() - n);
}

// 能力中途變了：面板換不了、host 拒絕半速、一步一直沒走完
void testCapsChanges()
{
    {
        // 往 90/45＋補幀的那一步面板換不了 → 只剩 144 Hz 的兩個模式，留在 144/72＋補幀
        Sim s(caps(144));
        s.windows(3, 20, 240);
        for (int i = 0; i < 5; ++i) {
            s.tick();
        }
        s.hzWorks = false;
        s.windows(6, 20, 240);
        for (int i = 0; i < 80; ++i) {
            s.tick();
        }
        CHECK(s.L.count() == 2 && s.cur() == "144/72+synth" && s.settled(), "panel cannot switch: %s (%d modes)", s.cur().c_str(), s.L.count());
        const size_t n = s.steps.size();
        s.windows(8, 25, 240);
        CHECK(s.steps.size() == n && s.L.atBottom(), "bottom of the reduced set: no more steps");
    }
    {
        // host 拒絕半速 → 1:1 的階梯；人還在 144/144
        Sim s(caps(144));
        s.divWorks = false;
        s.windows(3, 20, 240);
        for (int i = 0; i < 20; ++i) {
            s.tick();
        }
        CHECK(s.L.count() == 4 && s.cur() == "144/144" && s.settled(), "half refused: %s (%d modes)", s.cur().c_str(), s.L.count());
        s.windows(8, 20, 240);
        for (int i = 0; i < 60; ++i) {
            s.tick();
        }
        CHECK(s.cur() == "120/120" || s.cur() == "90/90", "then the 1:1 ladder: %s", s.cur().c_str());
    }
    {
        // 執行端收了要求卻沒有動靜：60 秒後放棄，留在實際的模式
        Sim s(caps(144));
        s.stuck = true;
        s.windows(3, 20, 240);
        CHECK(s.L.inFlight() && s.cur() == "144/72+synth", "in flight");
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
        for (int i = 0; i < 5; ++i) {
            s.tick();
        }
        CHECK(s.L.count() == 2 && s.cur() == "90/90" && s.steps.empty(), "pinned at 90: %s", s.cur().c_str());
        s.windows(4, 20, 240);
        for (int i = 0; i < 5; ++i) {
            s.tick();
        }
        CHECK(s.cur() == "90/45+synth" && s.hzSteps == 0, "%s", s.cur().c_str());
    }
}

// dev 的時間表：manual，不自己決定；表外的組合也走得到，步驟和自動的一樣
void testManual()
{
    Sim s(caps(144), true);
    s.windows(6, 30, 360);
    CHECK(s.steps.empty() && s.cur() == "144/144", "manual: no decisions");
    CHECK(s.L.forceTarget(144, 2, s.nowUs), "144s");
    for (int i = 0; i < 5; ++i) {
        s.tick();
    }
    CHECK(s.hz == 144.0f && s.div == 2 && s.settled(), "144/72");
    CHECK(!s.L.forceTarget(144, 2, s.nowUs), "already there");
    CHECK(s.L.forceTarget(120, 1, s.nowUs), "120 (not in this session's set)");
    for (int i = 0; i < 80; ++i) {
        s.tick();
    }
    CHECK(s.hz == 120.0f && s.div == 1 && s.settled(), "120/120: hz=%.0f div=%d", static_cast<double>(s.hz), s.div);
    CHECK(s.steps[1].kind == ModeLadder::Step::Kind::Hz && s.steps[2].kind == ModeLadder::Step::Kind::Div, "rate at half first, then the divider");
    CHECK(s.L.forceTarget(90, 2, s.nowUs), "90s");
    for (int i = 0; i < 80; ++i) {
        s.tick();
    }
    CHECK(s.hz == 90.0f && s.div == 2 && s.settled(), "90/45");
    CHECK(s.L.forceTarget(72, 1, s.nowUs), "72");
    for (int i = 0; i < 80; ++i) {
        s.tick();
    }
    CHECK(s.hz == 72.0f && s.div == 1 && s.settled(), "72/72");
    CHECK(s.L.forceTarget(144, 1, s.nowUs), "144");
    for (int i = 0; i < 80; ++i) {
        s.tick();
    }
    CHECK(s.hz == 144.0f && s.div == 1 && s.settled() && s.L.downs() == 0 && s.L.ups() == 0, "back at 144/144, no automatic moves counted");
}

// 使用者例子的順序（只換表）：重複格 144 → 120 → 144/72＋補幀；往上一次一個
void testUserExampleOrder()
{
    const int n = static_cast<int>(sizeof(kUserExample) / sizeof(kUserExample[0]));
    Sim s(caps(144), false, kUserExample, n);
    s.windows(6, 20, 240);
    for (int i = 0; i < 60; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "120/120" && s.L.panelSwitches() == 1, "%s", s.cur().c_str());
    s.windows(6, 20, 240);
    for (int i = 0; i < 80; ++i) {
        s.tick();
    }
    CHECK(s.cur() == "144/72+synth" && s.L.panelSwitches() == 2, "%s", s.cur().c_str());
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
    testCapsChanges();
    testManual();
    testUserExampleOrder();
    testExecutors();
    std::printf("%s: %d checks, %d failed\n", g_Fail == 0 ? "PASS" : "FAIL", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
