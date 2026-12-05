// VipleStream 2.0 §VR-RATE-HZ（2026-12-05）：自動降面板更新率的純邏輯單元測試（不連 Qt、不連 OpenXR）。
// 測 streaming/xr/xrratehz.h 的 xrrate::HzLadder，以及它和 xrrate::AutoRate（半速）接在一起時誰負責降。
// 建置：g++ -std=c++17 -I../../app ratehz_test.cpp -o ratehz_test（見 build.sh）
#include "streaming/xr/xrpanelsetting.h"
#include "streaming/xr/xrrateauto.h"
#include "streaming/xr/xrratehz.h"

#include <cstdio>
#include <functional>
#include <vector>

using xrrate::AutoRate;
using xrrate::HzLadder;
using xrrate::PanelSettingText;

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

struct Event {
    uint64_t atUs;
    HzLadder::Action::Kind kind;
    float hz;
    HzLadder::Reason reason;
    bool retry;
    HzLadder::PanelPath path = HzLadder::PanelPath::Runtime;
};

// 模擬頭盔（面板）＋host：每 10 ms 跑一步
struct Sim {
    HzLadder ladder;
    uint64_t nowUs = 1000 * kSec;
    float panelHz = 144.0f;
    float hostHz = 144.0f;
    float hostMaxHz = 144.0f;
    // 可調的行為
    bool hostAnswers = true;      // false＝舊 host，不回
    bool hostDropsReplies = false;  // 每秒的狀態照來，但要求的回覆到不了
    bool hostCapable = true;
    bool hostAcceptsChange = true;
    bool panelAccepts = true;     // runtime 當場接受要求
    bool panelSwitches = true;    // 接受之後面板真的會換
    uint64_t panelDelayUs = 300 * kMs;
    // §VR-RATE-HZ-SETTING：第二條途徑（SteamVR 的每個程式設定）
    bool settingsPath = false;       // 呼叫端有這條途徑
    bool settingsWrites = true;      // 寫得進去（false＝稍後回報失敗）
    bool settingsSwitches = true;    // 寫進去之後面板真的會換
    uint64_t settingsDelayUs = 9 * kSec;
    bool manual = false;
    bool settingsFailPending = false;
    uint64_t settingsFailAtUs = 0;
    uint64_t hostDelayUs = 60 * kMs;
    std::function<int(float)> qpAt = [](float) { return 200; };  // host 在某個更新率下回報的 QP×10
    bool calm = true;
    int div = 1;

    std::vector<Event> events;
    // 進行中的
    float panelPendingHz = 0.0f;
    uint64_t panelAtUs = 0;
    struct Reply {
        uint64_t atUs;
        uint16_t seq;
        bool applied;
        float hz;
    };
    std::vector<Reply> replies;
    uint64_t lastStatusUs = 0;

    void start(const float* rates, int n, float startHz)
    {
        panelHz = hostHz = hostMaxHz = startHz;
        ladder.configure(rates, n, startHz, nowUs, settingsPath, manual);
    }

    void step()
    {
        nowUs += 10 * kMs;
        if (settingsFailPending && nowUs >= settingsFailAtUs) {
            settingsFailPending = false;
            ladder.onPanelRequestResult(false, nowUs);
        }
        if (panelPendingHz > 0.0f && nowUs >= panelAtUs) {
            panelHz = panelPendingHz;
            panelPendingHz = 0.0f;
        }
        for (size_t i = 0; i < replies.size();) {
            if (nowUs >= replies[i].atUs) {
                ladder.onHostReply(replies[i].seq, replies[i].applied, replies[i].hz, hostCapable, nowUs);
                replies.erase(replies.begin() + static_cast<std::ptrdiff_t>(i));
            }
            else {
                ++i;
            }
        }
        if (hostAnswers && ladder.queried() && nowUs - lastStatusUs >= kSec) {
            lastStatusUs = nowUs;
            ladder.onHostStatus(hostHz, hostCapable, qpAt(hostHz), nowUs);
        }
        ladder.onPanel(panelHz, nowUs);
        ladder.setStreamState(div, calm);
        const HzLadder::Action a = ladder.poll(nowUs);
        if (a.kind == HzLadder::Action::Kind::None) {
            return;
        }
        events.push_back(Event {nowUs, a.kind, a.hz, a.reason, a.retry, a.path});
        if (a.kind == HzLadder::Action::Kind::RequestPanel && a.path == HzLadder::PanelPath::Settings) {
            ladder.onPanelRequestResult(true, nowUs);  // 非同步：先算送出
            if (!settingsWrites) {
                settingsFailPending = true;
                settingsFailAtUs = nowUs + 50 * kMs;
            }
            else if (settingsSwitches) {
                panelPendingHz = a.hz;
                panelAtUs = nowUs + settingsDelayUs;
            }
        }
        else if (a.kind == HzLadder::Action::Kind::RequestPanel) {
            ladder.onPanelRequestResult(panelAccepts, nowUs);
            if (panelAccepts && panelSwitches) {
                panelPendingHz = a.hz;
                panelAtUs = nowUs + panelDelayUs;
            }
        }
        else if (hostAnswers && !hostDropsReplies) {
            bool applied = false;
            if (a.reason == HzLadder::Reason::Query) {
                applied = true;
            }
            else if (hostCapable && hostAcceptsChange && a.hz <= hostMaxHz * 1.03f && a.hz >= 60.0f) {
                hostHz = a.hz;
                applied = true;
            }
            replies.push_back(Sim::Reply {nowUs + hostDelayUs, a.seq, applied, hostHz});
        }
    }

    void run(uint64_t us)
    {
        const uint64_t end = nowUs + us;
        while (nowUs < end) {
            step();
        }
    }

    int count(HzLadder::Action::Kind kind, HzLadder::Reason reason) const
    {
        int n = 0;
        for (const Event& e : events) {
            n += (e.kind == kind && e.reason == reason && !e.retry) ? 1 : 0;
        }
        return n;
    }
    int hostChangeRequests() const
    {
        int n = 0;
        for (const Event& e : events) {
            n += (e.kind == HzLadder::Action::Kind::SendHost && e.reason != HzLadder::Reason::Query) ? 1 : 0;
        }
        return n;
    }
};

void testRungs()
{
    std::array<float, HzLadder::kMaxRungs> r {};
    const float only[] = {144.0f};
    int n = HzLadder::buildRungs(only, 1, 144.0f, r);
    CHECK(n == 4 && r[0] == 144.0f && r[1] == 120.0f && r[2] == 90.0f && r[3] == 72.0f, "n=%d %.0f %.0f %.0f %.0f", n, r[0], r[1], r[2], r[3]);
    const float frame[] = {72.0f, 80.0f, 90.0f, 96.0f, 108.0f, 120.0f, 144.0f};
    n = HzLadder::buildRungs(frame, 7, 120.0f, r);
    CHECK(n == 6 && r[0] == 120.0f && r[1] == 108.0f && r[5] == 72.0f, "n=%d top=%.0f next=%.0f", n, r[0], r[1]);
    n = HzLadder::buildRungs(nullptr, 0, 90.0f, r);
    CHECK(n == 2 && r[0] == 90.0f && r[1] == 72.0f, "n=%d", n);
    n = HzLadder::buildRungs(nullptr, 0, 72.0f, r);
    CHECK(n == 1, "72 Hz start has nothing below: n=%d", n);
    // 量到的值帶小數（119.88）：不會和 120 重複，也不會把 144 放進來
    n = HzLadder::buildRungs(nullptr, 0, 119.88f, r);
    CHECK(n == 3 && r[1] == 90.0f, "n=%d", n);
    // 低於 72 的列舉值不用（60 Hz）
    const float low[] = {60.0f, 72.0f, 90.0f};
    n = HzLadder::buildRungs(low, 3, 90.0f, r);
    CHECK(n == 2 && r[1] == 72.0f, "n=%d", n);
}

void testTargets()
{
    HzLadder l;
    l.configure(nullptr, 0, 144.0f, 0);
    // 每張的位元 ×2 ≈ QP −6
    CHECK(HzLadder::predictQpX10(360, 144.0f, 72.0f) == 300, "%d", HzLadder::predictQpX10(360, 144.0f, 72.0f));
    CHECK(HzLadder::predictQpX10(200, 72.0f, 144.0f) == 260, "%d", HzLadder::predictQpX10(200, 72.0f, 144.0f));
    // 降：預估 QP ≤ 27 的最高一階
    CHECK(l.qualityDownTarget(144.0f, 310) == 90.0f, "%.0f", l.qualityDownTarget(144.0f, 310));   // 90：31−4.1＝26.9
    CHECK(l.qualityDownTarget(144.0f, 280) == 120.0f, "%.0f", l.qualityDownTarget(144.0f, 280));  // 120：28−1.6＝26.4
    CHECK(l.qualityDownTarget(144.0f, 330) == 72.0f, "%.0f", l.qualityDownTarget(144.0f, 330));   // 72：33−6＝27
    CHECK(l.qualityDownTarget(144.0f, 345) == 72.0f, "%.0f", l.qualityDownTarget(144.0f, 345));   // 都不夠：最低一階
    CHECK(l.qualityDownTarget(144.0f, 369) == 72.0f, "saturated QP goes straight to the lowest rung");
    CHECK(l.qualityDownTarget(72.0f, 369) == 0.0f, "nothing below 72");
    // 升：預估 QP ≤ 25 的最高一階
    CHECK(l.upTarget(72.0f, 180) == 144.0f, "%.0f", l.upTarget(72.0f, 180));
    CHECK(l.upTarget(72.0f, 220) == 90.0f, "%.0f", l.upTarget(72.0f, 220));   // 90：22＋1.9；120：22＋4.4＝26.4
    CHECK(l.upTarget(90.0f, 230) == 0.0f, "%.0f", l.upTarget(90.0f, 230));    // 120：23＋2.5＝25.5
    CHECK(l.upTarget(90.0f, 0) == 120.0f, "no QP from the host: one rung at a time (%.0f)", l.upTarget(90.0f, 0));
    CHECK(l.upTarget(144.0f, 50) == 0.0f, "already at the top");
    // 重複格觸發：≤ 70% 的最高一階，沒有就最低一階
    CHECK(l.repeatTarget(144.0f) == 90.0f, "%.0f", l.repeatTarget(144.0f));
    CHECK(l.repeatTarget(120.0f) == 72.0f, "%.0f", l.repeatTarget(120.0f));
    CHECK(l.repeatTarget(90.0f) == 72.0f, "%.0f", l.repeatTarget(90.0f));
    CHECK(l.repeatTarget(72.0f) == 0.0f, "%.0f", l.repeatTarget(72.0f));
    // 降與升的門檻之間有遲滯：剛好降到 90 的那個 QP（31 → 26.9），在 90 不會馬上被判成可以升回 144
    CHECK(l.upTarget(90.0f, HzLadder::predictQpX10(310, 144.0f, 90.0f)) == 0.0f, "no immediate bounce");
}

void testOldHost()
{
    Sim s;
    s.hostAnswers = false;
    s.qpAt = [](float) { return 369; };
    s.start(nullptr, 0, 144.0f);
    s.run(60 * kSec);
    CHECK(s.ladder.disabled(), "old host: ladder must turn itself off");
    CHECK(!s.ladder.ownsDown(), "old host: AutoRate keeps its half-rate decision");
    int queries = 0, retries = 0;
    for (const Event& e : s.events) {
        CHECK(e.kind == HzLadder::Action::Kind::SendHost && e.reason == HzLadder::Reason::Query, "only queries may be sent to an old host");
        (e.retry ? retries : queries)++;
    }
    CHECK(queries == 1 && retries == HzLadder::kMaxRetries, "queries=%d retries=%d", queries, retries);
    const size_t n = s.events.size();
    s.run(600 * kSec);
    CHECK(s.events.size() == n, "nothing more after giving up");
    CHECK(s.panelHz == 144.0f && s.hostHz == 144.0f, "panel untouched");
}

void testHostNotCapable()
{
    Sim s;
    s.hostCapable = false;  // 新 server、舊 driver（或 Linux host）
    s.qpAt = [](float) { return 369; };
    s.start(nullptr, 0, 144.0f);
    s.run(120 * kSec);
    CHECK(s.ladder.disabled() && !s.ladder.ownsDown(), "host without the driver capability: off");
    CHECK(s.count(HzLadder::Action::Kind::RequestPanel, HzLadder::Reason::QualityDown) == 0, "panel untouched");
    CHECK(s.hostChangeRequests() == 0, "no change request");
}

void testQualityDown()
{
    Sim s;
    // 12-05 外地：144 fps 每張 33 kbit → QP 36.9；72 fps → 約 24
    s.qpAt = [](float hz) { return hz > 130.0f ? 369 : hz > 100.0f ? 340 : hz > 80.0f ? 300 : 240; };
    s.start(nullptr, 0, 144.0f);
    const uint64_t t0 = s.nowUs;
    s.run(90 * kSec);
    CHECK(s.ladder.hostHz() == 72.0f && s.panelHz == 72.0f && s.hostHz == 72.0f, "host=%.0f panel=%.0f", s.ladder.hostHz(), s.panelHz);
    CHECK(s.ladder.downs() == 1 && s.ladder.ups() == 0, "downs=%u ups=%u", s.ladder.downs(), s.ladder.ups());
    // 順序：面板先、量到之後才要求 host
    uint64_t panelAt = 0, hostAt = 0;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::RequestPanel && panelAt == 0) {
            panelAt = e.atUs;
            CHECK(e.hz == 72.0f && e.reason == HzLadder::Reason::QualityDown, "panel request hz=%.0f", e.hz);
        }
        if (e.kind == HzLadder::Action::Kind::SendHost && e.reason != HzLadder::Reason::Query && hostAt == 0) {
            hostAt = e.atUs;
            CHECK(e.hz == 72.0f, "host request hz=%.0f", e.hz);
        }
    }
    CHECK(panelAt != 0 && hostAt >= panelAt + s.panelDelayUs, "panel first (%llu), host after the panel switched (%llu)",
          static_cast<unsigned long long>(panelAt - t0), static_cast<unsigned long long>(hostAt - t0));
    // 開場 20 秒不判斷＋要 20 秒的證據
    CHECK(panelAt - t0 >= 40 * kSec, "first decision no earlier than 40 s (got %llu ms)", static_cast<unsigned long long>((panelAt - t0) / 1000));
    // 之後穩定：72 Hz、QP 24 → 預估升一階就超過門檻，不升
    const size_t n = s.events.size();
    s.run(600 * kSec);
    CHECK(s.events.size() == n && s.ladder.hostHz() == 72.0f, "stays at 72 Hz (events %zu -> %zu)", n, s.events.size());
}

void testHysteresisNoDown()
{
    // QP 29：不到降的門檻，10 分鐘都不動
    Sim a;
    a.qpAt = [](float) { return 290; };
    a.start(nullptr, 0, 144.0f);
    a.run(600 * kSec);
    CHECK(a.hostChangeRequests() == 0 && a.ladder.hostHz() == 144.0f, "QP 29 must not trigger");
    // QP 在 30／32 之間每 10 秒換一次（4 個視窗裡 2 個壞）：不降
    Sim b;
    b.start(nullptr, 0, 144.0f);
    b.qpAt = [&b](float) { return ((b.nowUs / (10 * kSec)) % 2) ? 320 : 300; };
    b.run(600 * kSec);
    CHECK(b.hostChangeRequests() == 0, "alternating QP (2 of 4 windows bad) must not trigger: %d", b.hostChangeRequests());
    // 半速（div＝2）期間不做畫質判斷
    Sim c;
    c.qpAt = [](float) { return 369; };
    c.div = 2;
    c.start(nullptr, 0, 144.0f);
    c.run(300 * kSec);
    CHECK(c.hostChangeRequests() == 0 && c.count(HzLadder::Action::Kind::RequestPanel, HzLadder::Reason::QualityDown) == 0,
          "no refresh change while the stream is at half rate");
}

void testPanelRefused()
{
    // runtime 當場拒絕（XR_ERROR_DISPLAY_REFRESH_RATE_UNSUPPORTED_FB）
    Sim s;
    s.panelAccepts = false;
    s.qpAt = [](float) { return 369; };
    s.start(nullptr, 0, 144.0f);
    s.run(300 * kSec);
    CHECK(s.ladder.panelUnavailable() && s.ladder.panelFails() == 1, "panelFails=%u", s.ladder.panelFails());
    CHECK(s.hostChangeRequests() == 0, "host must not be asked when the panel cannot switch");
    CHECK(!s.ladder.ownsDown(), "AutoRate gets its half-rate decision back");
    CHECK(s.count(HzLadder::Action::Kind::RequestPanel, HzLadder::Reason::QualityDown) == 1, "asked once, not again");
    CHECK(s.hostHz == 144.0f && s.panelHz == 144.0f, "nothing changed");
    CHECK(s.ladder.state() == HzLadder::State::Idle, "back to idle");
}

void testPanelTimeout()
{
    // runtime 回成功、面板卻沒換（事件與週期都沒變）
    Sim s;
    s.panelSwitches = false;
    s.qpAt = [](float) { return 369; };
    s.start(nullptr, 0, 144.0f);
    s.run(300 * kSec);
    CHECK(s.ladder.panelUnavailable() && s.ladder.panelFails() == 1, "panelFails=%u", s.ladder.panelFails());
    CHECK(s.hostChangeRequests() == 0, "host untouched");
    CHECK(s.count(HzLadder::Action::Kind::RequestPanel, HzLadder::Reason::Revert) == 1, "asks for the old rate back once");
    CHECK(!s.ladder.ownsDown() && s.ladder.state() == HzLadder::State::Idle, "falls back to half rate");
}

void testPanelLateThenFollow()
{
    // runtime 過了逾時才真的換過去：面板已經是 72，host 還在 144 → 走「跟上面板」
    Sim s;
    s.panelDelayUs = 6 * kSec;
    s.qpAt = [](float) { return 369; };
    s.start(nullptr, 0, 144.0f);
    // Revert 的那次要求在模擬裡也會被接受（6 秒後換回 144）；重點是任何時刻穩定下來之後 host＝面板
    s.run(300 * kSec);
    CHECK(s.ladder.panelFails() == 1, "panelFails=%u", s.ladder.panelFails());
    CHECK(s.hostHz == s.panelHz, "host follows whatever the panel ended at (host %.0f panel %.0f)", s.hostHz, s.panelHz);
}

void testHostRefusesChange()
{
    Sim s;
    s.hostAcceptsChange = false;
    s.qpAt = [](float) { return 369; };
    s.start(nullptr, 0, 144.0f);
    s.run(300 * kSec);
    CHECK(s.ladder.hostRefused() && !s.ladder.usable(), "host refusal turns the ladder off");
    CHECK(s.count(HzLadder::Action::Kind::RequestPanel, HzLadder::Reason::Revert) == 1, "panel is put back");
    CHECK(s.panelHz == 144.0f && s.hostHz == 144.0f, "both back at 144 (panel %.0f host %.0f)", s.panelHz, s.hostHz);
    CHECK(s.hostChangeRequests() == 1, "asked once: %d", s.hostChangeRequests());
    CHECK(!s.ladder.ownsDown(), "half rate takes over");
}

void testHostStopsAnswering()
{
    // 查詢有回、之後的切換要求石沉大海（控制連線斷斷續續）：重送 3 次後把面板換回去
    Sim s;
    s.qpAt = [](float) { return 369; };
    s.start(nullptr, 0, 144.0f);
    s.run(30 * kSec);
    s.hostDropsReplies = true;
    s.run(120 * kSec);
    CHECK(s.ladder.hostRefused(), "no answer counts as a refusal");
    CHECK(s.hostHz == 144.0f, "host never applied it");
    CHECK(s.panelHz == 144.0f, "panel back at 144 (%.0f)", s.panelHz);
}

void testUpAndProbeFail()
{
    // 降到 72 之後線路變好（QP 18）→ 升回 144；升上去又糊 → 再降，下一次等兩倍
    Sim s;
    bool good = false;
    s.qpAt = [&good](float hz) { return good ? (hz > 130.0f ? 240 : 180) : (hz > 130.0f ? 369 : 240); };
    s.start(nullptr, 0, 144.0f);
    s.run(90 * kSec);
    CHECK(s.ladder.hostHz() == 72.0f, "down first (%.0f)", s.ladder.hostHz());
    const uint64_t downAt = s.nowUs;
    good = true;
    s.run(400 * kSec);
    // 視窗裡新舊 QP 混在一起的那幾秒可能先升到中間一階，再升到 144：次數不限，最後要到 144
    CHECK(s.ladder.hostHz() == 144.0f && s.ladder.ups() >= 1, "up to 144 (host %.0f ups %u)", s.ladder.hostHz(), s.ladder.ups());
    uint64_t upAt = 0;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::RequestPanel && e.reason == HzLadder::Reason::Up && upAt == 0) {
            upAt = e.atUs;
        }
    }
    // 6 個視窗（30 秒）每個都要符合；變好的那一刻落在視窗中間時，那個新舊混合的視窗也可能符合（升到中間一階）
    CHECK(upAt >= downAt + 20 * kSec, "up needs sustained clean windows after conditions improved (%llu ms)",
          static_cast<unsigned long long>((upAt - downAt) / 1000));
    CHECK(s.ladder.upFails() == 0 && s.ladder.upDwellUs() == HzLadder::kUpDwellStartUs, "survived the probe");
    // 第二輪：升上去之後 144 還是糊
    good = false;
    s.run(60 * kSec);
    CHECK(s.ladder.hostHz() == 72.0f && s.ladder.downs() == 2, "down again (host %.0f downs %u)", s.ladder.hostHz(), s.ladder.downs());
    // 最後一次升已經是幾分鐘前的事，撐過 60 秒試升期，不算失敗
    CHECK(s.ladder.upFails() == 0, "upFails=%u", s.ladder.upFails());
}

void testUpFailBackoff()
{
    // host 在低更新率回報很低的 QP（靜態畫面）、升上去就頂到上限：每次升都失敗 → 等待加倍，切換越來越疏
    Sim s;
    s.qpAt = [](float hz) { return hz > 130.0f ? 369 : 150; };
    s.start(nullptr, 0, 144.0f);
    s.run(3600 * kSec);
    CHECK(s.ladder.upFails() >= 2, "upFails=%u", s.ladder.upFails());
    CHECK(s.ladder.upDwellUs() == HzLadder::kUpDwellMaxUs, "back-off reached the cap (%llu s)",
          static_cast<unsigned long long>(s.ladder.upDwellUs() / kSec));
    // 一小時內的切換次數有上限（加倍退避：45、90、180、360、600、600…）
    const uint32_t switches = s.ladder.downs() + s.ladder.ups();
    CHECK(switches <= 20, "switches in an hour: %u", switches);
    // 任兩次面板要求之間至少隔 kDownDwellUs
    uint64_t prev = 0;
    for (const Event& e : s.events) {
        if (e.kind != HzLadder::Action::Kind::RequestPanel) {
            continue;
        }
        if (prev != 0) {
            CHECK(e.atUs - prev >= HzLadder::kDownDwellUs, "panel requests %llu ms apart",
                  static_cast<unsigned long long>((e.atUs - prev) / 1000));
        }
        prev = e.atUs;
    }
}

void testNotCalmBlocksUp()
{
    Sim s;
    bool good = false;
    s.qpAt = [&good](float hz) { return good ? 150 : (hz > 130.0f ? 369 : 240); };
    s.start(nullptr, 0, 144.0f);
    s.run(90 * kSec);
    CHECK(s.ladder.hostHz() == 72.0f, "down first");
    good = true;
    s.calm = false;  // 顯示端一直有異常的重複格
    s.run(600 * kSec);
    CHECK(s.ladder.hostHz() == 72.0f && s.ladder.ups() == 0, "no up while the display is not calm");
    s.calm = true;
    s.run(120 * kSec);
    CHECK(s.ladder.hostHz() == 144.0f, "up once it is calm (%.0f)", s.ladder.hostHz());
}

void testFollow()
{
    // 使用者在頭盔的 SteamVR 設定把這個程式的更新率改成 90：host 跟上
    Sim s;
    s.start(nullptr, 0, 144.0f);
    s.run(30 * kSec);
    s.panelHz = 90.0f;
    const uint64_t at = s.nowUs;
    s.run(10 * kSec);
    CHECK(s.hostHz == 90.0f && s.ladder.hostHz() == 90.0f && s.ladder.follows() == 1, "host follows (host %.0f follows %u)", s.hostHz,
          s.ladder.follows());
    uint64_t sent = 0;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::SendHost && e.reason == HzLadder::Reason::Follow) {
            sent = e.atUs;
        }
        CHECK(e.kind != HzLadder::Action::Kind::RequestPanel, "follow never touches the panel");
    }
    CHECK(sent >= at + HzLadder::kFollowStableUs, "waits for the panel to be stable (%llu ms)", static_cast<unsigned long long>((sent - at) / 1000));
    // 改回 144
    s.panelHz = 144.0f;
    s.run(10 * kSec);
    CHECK(s.hostHz == 144.0f && s.ladder.follows() == 2, "and back");
    // 面板被設成比這一場的上限還高（開場 90、後來改 120）：host 拒絕，只問一次
    Sim h;
    h.start(nullptr, 0, 90.0f);
    h.run(30 * kSec);
    h.panelHz = 120.0f;
    h.run(120 * kSec);
    CHECK(h.hostHz == 90.0f && h.count(HzLadder::Action::Kind::SendHost, HzLadder::Reason::Follow) == 1, "asked once: %d",
          h.count(HzLadder::Action::Kind::SendHost, HzLadder::Reason::Follow));
    // 舊 host：面板變了也不送（已停用）
    Sim o;
    o.hostAnswers = false;
    o.start(nullptr, 0, 144.0f);
    o.run(60 * kSec);
    o.panelHz = 90.0f;
    const size_t n = o.events.size();
    o.run(60 * kSec);
    CHECK(o.events.size() == n, "old host: follow is off too");
}

void testFollowIgnoresShortThrottle()
{
    // runtime 暫時把這個程式節流（顯示週期變成兩倍，2 秒後恢復）：不到 kFollowStableUs，host 不跟著換
    Sim s;
    s.start(nullptr, 0, 144.0f);
    s.run(30 * kSec);
    for (int i = 0; i < 5; ++i) {
        s.panelHz = 72.0f;
        s.run(2 * kSec);
        s.panelHz = 144.0f;
        s.run(8 * kSec);
    }
    CHECK(s.hostHz == 144.0f && s.ladder.follows() == 0 && s.hostChangeRequests() == 0, "short throttling must not move the host: follows=%u requests=%d",
          s.ladder.follows(), s.hostChangeRequests());
    // 剛切換完（自己降的）之後面板又短暫跳到別的值：kFollowMinGapUs 內不跟
    Sim d;
    d.qpAt = [](float hz) { return hz > 100.0f ? 369 : 240; };
    d.start(nullptr, 0, 144.0f);
    uint64_t switchedAt = 0;
    for (int i = 0; i < 9000 && switchedAt == 0; ++i) {
        d.step();
        if (d.ladder.downs() == 1) {
            switchedAt = d.nowUs;
        }
    }
    CHECK(switchedAt != 0 && d.hostHz == 72.0f, "went down first (host %.0f)", d.hostHz);
    d.panelHz = 144.0f;  // 例：runtime 在切換後自己又跳回去一下
    d.run(HzLadder::kFollowMinGapUs - 2 * kSec);
    CHECK(d.ladder.follows() == 0 && d.hostHz == 72.0f, "no follow inside the gap: follows=%u host=%.0f", d.ladder.follows(), d.hostHz);
    d.run(10 * kSec);
    CHECK(d.ladder.follows() == 1 && d.hostHz == 144.0f, "follows once the gap has passed: follows=%u host=%.0f", d.ladder.follows(), d.hostHz);
}

void testFollowWaitsForFullRate()
{
    // 半速中（host 的串流是 144 ÷ 2）量到的顯示週期變成兩倍：不跟（跟了是 72 ÷ 2＝36 fps）；回到全速還不一樣才跟
    Sim s;
    s.start(nullptr, 0, 144.0f);
    s.run(30 * kSec);
    s.div = 2;
    s.panelHz = 72.0f;
    s.run(60 * kSec);
    CHECK(s.hostHz == 144.0f && s.ladder.follows() == 0 && s.hostChangeRequests() == 0, "no follow at half rate: follows=%u requests=%d",
          s.ladder.follows(), s.hostChangeRequests());
    // 週期在半速期間就恢復：回到全速後什麼都不必做
    s.panelHz = 144.0f;
    s.run(5 * kSec);
    s.div = 1;
    s.run(30 * kSec);
    CHECK(s.hostChangeRequests() == 0, "panel back before full rate: nothing sent (%d)", s.hostChangeRequests());
    // 面板真的被改成 90 而且回到全速了：跟
    s.div = 2;
    s.panelHz = 90.0f;
    s.run(20 * kSec);
    CHECK(s.hostHz == 144.0f, "still not followed at half rate");
    s.div = 1;
    s.run(10 * kSec);
    CHECK(s.hostHz == 90.0f && s.ladder.follows() == 1, "followed once back at full rate: host=%.0f follows=%u", s.hostHz, s.ladder.follows());
}

// 面板換不了的場次（runtime 當場拒絕），dashboard 之類讓顯示週期長時間變成兩倍：host 會跟到 72 Hz 再跟回來。
// 這是「跟上面板」原本的設計，這裡把行為釘住：不來回超過一次、兩次要求之間隔 kFollowMinGapUs 以上
void testFollowLongThrottleOnPanelLockedSession()
{
    Sim s;
    s.panelAccepts = false;
    s.qpAt = [](float hz) { return hz > 100.0f ? 369 : 200; };
    s.start(nullptr, 0, 144.0f);
    s.run(60 * kSec);
    CHECK(s.ladder.panelUnavailable() && !s.ladder.usable() && s.hostHz == 144.0f, "panel refused: ladder off, host untouched");
    const int before = s.hostChangeRequests();
    s.panelHz = 72.0f;
    s.run(8 * kSec);
    s.panelHz = 144.0f;
    s.run(30 * kSec);
    uint64_t first = 0, second = 0;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::SendHost && e.reason == HzLadder::Reason::Follow && !e.retry) {
            (first == 0 ? first : second) = e.atUs;
        }
    }
    CHECK(s.hostChangeRequests() - before == 2 && s.hostHz == 144.0f, "followed down and back exactly once: requests=%d host=%.0f",
          s.hostChangeRequests() - before, s.hostHz);
    CHECK(first != 0 && second >= first + HzLadder::kFollowMinGapUs, "second follow waits for the gap (%llu ms)",
          static_cast<unsigned long long>((second - first) / 1000));
    for (const Event& e : s.events) {
        CHECK(e.kind != HzLadder::Action::Kind::RequestPanel || e.reason == HzLadder::Reason::QualityDown,
              "the panel is asked only for the one refused quality step");
    }
}

// AutoRate 判定該降半速時：還有更低的一階 → 改降更新率；已經最低 → 照舊降半速
void testRepeatDownWithAutoRate()
{
    Sim s;
    s.qpAt = [](float) { return 240; };  // 畫質普通：不觸發畫質的降，也不夠好到升
    s.start(nullptr, 0, 144.0f);
    AutoRate rate;
    int rateRequests = 0;
    int taken = 0;
    uint64_t lastSlotUs = s.nowUs;
    uint32_t slot = 0;
    const auto runSlots = [&](uint64_t us, int badEvery) {
        const uint64_t end = s.nowUs + us;
        while (s.nowUs < end) {
            s.step();
            // 這 10 ms 裡的顯示格
            const uint64_t periodUs = static_cast<uint64_t>(1e6 / s.panelHz);
            while (lastSlotUs + periodUs <= s.nowUs) {
                lastSlotUs += periodUs;
                ++slot;
                const bool newFrame = badEvery == 0 || (slot % static_cast<uint32_t>(badEvery)) != 0;
                rate.onSlot(newFrame, lastSlotUs);
                if (s.ladder.ownsDown()) {
                    if (rate.takeDownDecision() != AutoRate::Reason::None) {
                        ++taken;
                        s.ladder.requestRepeatDown(lastSlotUs);
                    }
                }
                const AutoRate::Request r = rate.poll(lastSlotUs);
                if (r.div != 0 && !r.retry) {
                    ++rateRequests;
                    rate.onApplied(r.div, true, lastSlotUs);
                    s.div = r.div;
                }
                if (s.ladder.takeSwitched()) {
                    rate.noteRateChanged(lastSlotUs);
                }
            }
        }
    };
    // 每 40 格掉一格（144 Hz：每 15 秒 54 格，過降速門檻 45）
    runSlots(60 * kSec, 40);
    CHECK(s.ladder.hostHz() == 90.0f && s.hostHz == 90.0f && s.panelHz == 90.0f, "repeat-driven: 144 -> 90 (host %.0f)", s.ladder.hostHz());
    CHECK(rateRequests == 0 && rate.div() == 1, "AutoRate did not go to half rate (requests %d)", rateRequests);
    CHECK(taken >= 1, "decision taken over");
    // 換到 90 之後線路乾淨：不再動
    runSlots(120 * kSec, 0);
    CHECK(s.ladder.hostHz() == 90.0f && rateRequests == 0, "stable at 90");
    // 又變差：90 → 72（每 25 格掉一格：90 Hz 每 15 秒 54 格）
    runSlots(60 * kSec, 25);
    CHECK(s.ladder.hostHz() == 72.0f && rateRequests == 0, "90 -> 72 (host %.0f)", s.ladder.hostHz());
    // 還是差：已經最低一階 → 這個測試的迴圈沒有接「底」（floorWanted／requestFloor，見 testFloor），降半速的要求照舊送出
    //（host 會不會接受是另一回事）
    CHECK(!s.ladder.ownsDown(), "bottom rung");
    runSlots(60 * kSec, 20);
    CHECK(rateRequests == 1 && rate.div() == 2, "at the bottom the half-rate request goes out (requests %d div %d)", rateRequests, rate.div());
    CHECK(s.ladder.hostHz() == 72.0f, "refresh stays at 72");
}

// 面板換不了的頭盔（runtime 當場拒絕，Steam Frame 目前的 SteamVR）：線路不穩時「該降半速」的第一筆會先被階梯接手、
// 向 runtime 要求被拒，之後階梯停用，AutoRate 下一個視窗重新判定後照舊降半速。半速只會比沒有這個功能時晚一點，不會不降
void testPanelLockedStillReachesHalfRate()
{
    const auto timeToHalf = [](bool newHost, int* panelAsks, bool* ladderOff) {
        Sim s;
        s.qpAt = [](float) { return 240; };
        s.hostAnswers = newHost;   // false＝舊 host（階梯在查詢逾時後停用＝這個功能加入之前的行為）
        s.panelAccepts = false;
        s.start(nullptr, 0, 144.0f);
        AutoRate rate;
        const uint64_t t0 = s.nowUs;
        uint64_t lastSlotUs = s.nowUs;
        uint64_t halfAt = 0;
        uint32_t slot = 0;
        while (s.nowUs < t0 + 180 * kSec && halfAt == 0) {
            s.step();
            const uint64_t periodUs = static_cast<uint64_t>(1e6 / s.panelHz);
            while (lastSlotUs + periodUs <= s.nowUs) {
                lastSlotUs += periodUs;
                ++slot;
                rate.onSlot((slot % 40u) != 0, lastSlotUs);
                if (s.ladder.ownsDown() && rate.takeDownDecision() != AutoRate::Reason::None) {
                    s.ladder.requestRepeatDown(lastSlotUs);
                }
                const AutoRate::Request r = rate.poll(lastSlotUs);
                if (r.div == 2 && !r.retry && halfAt == 0) {
                    halfAt = lastSlotUs;
                    rate.onApplied(2, true, lastSlotUs);
                    s.div = 2;
                }
            }
        }
        *panelAsks = 0;
        for (const Event& e : s.events) {
            *panelAsks += e.kind == HzLadder::Action::Kind::RequestPanel ? 1 : 0;
        }
        *ladderOff = !s.ladder.usable() && s.hostChangeRequests() == 0;
        return halfAt == 0 ? uint64_t {0} : halfAt - t0;
    };
    int asksOld = 0, asksNew = 0;
    bool offOld = false, offNew = false;
    const uint64_t baseUs = timeToHalf(false, &asksOld, &offOld);
    const uint64_t lockedUs = timeToHalf(true, &asksNew, &offNew);
    CHECK(baseUs != 0 && asksOld == 0, "old host: half rate as before (after %llu ms, panel asks %d)",
          static_cast<unsigned long long>(baseUs / 1000), asksOld);
    CHECK(lockedUs != 0, "panel-locked headset still reaches half rate");
    CHECK(asksNew == 1 && offNew, "the runtime is asked exactly once and the host is never asked to change (asks %d)", asksNew);
    CHECK(lockedUs <= baseUs + 2 * HzLadder::kWindowUs, "half rate is at most two windows later than before: %llu vs %llu ms",
          static_cast<unsigned long long>(lockedUs / 1000), static_cast<unsigned long long>(baseUs / 1000));
}

void testTakeDownDecision()
{
    AutoRate rate;
    uint64_t now = 1000 * kSec;
    uint32_t slot = 0;
    CHECK(rate.takeDownDecision() == AutoRate::Reason::None, "nothing to take at start");
    for (int i = 0; i < 144 * 40; ++i) {
        now += 6944;
        rate.onSlot((++slot % 30) != 0, now);
        if (rate.takeDownDecision() != AutoRate::Reason::None) {
            break;
        }
    }
    CHECK(slot < 144 * 40, "a down decision appeared and was taken");
    const AutoRate::Request r = rate.poll(now);
    CHECK(r.div == 0 && !rate.pending(), "taken decision is not sent");
    // noteRateChanged：清掉視窗，4 秒內不判斷
    rate.noteRateChanged(now);
    CHECK(rate.recentSum(3) == 0, "history cleared");
    CHECK(rate.div() == 1 && rate.downs() == 0, "div and counters untouched");
}

void testHalfRateRefusalClearedByRateChange()
{
    // 72 Hz 時 host 拒絕半速（36 fps 低於它的下限）：AutoRate 不再要求。更新率換了之後（升回 90）可以再問
    AutoRate rate;
    uint64_t now = 1000 * kSec;
    uint32_t slot = 0;
    int requests = 0;
    const auto feed = [&](int seconds, uint64_t periodUs) {
        const int slots = static_cast<int>(static_cast<uint64_t>(seconds) * kSec / periodUs);
        for (int i = 0; i < slots; ++i) {
            now += periodUs;
            rate.onSlot((++slot % 20) != 0, now);
            const AutoRate::Request r = rate.poll(now);
            if (r.div == 2 && !r.retry) {
                ++requests;
                rate.onApplied(1, false, now);  // host：拒絕，維持全速
            }
        }
    };
    feed(60, 13889);
    CHECK(requests == 1, "asked once at 72 Hz, refused (requests %d)", requests);
    feed(120, 13889);
    CHECK(requests == 1, "does not keep asking after the refusal (requests %d)", requests);
    rate.noteRateChanged(now);
    feed(60, 11111);
    CHECK(requests == 2, "asks again after the refresh rate changed (requests %d)", requests);
}

}  // namespace

// ── §VR-RATE-HZ-SETTING（第二輪）──────────────────────────────────────────────────────────────────────────────

int panelRequests(const Sim& s, HzLadder::PanelPath path)
{
    int n = 0;
    for (const Event& e : s.events) {
        n += (e.kind == HzLadder::Action::Kind::RequestPanel && e.path == path) ? 1 : 0;
    }
    return n;
}

// Steam Frame：runtime 只列舉目前值、有設定途徑 → 直接走設定途徑，不問 runtime；面板 9 秒後才換，照樣完成
void testSettingsPathFirstWhenOnlyCurrentRateListed()
{
    Sim s;
    const float listed[] = {144.0f};
    s.settingsPath = true;
    s.panelAccepts = false;  // runtime 會拒絕（不該被問到）
    s.qpAt = [](float hz) { return hz > 130.0f ? 369 : hz > 100.0f ? 340 : hz > 80.0f ? 300 : 240; };
    s.start(listed, 1, 144.0f);
    CHECK(s.ladder.slowPanel() && s.ladder.panelPath() == HzLadder::PanelPath::Settings, "first choice is the setting path");
    CHECK(s.ladder.downDwell() == HzLadder::kDownDwellSlowUs && s.ladder.upDwellUs() == HzLadder::kUpDwellSlowStartUs, "slow dwell");
    s.run(90 * kSec);
    CHECK(panelRequests(s, HzLadder::PanelPath::Runtime) == 0 && panelRequests(s, HzLadder::PanelPath::Settings) == 1,
          "runtime %d setting %d", panelRequests(s, HzLadder::PanelPath::Runtime), panelRequests(s, HzLadder::PanelPath::Settings));
    CHECK(s.ladder.hostHz() == 72.0f && s.hostHz == 72.0f && s.panelHz == 72.0f && s.ladder.downs() == 1, "144 -> 72 through the setting");
    CHECK(!s.ladder.panelUnavailable() && s.ladder.usable(), "still usable");
    // host 的要求在面板真的換了之後才送（9 秒）
    uint64_t panelAt = 0, hostAt = 0;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::RequestPanel && panelAt == 0) {
            panelAt = e.atUs;
        }
        if (e.kind == HzLadder::Action::Kind::SendHost && e.reason != HzLadder::Reason::Query && hostAt == 0) {
            hostAt = e.atUs;
        }
    }
    CHECK(hostAt >= panelAt + s.settingsDelayUs, "host asked %llu ms after the panel request",
          static_cast<unsigned long long>((hostAt - panelAt) / 1000));
}

// runtime 列舉到別的值但當場拒絕 → 改走設定途徑再問一次
void testRuntimeRefusedFallsBackToSetting()
{
    Sim s;
    const float listed[] = {144.0f, 90.0f, 72.0f};
    s.settingsPath = true;
    s.panelAccepts = false;
    s.qpAt = [](float hz) { return hz > 130.0f ? 369 : 240; };
    s.start(listed, 3, 144.0f);
    CHECK(!s.ladder.slowPanel(), "runtime first when it lists other rates");
    s.run(90 * kSec);
    CHECK(panelRequests(s, HzLadder::PanelPath::Runtime) == 1 && panelRequests(s, HzLadder::PanelPath::Settings) == 1, "one of each");
    CHECK(s.ladder.hostHz() == 72.0f && s.panelHz == 72.0f && s.ladder.slowPanel(), "switched through the setting; path remembered");
    CHECK(s.ladder.panelFails() == 0, "not counted as a panel failure");
}

// runtime 接受了要求但面板沒動（4 秒）→ 改走設定途徑
void testRuntimeIgnoredFallsBackToSetting()
{
    Sim s;
    const float listed[] = {144.0f, 90.0f, 72.0f};
    s.settingsPath = true;
    s.panelSwitches = false;
    s.qpAt = [](float hz) { return hz > 130.0f ? 369 : 240; };
    s.start(listed, 3, 144.0f);
    s.run(100 * kSec);
    uint64_t rt = 0, st = 0;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::RequestPanel) {
            (e.path == HzLadder::PanelPath::Runtime ? rt : st) = e.atUs;
        }
    }
    CHECK(rt != 0 && st != 0 && st - rt >= HzLadder::kPanelTimeoutUs && st - rt < HzLadder::kPanelTimeoutUs + kSec,
          "setting asked %llu ms after the runtime request", static_cast<unsigned long long>((st - rt) / 1000));
    CHECK(s.ladder.hostHz() == 72.0f && s.panelHz == 72.0f, "switched");
}

// 設定寫進去了但面板 20 秒沒換（id 對錯程式之類）→ 這一場的面板換不了：要求改回去，之後是原本的半速行為
void testSettingTimeout()
{
    Sim s;
    const float listed[] = {144.0f};
    s.settingsPath = true;
    s.settingsSwitches = false;
    s.qpAt = [](float hz) { return hz > 130.0f ? 369 : 240; };
    s.start(listed, 1, 144.0f);
    s.run(120 * kSec);
    CHECK(s.ladder.panelUnavailable() && s.ladder.panelFails() == 1 && !s.ladder.usable(), "panel unavailable after the timeout");
    CHECK(s.hostChangeRequests() == 0, "host never asked");
    // 兩筆設定途徑的要求：72、然後改回 144
    int n = 0;
    float last = 0.0f;
    uint64_t first = 0, second = 0;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::RequestPanel) {
            ++n;
            last = e.hz;
            (n == 1 ? first : second) = e.atUs;
        }
    }
    CHECK(n == 2 && last == 144.0f, "asked back to 144 through the setting (n=%d last=%.0f)", n, last);
    CHECK(second - first >= HzLadder::kPanelSettingsTimeoutUs, "waited the long timeout (%llu ms)",
          static_cast<unsigned long long>((second - first) / 1000));
    CHECK(s.ladder.state() == HzLadder::State::Idle, "idle again");
}

// 設定寫不進去（vrcmd 失敗）→ 面板沒動過：停用，不要求 host
void testSettingWriteFails()
{
    Sim s;
    const float listed[] = {144.0f};
    s.settingsPath = true;
    s.settingsWrites = false;
    s.qpAt = [](float hz) { return hz > 130.0f ? 369 : 240; };
    s.start(listed, 1, 144.0f);
    s.run(90 * kSec);
    CHECK(s.ladder.panelUnavailable() && s.ladder.panelFails() == 1 && s.hostChangeRequests() == 0, "disabled after the failed write");
    CHECK(s.ladder.state() == HzLadder::State::Idle && s.ladder.hostHz() == 144.0f, "nothing changed");
}

// 走設定途徑的場次停留久一點：切完 30 秒內不再降
void testSlowPathDwell()
{
    Sim s;
    const float listed[] = {144.0f};
    s.settingsPath = true;
    // 144 很糊、90 也還是糊（但預估 90 夠）→ 先到 90，再到 72
    s.qpAt = [](float hz) { return hz > 130.0f ? 310 : hz > 80.0f ? 330 : 240; };
    s.start(listed, 1, 144.0f);
    s.run(200 * kSec);
    std::vector<uint64_t> done;
    std::vector<uint64_t> asked;
    for (const Event& e : s.events) {
        if (e.kind == HzLadder::Action::Kind::SendHost && e.reason == HzLadder::Reason::QualityDown && !e.retry) {
            done.push_back(e.atUs);
        }
        if (e.kind == HzLadder::Action::Kind::RequestPanel) {
            asked.push_back(e.atUs);
        }
    }
    CHECK(done.size() == 2 && asked.size() == 2 && s.ladder.hostHz() == 72.0f, "two steps down (%zu), host %.0f", done.size(), s.ladder.hostHz());
    if (done.size() == 2 && asked.size() == 2) {
        CHECK(asked[1] - done[0] >= HzLadder::kDownDwellSlowUs, "second step %llu ms after the first finished",
              static_cast<unsigned long long>((asked[1] - done[0]) / 1000));
    }
}

// 底：72 Hz 1:1 還有重複格 → 回 144 Hz、host 換好之後降半速；線路好了 AutoRate 升回全速時用半速的 QP 預估，馬上降到合適的一階
void testFloor()
{
    Sim s;
    const float listed[] = {144.0f};
    s.settingsPath = true;
    s.settingsDelayUs = 3 * kSec;
    s.qpAt = [&s](float hz) { return s.div == 2 ? 250 : hz > 130.0f ? 369 : hz > 100.0f ? 340 : hz > 80.0f ? 300 : 240; };
    s.start(listed, 1, 144.0f);
    s.run(90 * kSec);
    CHECK(s.ladder.hostHz() == 72.0f, "quality: 144 -> 72 first");
    CHECK(s.ladder.floorWanted() && !s.ladder.ownsDown(), "at the lowest step the floor is the next move");
    AutoRate rate;
    int rateDown = 0, rateUp = 0, hostRefusedHalf = 0;
    uint64_t lastSlotUs = s.nowUs;
    uint32_t slot = 0;
    const auto runSlots = [&](uint64_t us, int badEvery) {
        const uint64_t end = s.nowUs + us;
        while (s.nowUs < end) {
            s.step();
            const uint64_t periodUs = static_cast<uint64_t>(1e6 / s.panelHz);
            while (lastSlotUs + periodUs <= s.nowUs) {
                lastSlotUs += periodUs;
                ++slot;
                // 半速、或面板比串流快（切換中）時每張顯示兩格是預期中的：只在 1:1 時照 badEvery 掉格
                const bool oneToOne = s.div == 1 && HzLadder::sameHz(s.panelHz, s.hostHz);
                const bool newFrame = oneToOne ? (badEvery == 0 || (slot % static_cast<uint32_t>(badEvery)) != 0) : (slot % 2u) == 0;
                rate.onSlot(newFrame, lastSlotUs);
                if (s.ladder.ownsDown()) {
                    if (rate.takeDownDecision() != AutoRate::Reason::None) {
                        s.ladder.requestRepeatDown(lastSlotUs);
                    }
                }
                else if (s.ladder.floorWanted()) {
                    if (rate.takeDownDecision() != AutoRate::Reason::None) {
                        s.ladder.requestFloor(lastSlotUs);
                    }
                }
                else if (s.ladder.holdsDown()) {
                    (void) rate.takeDownDecision();
                }
                if (s.ladder.takeSwitched()) {
                    rate.noteRateChanged(lastSlotUs);
                }
                if (const int w = s.ladder.takeWantHalf(); w != 0) {
                    rate.forceDown(w == 2);
                }
                const AutoRate::Request r = rate.poll(lastSlotUs);
                if (r.div != 0 && !r.retry) {
                    // host：分頻後低於 45 fps 就拒絕
                    const bool ok = s.hostHz / static_cast<float>(r.div) >= 45.0f;
                    hostRefusedHalf += ok ? 0 : 1;
                    rate.onApplied(r.div, ok, lastSlotUs);
                    if (ok) {
                        (r.div == 2 ? rateDown : rateUp)++;
                        s.div = r.div;
                    }
                }
            }
        }
    };
    // 72 Hz 每 20 格掉一格（每 15 秒 54 格）
    for (int i = 0; i < 80 && !s.ladder.onFloor(); ++i) {
        runSlots(kSec, 20);
    }
    CHECK(s.ladder.floors() == 1 && s.ladder.hostHz() == 144.0f && s.panelHz == 144.0f && s.hostHz == 144.0f,
          "floor: back at 144 (floors %u host %.0f panel %.0f)", s.ladder.floors(), s.ladder.hostHz(), s.panelHz);
    CHECK(rateDown == 1 && rate.div() == 2 && hostRefusedHalf == 0, "then half rate, never refused (down %d refused %d)", rateDown, hostRefusedHalf);
    CHECK(s.ladder.onFloor(), "on the floor");
    // 在底：階梯不動（QP 25 的半速，預估全速 31）
    const size_t n = s.events.size();
    runSlots(30 * kSec, 0);
    CHECK(s.events.size() == n && rate.div() == 2, "ladder idle on the floor");
    // 線路乾淨一陣子 → AutoRate 升回全速 → 階梯用半速的 QP（25＋6＝31）馬上決定降到預估夠好的一階（90：31−4.1＝26.9）
    runSlots(120 * kSec, 0);
    CHECK(rateUp == 1 && rate.div() == 1 && !s.ladder.onFloor(), "left the floor (ups %d)", rateUp);
    CHECK(s.ladder.hostHz() == 90.0f && s.panelHz == 90.0f, "straight to the step the half-rate QP predicts (host %.0f)", s.ladder.hostHz());
}

// 開場更新率的一半也低於下限（72 Hz 開場只有一階；90 Hz 開場：90／72，底＝90 Hz 半速 45 fps 可以）
void testFloorConditions()
{
    {
        Sim s;
        s.settingsPath = true;
        s.start(nullptr, 0, 90.0f);
        s.qpAt = [](float hz) { return hz > 80.0f ? 369 : 240; };
        s.run(90 * kSec);
        CHECK(s.ladder.hostHz() == 72.0f && s.ladder.floorWanted(), "90 Hz session: floor is 90 Hz at half rate (45 fps)");
    }
    {
        Sim s;
        s.settingsPath = true;
        s.start(nullptr, 0, 144.0f);
        s.run(30 * kSec);
        CHECK(!s.ladder.floorWanted() && s.ladder.ownsDown(), "not at the lowest step: normal step down");
        s.div = 2;
        s.run(kSec);
        CHECK(!s.ladder.floorWanted() && !s.ladder.ownsDown(), "half rate: neither");
    }
}

// dev 的時間表：自動的判斷不作用，forceSwitch／forceFloor 走同一條路徑
void testManualSchedule()
{
    Sim s;
    const float listed[] = {144.0f};
    s.settingsPath = true;
    s.manual = true;
    s.settingsDelayUs = 2 * kSec;
    s.qpAt = [](float) { return 369; };  // 畫質很差也不自己動
    s.start(listed, 1, 144.0f);
    s.run(120 * kSec);
    CHECK(s.hostChangeRequests() == 0 && panelRequests(s, HzLadder::PanelPath::Settings) == 0, "no automatic switch");
    CHECK(!s.ladder.ownsDown() && !s.ladder.floorWanted() && s.ladder.holdsDown(), "AutoRate's half-rate decisions are held");
    CHECK(s.ladder.forceSwitch(90.0f, s.nowUs), "forced 90");
    CHECK(!s.ladder.forceSwitch(72.0f, s.nowUs), "busy");
    s.run(10 * kSec);
    CHECK(s.ladder.hostHz() == 90.0f && s.panelHz == 90.0f, "at 90");
    CHECK(s.ladder.downs() == 0 && s.ladder.ups() == 0, "not counted as an automatic step");
    CHECK(!s.ladder.forceFloor(s.nowUs), "floor only from the lowest step");
    CHECK(s.ladder.forceSwitch(72.0f, s.nowUs), "forced 72");
    s.run(10 * kSec);
    CHECK(s.ladder.forceFloor(s.nowUs), "forced floor");
    s.run(10 * kSec);
    CHECK(s.ladder.hostHz() == 144.0f && s.ladder.takeWantHalf() == 1 && !s.ladder.holdsDown(), "back at 144, half rate wanted");
    s.div = 2;
    s.run(kSec);
    CHECK(s.ladder.onFloor(), "on the floor");
}

void testPanelSettingText()
{
    // 非 Steam 捷徑：高 32 位元是捷徑 id、種類 2
    const unsigned long long shortcut = (3000000001ull << 32) | 0x02000000ull;
    CHECK(PanelSettingText::appKeyFromEnv(std::to_string(shortcut).c_str(), "0") == "steam.app.3000000001", "shortcut id");
    CHECK(PanelSettingText::appKeyFromEnv("620980", nullptr) == "steam.app.620980", "steam app id");
    CHECK(PanelSettingText::appKeyFromEnv(nullptr, "620980") == "steam.app.620980", "SteamAppId fallback");
    CHECK(PanelSettingText::appKeyFromEnv(nullptr, nullptr).empty() && PanelSettingText::appKeyFromEnv("0", "0").empty(), "none");
    CHECK(PanelSettingText::appKeyFromEnv("abc", "x").empty() && PanelSettingText::appKeyFromEnv("12 34", nullptr).empty(), "garbage");
    double v = 0.0;
    CHECK(PanelSettingText::parseFloatReply("steam.app.5.preferredRefreshRate=144.000000\n", "steam.app.5.preferredRefreshRate", &v) && v == 144.0,
          "reply parsed (%f)", v);
    CHECK(PanelSettingText::parseFloatReply("noise\nsteam.app.5.preferredRefreshRate=90.000008\n", "steam.app.5.preferredRefreshRate", &v) &&
              PanelSettingText::sameHz(v, 90.0),
          "second line");
    CHECK(!PanelSettingText::parseFloatReply("", "steam.app.5.preferredRefreshRate", &v), "missing setting prints nothing");
    CHECK(!PanelSettingText::parseFloatReply("steam.app.55.preferredRefreshRate=90\n", "steam.app.5.preferredRefreshRate", &v), "other key");
    CHECK(!PanelSettingText::parseFloatReply("xsteam.app.5.preferredRefreshRate=90\n", "steam.app.5.preferredRefreshRate", &v), "not at line start");
    const char* vrpath = "{\n\t\"config\" : \n\t[\n\t\t\"/home/u/.config/openvr/config\"\n\t],\n\t\"runtime\" : \n\t[\n\t\t\"/opt/steamvr\"\n\t],\n\t\"version\" : 1\n}";
    CHECK(PanelSettingText::runtimeDirFromVrpath(vrpath) == "/opt/steamvr", "runtime dir");
    CHECK(PanelSettingText::runtimeDirFromVrpath("{\"runtime\" : null}").empty() && PanelSettingText::runtimeDirFromVrpath("{}").empty() &&
              PanelSettingText::runtimeDirFromVrpath("{\"runtime\":[\"relative/dir\"]}").empty(),
          "bad vrpath");
    long pid = 0;
    std::string key;
    double hz = 0.0;
    CHECK(PanelSettingText::decodeMarker(PanelSettingText::encodeMarker(4321, "steam.app.3000000001", 144.0), &pid, &key, &hz) && pid == 4321 &&
              key == "steam.app.3000000001" && hz == 144.0,
          "marker round trip");
    CHECK(!PanelSettingText::decodeMarker("4321\nsteam.app.1\n", &pid, &key, &hz), "no value");
    CHECK(!PanelSettingText::decodeMarker("4321\nsteamvr\n144\n", &pid, &key, &hz), "not an app key");
    CHECK(!PanelSettingText::decodeMarker("4321\nsteam.app.1; rm\n144\n", &pid, &key, &hz), "key with other characters");
    CHECK(!PanelSettingText::decodeMarker("4321\nsteam.app.1\n1000\n", &pid, &key, &hz), "value out of range");
    CHECK(!PanelSettingText::decodeMarker("0\nsteam.app.1\n144\n", &pid, &key, &hz) && !PanelSettingText::decodeMarker("", &pid, &key, &hz), "bad pid");
}

int main()
{
    testRungs();
    testTargets();
    testOldHost();
    testHostNotCapable();
    testQualityDown();
    testHysteresisNoDown();
    testPanelRefused();
    testPanelTimeout();
    testPanelLateThenFollow();
    testHostRefusesChange();
    testHostStopsAnswering();
    testUpAndProbeFail();
    testUpFailBackoff();
    testNotCalmBlocksUp();
    testFollow();
    testFollowIgnoresShortThrottle();
    testFollowWaitsForFullRate();
    testFollowLongThrottleOnPanelLockedSession();
    testRepeatDownWithAutoRate();
    testPanelLockedStillReachesHalfRate();
    testTakeDownDecision();
    testHalfRateRefusalClearedByRateChange();
    testSettingsPathFirstWhenOnlyCurrentRateListed();
    testRuntimeRefusedFallsBackToSetting();
    testRuntimeIgnoredFallsBackToSetting();
    testSettingTimeout();
    testSettingWriteFails();
    testSlowPathDwell();
    testFloor();
    testFloorConditions();
    testManualSchedule();
    testPanelSettingText();
    std::printf("%s: %d checks, %d failed\n", g_Fail == 0 ? "PASS" : "FAIL", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
