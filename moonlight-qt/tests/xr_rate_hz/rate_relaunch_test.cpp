// T42：重啟空檔不觸發自動半速、忽略自動降速回覆不鎖死、主機重設回全速不進試升期、ModeLadder calm() 零星斷流升回測試。
// 同時驗證 Sunshine/src/vr/vr_rate_guard.h 的純邏輯。
#include <cstdint>
#include <cstdio>
#include <string>

#include "VipleVr.h"
#include "src/vr/vr_rate_guard.h"
#include "streaming/xr/xrmodes.h"
#include "streaming/xr/xrrateauto.h"

using namespace xrrate;
using namespace vr::rate_guard;

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(c) \
    do { \
        ++g_Checks; \
        if (!(c)) { \
            std::printf("FAIL line %d: %s\n", __LINE__, #c); \
            ++g_Fail; \
        } \
    } while (0)

static constexpr uint64_t kSec = 1000000ull;

static void feedWindow(AutoRate& ar, uint64_t& t, uint32_t shortRep, uint32_t stalls = 0)
{
    const uint64_t start = t;
    // 先給一格新畫面確保 m_SinceNew 從 0 起算
    ar.onSlot(true, t);
    t += 7000;
    for (uint32_t s = 0; s < stalls; ++s) {
        for (int i = 0; i < 7; ++i) {
            ar.onSlot(false, t);
            t += 7000;
        }
        ar.onSlot(true, t);
        t += 7000;
    }
    uint32_t left = shortRep;
    while (left > 0) {
        const uint32_t chunk = left > 5 ? 5 : left;
        for (uint32_t i = 0; i < chunk; ++i) {
            ar.onSlot(false, t);
            t += 7000;
        }
        ar.onSlot(true, t);
        t += 7000;
        left -= chunk;
    }
    const uint64_t end = start + AutoRate::kWindowUs + 100000;
    while (t < end) {
        ar.onSlot(true, t);
        t += 100000;
    }
}

static void testHostGuard()
{
    auto_down_ctx_t c;
    c.pcvr = true;
    c.bench = false;
    c.orch_active = true;
    c.relaunching = false;
    c.capture = capture_state_e::live;
    CHECK(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c) == nullptr);

    c.relaunching = true;
    CHECK(std::string(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c)) == "compat-relaunch");
    c.relaunching = false;

    c.orch_active = false;
    CHECK(std::string(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c)) == "orchestrator-not-active");
    c.orch_active = true;

    c.capture = capture_state_e::pattern;
    CHECK(std::string(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c)) == "waiting-pattern");
    c.capture = capture_state_e::hold;
    CHECK(std::string(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c)) == "capture-hold");
    c.capture = capture_state_e::no_source;
    CHECK(std::string(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c)) == "no-capture-source");

    // 手動半速與升回一律放行
    CHECK(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_MANUAL, 2, c) == nullptr);
    CHECK(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_UP, 1, c) == nullptr);
    CHECK(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 1, c) == nullptr);

    // 退回重啟完成後只重設自動降下的半速，不動手動半速
    CHECK(should_reset_after_relaunch(2, VIPLE_VR_RATE_REASON_AUTO_DOWN));
    CHECK(!should_reset_after_relaunch(2, VIPLE_VR_RATE_REASON_MANUAL));
    CHECK(!should_reset_after_relaunch(1, VIPLE_VR_RATE_REASON_AUTO_DOWN));
}

static void testAutoRateIgnoredDown()
{
    AutoRate ar;
    uint64_t t = 1000;
    ar.reset(t);
    // 跳過開場 15 秒穩定期
    t += AutoRate::kStartSettleUs + 100000;
    // 連續 4 窗（確保第 1 窗若落在穩定期內仍有 3 窗有效）觸發自動降速
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    const auto req = ar.poll(t);
    CHECK(req.div == 2 && req.reason == AutoRate::Reason::Down);
    const uint16_t seq = ar.seq();

    // 主機在重啟／等待畫面期間忽略：回 accepted=true、div=1
    ar.onApplied(1, true, t, seq);
    CHECK(ar.div() == 1);
    CHECK(!ar.pending());
    CHECK(!ar.downRefused());
    CHECK(!ar.disabled());

    // 過穩定期後，如果真的網路不穩仍可以正常降速
    t += AutoRate::kSwitchSettleUs + 100000;
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    const auto req2 = ar.poll(t);
    CHECK(req2.div == 2);
}

// §VR-RATE-LATE：遊戲讀取畫面卡住十幾秒，host 等到下一張影像才套用並回覆；那時 client 已經因為等不到而停用
static void testAutoRateLateAnswer()
{
    AutoRate ar;
    uint64_t t = 1000;
    ar.reset(t);
    t += AutoRate::kStartSettleUs + 100000;
    for (int i = 0; i < 4; ++i) {
        feedWindow(ar, t, 18);
    }
    CHECK(ar.poll(t).div == 2);
    for (int i = 0; i < 6 && !ar.disabled(); ++i) {
        t += AutoRate::kReplyTimeoutUs;
        ar.poll(t);
    }
    CHECK(ar.disabled() && ar.div() == 1);

    // 回覆晚到：host 已經是半速 → 跟上，而且恢復自動切換
    t += 5000000ull;
    ar.onApplied(2, true, t, ar.seq());
    CHECK(!ar.disabled() && !ar.pending() && ar.div() == 2);
    // 之後穩定 → 還升得回全速，送得出要求
    AutoRate::Request up;
    for (int i = 0; i < 60 && up.div == 0; ++i) {
        feedWindow(ar, t, 0);
        up = ar.poll(t);
    }
    CHECK(up.div == 1);
}

static void testAutoRateHostReset()
{
    AutoRate ar;
    uint64_t t = 1000;
    ar.reset(t);
    t += AutoRate::kStartSettleUs + 100000;
    // 先降到半速
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    feedWindow(ar, t, 18);
    const auto req = ar.poll(t);
    CHECK(req.div == 2);
    ar.onApplied(2, true, t, ar.seq());
    CHECK(ar.div() == 2);

    // 主機退回重啟完成後主動送回全速（seq=0、沒在等回覆）
    t += 2 * kSec;
    ar.onApplied(1, true, t, 0);
    CHECK(ar.div() == 1);
    CHECK(!ar.probing(t));
    CHECK(ar.upDwellUs() == AutoRate::kUpDwellStartUs);
    CHECK(!ar.downRefused());
}

static ModeLadder::Caps simpleCaps()
{
    ModeLadder::Caps caps;
    caps.startHz = 144.0f;
    caps.panelSwitch = false;
    caps.fixedHz = 144.0f;
    caps.half = true;
    caps.synth = true;
    caps.synthLow = false;
    return caps;
}

static void testModeLadderCalmAndReset()
{
    // 1. 修正後的 calm()：每 15 秒最多 1 次零星斷流仍可升回；2 次或中斷視窗（>=3）擋下
    {
        ModeLadder ml;
        uint64_t t = 1000;
        ml.configure(simpleCaps(), 144.0f, 1, t);
        // 進半速並記 144/144 的失敗冷卻
        ml.onActual(144.0f, 1, false, t);
        t += 15 * kSec;
        for (int i = 0; i < 3; ++i) {
            Window w;
            w.shortRep = 18;
            w.slotCount = 720;
            ml.onWindow(w, t);
            t += 5 * kSec;
        }
        const auto s = ml.poll(t);
        CHECK(s.kind == ModeLadder::Step::Kind::Div && s.div == 2);
        ml.onActual(144.0f, 2, false, t);
        CHECK(ml.blockedSecs(ml.mode(0).row, t) > 0);

        // 主機主動重設回全速：冷卻記憶被清除，回到 144/144
        t += 2 * kSec;
        ml.onActual(144.0f, 1, false, t);
        ml.onHostRateReset(t);
        CHECK(ml.index() == 0 && ml.target().div == 1);
        CHECK(ml.blockedSecs(ml.mode(0).row, t) == 0);
    }

    // 2. onDivIgnored()：在半速切換飛行中被主機忽略（維持 div=1），中止飛行不重試
    {
        ModeLadder ml;
        uint64_t t = 1000;
        ml.configure(simpleCaps(), 144.0f, 1, t);
        t += 15 * kSec;
        for (int i = 0; i < 3; ++i) {
            Window w;
            w.shortRep = 18;
            w.slotCount = 720;
            ml.onWindow(w, t);
            t += 5 * kSec;
        }
        const auto s = ml.poll(t);
        CHECK(s.kind == ModeLadder::Step::Kind::Div && s.div == 2 && ml.inFlight());
        ml.onDivIgnored(t);
        CHECK(!ml.inFlight() && ml.index() == 0 && ml.target().div == 1);
        CHECK(ml.poll(t + 6 * kSec).kind == ModeLadder::Step::Kind::None);
    }

    // 3. calm() 零星斷流：每 15 秒 1 次斷流允許升回
    {
        ModeLadder ml;
        uint64_t t = 1000;
        ml.configure(simpleCaps(), 144.0f, 2, t);
        t += 65 * kSec;  // 超過 kUpDwellCheapUs (60s)
        for (int i = 0; i < 6; ++i) {
            Window w;
            w.stalls = (i == 0 || i == 3) ? 1u : 0u;  // 兩個 15 秒半段各 1 次零星斷流
            w.slotCount = 720;
            ml.onWindow(w, t);
            t += 5 * kSec;
        }
        const auto up = ml.poll(t);
        CHECK(up.kind == ModeLadder::Step::Kind::Div && up.div == 1);
    }

    // 4. calm() 單 15 秒半段 2 次斷流：擋下升回
    {
        ModeLadder ml;
        uint64_t t = 1000;
        ml.configure(simpleCaps(), 144.0f, 2, t);
        t += 65 * kSec;
        for (int i = 0; i < 6; ++i) {
            Window w;
            w.stalls = (i == 4 || i == 5) ? 1u : 0u;  // 同一個 15 秒半段合計 2 次斷流
            w.slotCount = 720;
            ml.onWindow(w, t);
            t += 5 * kSec;
        }
        CHECK(ml.poll(t).kind == ModeLadder::Step::Kind::None);
    }
}

int main()
{
    testHostGuard();
    testAutoRateIgnoredDown();
    testAutoRateLateAnswer();
    testAutoRateHostReset();
    testModeLadderCalmAndReset();
    std::printf("%s: %d checks, %d failure(s)\n", g_Fail ? "FAILED" : "PASSED", g_Checks, g_Fail);
    return g_Fail ? 1 : 0;
}
