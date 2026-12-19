// VipleStream 2.0 §VR-SYNTH-AUTO（2026-12-05）：自動半速時自動補幀的純邏輯單元測試（不連 Qt、不連 OpenXR）。
// 測的是 streaming/xr/xrrateauto.h 的 xrrate::SynthGate，以及它接在 xrrate::AutoRate 後面時的整段行為
// （網路變差 → 降半速 → 開補幀 → 網路變好 → 試升全速 → 關補幀 → 試升失敗 → 再開）。
// 建置：g++ -std=c++17 -I../../app synth_gate_test.cpp -o synth_gate_test（見 build.sh）
#include "streaming/xr/xrrateauto.h"
#include "streaming/xr/xrsynthguard.h"

#include <cstdio>
#include <vector>

using xrrate::AutoRate;
using xrrate::SynthGate;

static int g_Fail = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

namespace {

constexpr uint64_t kSec = 1000000ull;

// 一段模擬：顯示 hz、每個顯示格餵一次 AutoRate 與 SynthGate（和 XrContext::pcvrRateSlot 同樣的順序：
// 先收 host 的回覆、再更新補幀的判斷、再餵這一格、再看要不要送要求）。host 在 replyDelayUs 之後套用要求。
struct Sim {
    explicit Sim(int hzIn, bool armedIn = true, bool dualIn = false) : hz(hzIn), armed(armedIn), dual(dualIn) {}

    struct Event {
        uint64_t atUs;
        bool on;        // 補幀變成開或關
        int div;        // 那一刻 host 套用的分頻
        uint64_t sinceApplyUs;  // 距離最近一次 host 套用分頻多久
    };

    // 跑 seconds 秒；badEvery > 0＝每這麼多張新影像就晚到一格（一格預期外的重複），0＝網路正常
    void run(double seconds, int badEvery)
    {
        const uint64_t periodUs = kSec / static_cast<uint64_t>(hz);
        const uint64_t endUs = nowUs + static_cast<uint64_t>(seconds * 1e6);
        while (nowUs < endUs) {
            nowUs += periodUs;
            if (pendingDiv != 0 && nowUs >= pendingAtUs) {
                appliedDiv = pendingDiv;  // XrContext::onPcvrRateApplied：m_RateDiv 馬上換
                rate.onApplied(pendingDiv, true, nowUs);
                pendingDiv = 0;
                lastApplyUs = nowUs;
                applies++;
            }
            // 同 XrContext::pcvrRateSlot：單顯卡只看備不備妥；一卡一眼另外看整場有沒有原因不能補
            const bool allowed = xrsynth::synthAllowed(dual, block);
            if (armed && gate.update(allowed, appliedDiv, nowUs)) {
                events.push_back({nowUs, gate.on(), appliedDiv, nowUs - lastApplyUs});
            }
            bool newFrame = false;
            if (slotsUntilNew == 0) {
                newFrame = true;
                frames++;
                slotsUntilNew = static_cast<uint32_t>(appliedDiv) - 1u;
                if (badEvery > 0 && frames % static_cast<uint64_t>(badEvery) == 0) {
                    slotsUntilNew += 1;  // 下一張晚一格到
                }
            }
            else {
                slotsUntilNew--;
            }
            // 補幀開著時，同一張影像的第二格顯示的是合成的那一半：對 AutoRate 來說一樣是「不是新影像」的一格
            if (!newFrame && gate.on()) {
                synthSlots++;
            }
            if (!newFrame && !gate.on() && appliedDiv == 1) {
                fullRateRepeats++;
            }
            rate.onSlot(newFrame, nowUs);
            const AutoRate::Request r = rate.poll(nowUs);
            if (r.div != 0) {
                pendingDiv = r.div;
                pendingAtUs = nowUs + replyDelayUs;
                requests++;
            }
        }
    }

    int hz;
    bool armed;
    bool dual;
    xrsynth::SynthBlock block = xrsynth::SynthBlock::None;
    uint64_t replyDelayUs = 50000;
    uint64_t nowUs = 1000 * kSec;  // 不從 0 開始：實際的時鐘也不是
    AutoRate rate;
    SynthGate gate;
    int appliedDiv = 1;
    int pendingDiv = 0;
    uint64_t pendingAtUs = 0;
    uint64_t lastApplyUs = 0;
    uint32_t slotsUntilNew = 0;
    uint64_t frames = 0;
    uint64_t synthSlots = 0;
    uint64_t fullRateRepeats = 0;
    int requests = 0;
    int applies = 0;
    std::vector<Event> events;
};

void testStatics()
{
    // 備妥：設定是自動、而且不是開場就選半速
    CHECK(SynthGate::armed(true, false), "auto");
    CHECK(!SynthGate::armed(false, false), "full only");
    CHECK(!SynthGate::armed(true, true), "manual half wins over the auto flag");
    CHECK(!SynthGate::armed(false, true), "manual half");
    // 開場就選半速並補幀：半速要成立（協定下限 60 Hz）
    CHECK(SynthGate::manualOn(true, true, 144, 60), "144 -> 72");
    CHECK(SynthGate::manualOn(true, true, 120, 60), "120 -> 60");
    CHECK(!SynthGate::manualOn(true, true, 90, 60), "90 -> 45 is below the minimum: synthesis would never be shown");
    CHECK(!SynthGate::manualOn(true, true, 72, 60), "72 -> 36");
    CHECK(!SynthGate::manualOn(true, false, 144, 60), "half without synth");
    CHECK(!SynthGate::manualOn(false, true, 144, 60), "synth without half");
    CHECK(!SynthGate::manualOn(true, true, 0, 60), "unknown refresh rate");
    // §VR-MV-HALF：/launch 帶不帶 vrMvHalf=1——備妥、補幀方式是 auto（0）、不是模擬頭盔
    CHECK(SynthGate::asksHostHalfVectors(true, 0, false), "armed + auto mode");
    CHECK(!SynthGate::asksHostHalfVectors(false, 0, false), "not armed (full only, or manual half)");
    CHECK(!SynthGate::asksHostHalfVectors(true, 1, false), "server mode: the auto session is not armed, nothing to ask for");
    CHECK(!SynthGate::asksHostHalfVectors(true, 2, false), "local mode never uses host vectors");
    CHECK(!SynthGate::asksHostHalfVectors(true, 3, false), "game mode");
    CHECK(!SynthGate::asksHostHalfVectors(true, 0, true), "emulated headset has no automatic half rate");
    // host 的回覆：要了、而且 vrSrvFruc=1 與 vrMvHalf=1 都回了才算同意
    CHECK(SynthGate::hostHalfVectorsAgreed(true, true, true), "new host");
    CHECK(!SynthGate::hostHalfVectorsAgreed(true, false, false), "old host: neither key comes back -> local estimate");
    CHECK(!SynthGate::hostHalfVectorsAgreed(true, true, false), "vectors without the half-only confirmation");
    CHECK(!SynthGate::hostHalfVectorsAgreed(true, false, true), "half-only without vectors");
    CHECK(!SynthGate::hostHalfVectorsAgreed(false, true, true), "not asked (manual half + synth uses vrSrvFruc)");
}

void testGateAlone()
{
    const uint64_t t0 = 500 * kSec;
    {
        // 全速：永遠不開、也不回報變化
        SynthGate g;
        for (int i = 0; i < 2000; i++) {
            CHECK(!g.update(true, 1, t0 + static_cast<uint64_t>(i) * 6944), "full rate changed at %d", i);
        }
        CHECK(!g.on() && g.ons() == 0 && g.offs() == 0, "full rate: on=%d ons=%u offs=%u", g.on(), g.ons(), g.offs());
    }
    {
        // 半速要連續維持 kOnHoldUs 才開
        SynthGate g;
        CHECK(!g.update(true, 2, t0), "on at once");
        CHECK(!g.update(true, 2, t0 + SynthGate::kOnHoldUs - 1), "on before the hold");
        CHECK(!g.on(), "still off");
        CHECK(g.update(true, 2, t0 + SynthGate::kOnHoldUs), "not on after the hold");
        CHECK(g.on() && g.ons() == 1, "on=%d ons=%u", g.on(), g.ons());
        CHECK(!g.update(true, 2, t0 + 10 * kSec), "reported a change while staying on");
        // 升回全速的那一刻就關
        CHECK(g.update(true, 1, t0 + 10 * kSec + 1), "not off at full rate");
        CHECK(!g.on() && g.offs() == 1, "on=%d offs=%u", g.on(), g.offs());
        // 馬上又半速：除了 kOnHoldUs，還要離上次關掉滿 kReOnMinUs
        const uint64_t off = t0 + 10 * kSec + 1;
        CHECK(!g.update(true, 2, off + 1000), "re-on at once");
        CHECK(!g.update(true, 2, off + 1000 + SynthGate::kOnHoldUs), "re-on after the hold but inside the re-on gap");
        CHECK(!g.update(true, 2, off + SynthGate::kReOnMinUs - 1), "re-on just before the gap ends");
        CHECK(g.update(true, 2, off + SynthGate::kReOnMinUs), "not re-on after the gap");
        CHECK(g.on() && g.ons() == 2, "on=%d ons=%u", g.on(), g.ons());
    }
    {
        // 半速中途被改回全速、不到 kOnHoldUs 又半速：計時從頭算
        SynthGate g;
        g.update(true, 2, t0);
        g.update(true, 2, t0 + 900000);
        CHECK(!g.update(true, 1, t0 + 950000), "an off was reported although it never went on");
        CHECK(!g.update(true, 2, t0 + 1000000), "on: the hold did not restart");
        CHECK(!g.update(true, 2, t0 + 1900000), "on before the restarted hold");
        CHECK(g.update(true, 2, t0 + 2000000), "not on after the restarted hold");
    }
    {
        // 不允許（一幀兩張影像的場次、沒備妥）：半速再久也不開；開著的時候變成不允許就關
        SynthGate g;
        for (int i = 0; i < 100; i++) {
            CHECK(!g.update(false, 2, t0 + static_cast<uint64_t>(i) * kSec), "on while not allowed");
        }
        SynthGate h;
        h.update(true, 2, t0);
        h.update(true, 2, t0 + 2 * kSec);
        CHECK(h.on(), "setup");
        CHECK(h.update(false, 2, t0 + 3 * kSec) && !h.on(), "stayed on after it became not allowed");
    }
    {
        // 時鐘從 0 開始也一樣（第一格的時刻是 0）
        SynthGate g;
        CHECK(!g.update(true, 2, 0), "on at t=0");
        CHECK(!g.update(true, 2, SynthGate::kOnHoldUs - 1), "on before the hold (t0=0)");
        CHECK(g.update(true, 2, SynthGate::kOnHoldUs), "not on after the hold (t0=0)");
        CHECK(g.update(true, 1, SynthGate::kOnHoldUs + 1), "not off");
        CHECK(!g.update(true, 2, SynthGate::kOnHoldUs + 2 + SynthGate::kOnHoldUs), "re-on inside the gap (t0=0)");
    }
    {
        // 時刻倒退（時鐘來源換了）：兩個等待都從那一格重新起算，不可以因為無號相減而馬上開
        SynthGate g;
        g.update(true, 2, t0 + 10 * kSec);
        CHECK(!g.update(true, 2, t0), "on when the clock went backwards during the hold");
        CHECK(!g.update(true, 2, t0 + SynthGate::kOnHoldUs - 1), "on before the restarted hold (clock went backwards)");
        CHECK(g.update(true, 2, t0 + SynthGate::kOnHoldUs), "not on after the restarted hold (clock went backwards)");
        CHECK(g.update(true, 1, t0 + 20 * kSec), "not off");
        CHECK(!g.update(true, 2, t0 + 2 * kSec), "re-on: hold restarted at an earlier time");
        CHECK(!g.update(true, 2, t0 + 2 * kSec + SynthGate::kOnHoldUs), "re-on inside the gap after the clock went backwards");
        CHECK(g.update(true, 2, t0 + 2 * kSec + SynthGate::kReOnMinUs), "not re-on after the gap (clock went backwards)");
    }
    {
        // host 每 0.8 秒在半速與全速之間跳：半速從來沒有連續滿 kOnHoldUs，一次都不開
        SynthGate g;
        int div = 2;
        uint64_t t = t0;
        for (int i = 0; i < 20000; i++) {
            t += 6944;
            if (i % 115 == 0) {
                div = 3 - div;
            }
            CHECK(!g.update(true, div, t), "changed while the host flaps every 0.8 s (i=%d)", i);
        }
        CHECK(g.ons() == 0 && g.offs() == 0, "flapping host: ons=%u offs=%u", g.ons(), g.offs());
    }
}

// 對照組：網路正常的全速場次——不降速、補幀一次都不開（「全速時行為和以前完全相同」在判斷這一層的意思）
void testFullRateControl(int hz)
{
    Sim s(hz);
    s.run(600.0, 0);
    CHECK(s.requests == 0, "%d Hz clean: requests=%d", hz, s.requests);
    CHECK(s.events.empty() && !s.gate.on() && s.gate.ons() == 0, "%d Hz clean: gate events=%zu ons=%u", hz, s.events.size(), s.gate.ons());
    CHECK(s.synthSlots == 0, "%d Hz clean: synthSlots=%llu", hz, static_cast<unsigned long long>(s.synthSlots));
    // 偶爾晚一格（每 5 秒 3～4 格，遠低於降速門檻）也一樣
    Sim t(hz);
    t.run(600.0, hz * 3 / 2);
    CHECK(t.requests == 0 && t.gate.ons() == 0, "%d Hz light: requests=%d ons=%u", hz, t.requests, t.gate.ons());
}

// 強制進出半速兩次：差 → 好 → 試升時又差（退回半速）→ 好（升回全速、撐過試升）
void testDownUpTwice(int hz)
{
    Sim s(hz);
    const int bad = hz / 5;  // 每秒 5 格預期外的重複（每 5 秒 25 格：3 個視窗 75 ≥ 45，每個 ≥ 10）
    s.run(20.0, 0);          // 開場的穩定期
    CHECK(s.rate.div() == 1 && !s.gate.on(), "%d Hz: start div=%d on=%d", hz, s.rate.div(), s.gate.on());
    s.run(60.0, bad);        // 網路變差 → 降半速
    CHECK(s.appliedDiv == 2, "%d Hz: bad network did not go to half rate (div=%d downs=%u)", hz, s.appliedDiv, s.rate.downs());
    CHECK(s.gate.on() && s.gate.ons() == 1, "%d Hz: half rate but synthesis is not on (ons=%u)", hz, s.gate.ons());
    CHECK(s.events.size() == 1 && s.events[0].on && s.events[0].div == 2 && s.events[0].sinceApplyUs >= SynthGate::kOnHoldUs &&
              s.events[0].sinceApplyUs < SynthGate::kOnHoldUs + 100000,
          "%d Hz: first on came %llu us after the host applied div=2 (events=%zu)", hz,
          s.events.empty() ? 0ull : static_cast<unsigned long long>(s.events[0].sinceApplyUs), s.events.size());
    const uint64_t synthAfterDown = s.synthSlots;
    CHECK(synthAfterDown > 0, "%d Hz: no synthesized slots while at half rate", hz);

    // 網路變好 → 等滿 60 秒、30 秒乾淨 → 試升（一升上去就停，接著要測試升期內又變差）
    for (int i = 0; i < 150 && s.appliedDiv == 2; i++) {
        s.run(1.0, 0);
    }
    CHECK(s.appliedDiv == 1 && s.rate.ups() == 1, "%d Hz: clean network did not try full rate (div=%d ups=%u)", hz, s.appliedDiv, s.rate.ups());
    CHECK(!s.gate.on() && s.gate.offs() == 1, "%d Hz: full rate but synthesis is still on (offs=%u)", hz, s.gate.offs());
    CHECK(s.events.size() == 2 && !s.events[1].on && s.events[1].div == 1 && s.events[1].sinceApplyUs == 0,
          "%d Hz: off did not come in the same slot as div=1 (events=%zu, since=%llu us)", hz, s.events.size(),
          s.events.size() >= 2 ? static_cast<unsigned long long>(s.events[1].sinceApplyUs) : 0ull);
    const uint64_t synthAtUp = s.synthSlots;

    // 試升期（30 秒）內又變差 → 退回半速 → 再開補幀
    s.run(40.0, hz / 8);
    CHECK(s.appliedDiv == 2 && s.rate.probeFails() == 1, "%d Hz: failed probe did not return to half rate (div=%d probeFails=%u)", hz,
          s.appliedDiv, s.rate.probeFails());
    CHECK(s.gate.on() && s.gate.ons() == 2, "%d Hz: back at half rate but synthesis is not on again (ons=%u)", hz, s.gate.ons());
    CHECK(s.events.size() == 3 && s.events[2].on && s.events[2].atUs - s.events[1].atUs >= SynthGate::kReOnMinUs,
          "%d Hz: second on came too soon after the off (events=%zu)", hz, s.events.size());
    CHECK(s.synthSlots > synthAtUp, "%d Hz: no synthesized slots in the second half-rate period", hz);

    // 再變好：試升失敗過一次，等待加倍（120 秒）；這次撐過試升，留在全速
    s.run(260.0, 0);
    CHECK(s.appliedDiv == 1 && s.rate.ups() == 2, "%d Hz: second recovery did not reach full rate (div=%d ups=%u)", hz, s.appliedDiv,
          s.rate.ups());
    CHECK(!s.gate.on() && s.gate.ons() == 2 && s.gate.offs() == 2, "%d Hz: end state on=%d ons=%u offs=%u", hz, s.gate.on(), s.gate.ons(),
          s.gate.offs());
    const uint64_t synthEnd = s.synthSlots;
    s.run(60.0, 0);
    CHECK(s.synthSlots == synthEnd, "%d Hz: synthesized slots kept growing at full rate", hz);
    CHECK(s.requests == s.applies && s.requests == 4, "%d Hz: requests=%d applies=%d", hz, s.requests, s.applies);
}

// 沒備妥（設定不是自動），或一卡一眼而整場有原因不能補：AutoRate 照樣升降，補幀一次都不開
void testNotArmedOrBlocked(int hz)
{
    const xrsynth::SynthBlock blocks[] = {xrsynth::SynthBlock::None, xrsynth::SynthBlock::DirectPassFailed,
                                          xrsynth::SynthBlock::SynthFailed, xrsynth::SynthBlock::Load};
    for (int which = 0; which < 4; which++) {
        Sim s(hz, which != 0, which != 0);  // 0＝沒備妥；其餘＝備妥、一卡一眼、被擋住
        s.block = blocks[which];
        s.run(20.0, 0);
        s.run(60.0, hz / 5);
        CHECK(s.appliedDiv == 2, "%d Hz case %d: did not go to half rate", hz, which);
        s.run(120.0, 0);
        CHECK(s.events.empty() && s.gate.ons() == 0 && s.synthSlots == 0, "%d Hz case %d: synthesis was used (ons=%u)", hz, which,
              s.gate.ons());
    }
}

// §VR-SYNTH-DUAL：一卡一眼的場次沒有被擋住時和單顯卡完全一樣；中途被擋住就關、原因消失再開（間隔照 SynthGate 的規則）
void testDual(int hz)
{
    Sim one(hz), two(hz, true, true);
    for (Sim* s : {&one, &two}) {
        s->run(20.0, 0);
        s->run(60.0, hz / 5);
        s->run(150.0, 0);
    }
    CHECK(two.gate.ons() > 0 && two.synthSlots > 0, "%d Hz dual: synthesis never came on", hz);
    CHECK(one.events.size() == two.events.size() && one.synthSlots == two.synthSlots, "%d Hz dual differs from single (%zu/%zu events)", hz,
          one.events.size(), two.events.size());
    for (size_t i = 0; i < one.events.size() && i < two.events.size(); i++) {
        CHECK(one.events[i].atUs == two.events[i].atUs && one.events[i].on == two.events[i].on, "%d Hz dual: event %zu differs", hz, i);
    }

    Sim s(hz, true, true);
    s.run(20.0, 0);
    s.run(60.0, hz / 5);
    CHECK(s.gate.on() && s.appliedDiv == 2, "%d Hz dual: setup", hz);
    s.block = xrsynth::SynthBlock::SynthFailed;
    s.run(0.5, hz / 5);
    CHECK(!s.gate.on() && s.appliedDiv == 2, "%d Hz dual: blocked but still on, or the rate changed (div=%d)", hz, s.appliedDiv);
    const uint64_t offUs = s.events.back().atUs;
    s.block = xrsynth::SynthBlock::None;
    s.run(10.0, hz / 5);
    CHECK(s.gate.on() && s.events.back().atUs - offUs >= SynthGate::kReOnMinUs, "%d Hz dual: did not come back on, or too early", hz);
}

// §VR-SYNTH-LOADGUARD：補幀的負擔太重時暫停、退避重試
void testLoadGuard()
{
    using G = xrrate::SynthLoadGuard;
    using V = G::Verdict;
    const uint64_t t0 = 500 * kSec, win = G::kWindowUs;
    const uint32_t p144 = 6944, p90 = 11111;
    const auto w = [](uint32_t due, uint32_t late, uint32_t n, uint32_t typ, uint32_t p95, uint32_t period) {
        G::Window x;
        x.due = due; x.pending = late; x.samples = n; x.typUs = typ; x.p95Us = p95; x.periodUs = period;
        return x;
    };
    // 一個視窗的判斷與邊界
    CHECK(G::judge(w(360, 0, 360, 2000, 3000, p144)) == V::Ok, "light");
    CHECK(G::judge(w(360, 120, 360, 2000, 3000, p144)) == V::Ok, "late frames with a short pass: that is the network");
    CHECK(G::judge(w(360, 36, 360, 3472, 6000, p144)) == V::Late, "10%% late, half a period");
    CHECK(G::judge(w(360, 35, 360, 3472, 6000, p144)) == V::Ok, "just under 10%%");
    CHECK(G::judge(w(360, 36, 360, 3471, 6000, p144)) == V::Ok, "just under half a period");
    CHECK(G::judge(w(50, 9, 45, 5000, 6000, p144)) == V::Ok, "fewer than 10 slots");
    CHECK(G::judge(w(360, 11, 50, 6000, 6945, p144)) == V::Slow, "p95 over one period and 3%% missed");
    CHECK(G::judge(w(360, 10, 50, 6000, 6945, p144)) == V::Ok, "p95 over one period, under 3%% missed");
    CHECK(G::judge(w(353, 0, 361, 6750, 6950, p144)) == V::Ok, "2026-12-20 headset: over by 0.01 ms but every slot filled");
    CHECK(G::judge(w(100, 4, 100, 6000, 9000, p144)) == V::Ok && G::judge(w(100, 5, 100, 6000, 9000, p144)) == V::Slow, "at least 5 slots");
    {
        // 下一張已經在等：補幀不到一個週期就做完的話是網路把影像擠在一起，不算
        G::Window x = w(360, 0, 360, 6000, 6900, p144);
        x.skipped = 200;
        CHECK(x.late() == 0 && G::judge(x) == V::Ok, "bunched frames with a pass that fits");
        x.p95Us = 7000;
        CHECK(x.late() == 200 && G::judge(x) == V::Slow, "the pass itself holds the next frame back");
    }
    CHECK(G::judge(w(360, 20, 50, 6000, 6944, p144)) == V::Ok, "p95 equal to one period");
    CHECK(G::judge(w(360, 20, 49, 6000, 9000, p144)) == V::Ok, "too few samples");
    CHECK(G::judge(w(360, 20, 360, 6000, 9000, p90)) == V::Ok, "same times fit a longer period");
    CHECK(G::judge(w(360, 360, 360, 6000, 9000, 0)) == V::Ok, "unknown period");
    {
        // 網路晚到：永遠不關
        G g;
        for (int i = 0; i < 200; i++) {
            CHECK(!g.onWindow(w(360, 200, 300, 2500, 3400, p144), t0 + static_cast<uint64_t>(i) * win) && !g.off(), "network lateness turned it off");
        }
    }
    {
        // 3 個視窗有 2 個 Late 才關；隔兩個好的不算
        G g;
        const G::Window late = w(360, 60, 300, 4000, 6000, p144), ok = w(360, 0, 360, 4000, 6000, p144);
        uint64_t t = t0;
        for (int i = 0; i < 5; i++) {
            CHECK(!g.onWindow(late, t += win), "one late window in three");
            CHECK(!g.onWindow(ok, t += win) && !g.onWindow(ok, t += win), "ok windows");
        }
        CHECK(!g.onWindow(late, t += win) && !g.onWindow(ok, t += win) && g.onWindow(late, t += win) && g.off(), "late, ok, late");
        CHECK(g.retrySec() == 60 && g.trips() == 1, "first retry %d s", g.retrySec());
        CHECK(!g.poll(t + G::kRetryMinUs - 1) && g.off(), "retry too early");
        CHECK(g.poll(t + G::kRetryMinUs) && !g.off(), "retry");
        CHECK(!g.poll(t + G::kRetryMinUs + 1), "reported once");
        CHECK(!g.onWindow(late, t + G::kRetryMinUs + win), "old windows must not count after a retry");
    }
    {
        // 視窗從頭起算（補幀關了再開）：之前那一個 Late 不可以和之後的湊成兩個
        G g;
        const G::Window late = w(360, 60, 300, 4000, 6000, p144);
        CHECK(!g.onWindow(late, t0), "first late window");
        g.onRestart();
        CHECK(!g.onWindow(late, t0 + 600 * kSec) && !g.off(), "a late window from before the restart still counted");
        CHECK(g.onWindow(late, t0 + 605 * kSec) && g.off(), "two late windows after the restart");
        g.onRestart();
        CHECK(g.off() && g.trips() == 1, "a restart must not end the pause");
    }
    {
        // 一個 Slow 就關；重開後撐不過 60 秒就加倍、封頂 600 秒；撐過就歸零
        G g;
        const G::Window slow = w(360, 20, 300, 6000, 8000, p144), ok = w(360, 0, 360, 3000, 4000, p144);
        uint64_t t = t0;
        const int want[] = {60, 120, 240, 480, 600, 600};
        for (int s : want) {
            CHECK(g.onWindow(slow, t += win) && g.retrySec() == s, "retry %d s, want %d", g.retrySec(), s);
            CHECK(!g.onWindow(slow, t + 1) && g.off(), "windows while off change nothing");  // 只印 log 的場次會走到
            CHECK(!g.poll(t + static_cast<uint64_t>(s) * kSec - 1), "early");
            CHECK(g.poll(t += static_cast<uint64_t>(s) * kSec), "retry after %d s", s);
        }
        for (int i = 0; i < 10; i++) {
            CHECK(!g.onWindow(ok, t += win), "ok");
        }
        CHECK(g.onWindow(slow, t += win) && g.retrySec() == 600, "55 s is not enough (%d s)", g.retrySec());
        CHECK(g.poll(t += 600 * kSec), "retry");
        for (int i = 0; i < 11; i++) {
            CHECK(!g.onWindow(ok, t += win), "ok");
        }
        CHECK(g.onWindow(slow, t += win) && g.retrySec() == 60, "survived 60 s: starts over (%d s)", g.retrySec());
        // 時鐘倒退：從那一格重新等，不可以馬上重試，也不可以永遠不重試
        CHECK(!g.poll(t0), "clock went backwards");
        CHECK(g.poll(t0 + 60 * kSec), "retry after the clock went backwards");
    }
}

}  // namespace

int main()
{
    testLoadGuard();
    testStatics();
    testGateAlone();
    for (int hz : {144, 120, 90}) {
        testFullRateControl(hz);
        testDownUpTwice(hz);
        testNotArmedOrBlocked(hz);
        testDual(hz);
    }
    std::printf("%s (%d failure%s)\n", g_Fail == 0 ? "PASS" : "FAIL", g_Fail, g_Fail == 1 ? "" : "s");
    return g_Fail == 0 ? 0 : 1;
}
