// VipleStream 2.0 §VR-RATE-HZ（2026-12-05）：C2S_HZ／S2C_HZ 的協定往返（離線，不連 Qt、OpenXR、SteamVR）。
// 頭盔端用真的 xrrate::HzLadder，host 端用真的 vr::refresh::judge()／tracker_t（Sunshine/src/vr/vr_refresh.h），
// 兩邊只靠 VipleVr.h 的 TLV 位元組溝通；面板（runtime）與 SteamVR driver 是這裡模擬的。
// 要確認的是兩邊各自寫的規則接得起來：原因代碼、更新率的取整與容差、回覆與每秒狀態的分辨、新舊版互通。
// host 端「收到要求之後怎麼呼叫這些規則」照 Sunshine/src/stream.cpp 的 vr_refresh_request()／vr_refresh_tick() 重寫了一份
// （那兩個函式本身要整個 server 才編得起來）。
// 建置：見 build.sh（-I 要有 moonlight-qt/app、common-c 的 src、Sunshine 根目錄）
#include <cstdint>

#include "VipleVr.h"
#include "src/vr/vr_refresh.h"
#include "streaming/xr/xrrateauto.h"
#include "streaming/xr/xrratehz.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

using xrrate::HzLadder;

// 兩邊的原因代碼是同一組數字（XrContext 直接轉型送出）
static_assert(static_cast<int>(HzLadder::Reason::Query) == VIPLE_VR_HZ_REASON_QUERY, "reason");
static_assert(static_cast<int>(HzLadder::Reason::QualityDown) == VIPLE_VR_HZ_REASON_AUTO_DOWN, "reason");
static_assert(static_cast<int>(HzLadder::Reason::Up) == VIPLE_VR_HZ_REASON_AUTO_UP, "reason");
static_assert(static_cast<int>(HzLadder::Reason::Follow) == VIPLE_VR_HZ_REASON_FOLLOW, "reason");
static_assert(static_cast<int>(HzLadder::Reason::Revert) == VIPLE_VR_HZ_REASON_REVERT, "reason");
static_assert(static_cast<int>(HzLadder::Reason::RepeatDown) == VIPLE_VR_HZ_REASON_REPEAT_DOWN, "reason");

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

using Tlv = std::vector<uint8_t>;

// ── host：SteamVR driver（模擬）＋ vr_refresh.h（真的）────────────────────────────────────────────
struct HostSim {
    vr::refresh::tracker_t rf;
    bool pcvr = true;
    bool understandsHz = true;     // false＝舊 host：不認得 C2S_HZ，整則略過
    bool driverCapable = true;     // HELLO 帶 VRIPC_DCAP_SET_REFRESH
    bool sendsRuntimeFlag = true;  // false＝2.1.55 以前的 host：沒有 VIPLE_VR_HZ_F_RUNTIME
    bool ownRuntime = false;       // 這一場走我們自己的 OpenXR runtime（§VR-RT-PACE）；driverCapable＝遊戲的 runtime 認得指令
    bool dualSteamVr = false;      // 開發用的 SteamVR 雙影像
    bool driverResponds = true;    // false＝driver 收到 SET_REFRESH 卻沒有回報
    int64_t driverDelayMs = 30;
    uint32_t driverAckMhz = 0;     // driver 最近回報已套用的值（bridge::live_refresh_mhz）
    uint32_t driverActualMhz = 144000;
    uint32_t driverAskMhz = 0;
    int64_t driverApplyAtMs = -1;
    std::function<int(int)> qpX100At = [](int) { return 2000; };  // 在某個更新率（×10）下編碼器的平均 QP×100
    int targetKbps = 8000;
    int sessionKbps = 150000;
    std::vector<Tlv> out;          // 這一步要送給頭盔的 S2C
    uint32_t requestsSeen = 0, refused = 0, applied = 0;

    explicit HostSim(int hz)
    {
        rf.reset(hz * 10);
        driverActualMhz = static_cast<uint32_t>(hz) * 1000u;
    }

    vr::refresh::ctx_t ctx() const
    {
        vr::refresh::ctx_t c;
        c.pcvr = pcvr;
        c.driver_capable = pcvr && driverCapable;
        c.dual_steamvr = dualSteamVr && sendsRuntimeFlag;  // 舊 host 沒有這個排除
        c.session_hz_x10 = rf.session_hz_x10();
        c.live_hz_x10 = rf.live_hz_x10();
        c.pending = rf.pending();
        return c;
    }

    void status(uint8_t result, uint16_t seq)
    {
        VIPLE_VR_TLV_HZ_STATUS s {};
        s.hzX10 = static_cast<uint16_t>(rf.live_hz_x10());
        s.seq = seq;
        s.result = result;
        s.flags = static_cast<uint8_t>((vr::refresh::capable(ctx()) ? VIPLE_VR_HZ_F_CAPABLE : 0) |
                                       (ownRuntime && sendsRuntimeFlag ? VIPLE_VR_HZ_F_RUNTIME : 0));
        s.codec = 1;
        s.div = 1;
        s.qpX10 = vr::refresh::status_qp_x10(qpX100At(rf.live_hz_x10()));
        s.targetKbps = static_cast<uint32_t>(targetKbps);
        Tlv t(2 + sizeof(s));
        t[0] = VIPLE_VR_S2C_HZ;
        t[1] = sizeof(s);
        std::memcpy(t.data() + 2, &s, sizeof(s));
        out.push_back(t);
    }

    void driverSend(uint32_t mhz, int64_t nowMs)
    {
        driverAskMhz = mhz;
        driverApplyAtMs = driverResponds ? nowMs + driverDelayMs : -1;
    }

    void onC2S(const Tlv& t, int64_t nowMs)
    {
        if (!understandsHz || t.size() < 2 + sizeof(VIPLE_VR_TLV_HZ) || t[0] != VIPLE_VR_C2S_HZ) {
            return;
        }
        VIPLE_VR_TLV_HZ req {};
        std::memcpy(&req, t.data() + 2, sizeof(req));
        ++requestsSeen;
        rf.note_client();
        const auto verdict = vr::refresh::judge(req.hzX10, req.reason == VIPLE_VR_HZ_REASON_QUERY, ctx());
        switch (verdict) {
            case vr::refresh::verdict_e::apply:
                driverSend(rf.begin(req.hzX10, req.seq, nowMs), nowMs);
                break;
            case vr::refresh::verdict_e::already:
                status(VIPLE_VR_HZ_RESULT_APPLIED, req.seq);
                break;
            default:
                ++refused;
                status(VIPLE_VR_HZ_RESULT_REFUSED, req.seq);
                break;
        }
    }

    void tick(int64_t nowMs)
    {
        if (driverApplyAtMs >= 0 && nowMs >= driverApplyAtMs) {
            driverApplyAtMs = -1;
            driverActualMhz = driverAskMhz;
            driverAckMhz = driverAskMhz;
        }
        if (!rf.client_seen()) {
            return;  // 舊 client：什麼都不送
        }
        if (rf.pending()) {
            if (const auto o = rf.poll(driverAckMhz, nowMs)) {
                if (o->applied) {
                    ++applied;
                    status(VIPLE_VR_HZ_RESULT_APPLIED, o->seq);
                }
                else {
                    ++refused;
                    driverSend(o->revert_mhz, nowMs);
                    status(VIPLE_VR_HZ_RESULT_REFUSED, o->seq);
                }
            }
        }
        if (rf.status_due(nowMs)) {
            status(VIPLE_VR_HZ_RESULT_STATUS, 0);
        }
    }
};

// ── 頭盔：面板（模擬）＋ HzLadder（真的）＋ XrContext::pcvrRateHzSlot() 的收送（照寫一份）──────────────────
struct HeadsetSim {
    HzLadder ladder;
    bool sendsHz = true;           // false＝舊 client：沒有這個功能
    bool dual = false;             // 一幀兩張影像（雙顯卡 VR 加速）
    bool knowsRuntimeFlag = true;  // false＝2.1.55 以前的 client：單顯卡照舊只看 CAPABLE，雙顯卡整場不查
    uint32_t revived = 0;
    bool panelAccepts = true;
    int64_t panelDelayMs = 300;
    float panelHz;                 // 量到的值（帶小數，像真的 predictedDisplayPeriod 換算出來的）
    float panelWantHz = 0.0f;
    int64_t panelApplyAtMs = -1;
    std::vector<Tlv> out;          // 這一步要送給 host 的 C2S
    uint32_t panelRequests = 0;

    static float measured(float nominal) { return nominal * 0.999f; }  // 143.86、119.88、89.91、71.93

    explicit HeadsetSim(float hz) : panelHz(measured(hz)) {}

    void onS2C(const Tlv& t, uint64_t nowUs)
    {
        if (t.size() < 2 + sizeof(VIPLE_VR_TLV_HZ_STATUS) || t[0] != VIPLE_VR_S2C_HZ) {
            return;
        }
        VIPLE_VR_TLV_HZ_STATUS s {};
        std::memcpy(&s, t.data() + 2, sizeof(s));
        const bool runtimePath = knowsRuntimeFlag && (s.flags & VIPLE_VR_HZ_F_RUNTIME) != 0;
        const bool capable = xrrate::hostCanSwitch((s.flags & VIPLE_VR_HZ_F_CAPABLE) != 0, runtimePath, dual);
        const float hostHz = static_cast<float>(s.hzX10) / 10.0f;
        if (s.result == VIPLE_VR_HZ_RESULT_STATUS) {
            ladder.onHostStatus(hostHz, capable, s.qpX10, nowUs);
            if (capable && runtimePath && ladder.hostBecameCapable(nowUs)) {
                ++revived;
            }
        }
        else {
            ladder.onHostReply(s.seq, s.result == VIPLE_VR_HZ_RESULT_APPLIED, hostHz, capable, nowUs);
        }
    }

    void tick(int64_t nowMs, uint64_t nowUs)
    {
        if (panelApplyAtMs >= 0 && nowMs >= panelApplyAtMs) {
            panelApplyAtMs = -1;
            panelHz = measured(panelWantHz);
        }
        if (!sendsHz) {
            return;
        }
        ladder.onPanel(panelHz, nowUs);
        ladder.setStreamState(1, true);
        const HzLadder::Action a = ladder.poll(nowUs);
        if (a.kind == HzLadder::Action::Kind::SendHost) {
            VIPLE_VR_TLV_HZ req {};
            req.hzX10 = static_cast<uint16_t>(std::lround(static_cast<double>(a.hz) * 10.0));
            req.reason = static_cast<uint8_t>(a.reason);
            req.seq = a.seq;
            Tlv t(2 + sizeof(req));
            t[0] = VIPLE_VR_C2S_HZ;
            t[1] = sizeof(req);
            std::memcpy(t.data() + 2, &req, sizeof(req));
            out.push_back(t);
        }
        else if (a.kind == HzLadder::Action::Kind::RequestPanel) {
            ++panelRequests;
            if (panelAccepts) {
                panelWantHz = a.hz;
                panelApplyAtMs = nowMs + panelDelayMs;
            }
            ladder.onPanelRequestResult(panelAccepts, nowUs);
        }
    }
};

struct World {
    HostSim host;
    HeadsetSim hs;
    int64_t nowMs = 5000000;
    bool c2sLost = false;  // 控制連線不通：C2S 全掉
    bool s2cLost = false;

    explicit World(int hz) : host(hz), hs(static_cast<float>(hz))
    {
        hs.ladder.configure(nullptr, 0, static_cast<float>(hz), us());
    }
    uint64_t us() const { return static_cast<uint64_t>(nowMs) * 1000ull; }

    void run(int64_t ms)
    {
        const int64_t end = nowMs + ms;
        while (nowMs < end) {
            nowMs += 10;
            hs.tick(nowMs, us());
            for (const Tlv& t : hs.out) {
                if (!c2sLost) {
                    host.onC2S(t, nowMs);
                }
            }
            hs.out.clear();
            host.tick(nowMs);
            for (const Tlv& t : host.out) {
                if (!s2cLost) {
                    hs.onS2C(t, us());
                }
            }
            host.out.clear();
        }
    }
    // 兩端與面板、driver 都在同一個更新率上
    bool allAt(int hz) const
    {
        return HzLadder::sameHz(hs.panelHz, static_cast<float>(hz)) && HzLadder::sameHz(hs.ladder.hostHz(), static_cast<float>(hz)) &&
               host.rf.live_hz() == hz && host.driverActualMhz == static_cast<uint32_t>(hz) * 1000u;
    }
};

// QP 模型：72 fps 時是 qp72，每張的位元減半就 +6，頂在編碼器的上限 36.9
std::function<int(int)> qpModel(double qp72)
{
    return [qp72](int hzX10) {
        const double q = qp72 + 6.0 * std::log2(static_cast<double>(hzX10) / 720.0);
        return static_cast<int>(std::lround((std::min)(q, 36.9) * 100.0));
    };
}

void testDownAndUp()
{
    World w(144);
    w.host.qpX100At = qpModel(26.0);  // 144 fps：32（糊）、72 fps：26
    w.run(90 * 1000);
    CHECK(w.allAt(72), "panel=%.2f ladderHost=%.1f hostLive=%d driver=%u", w.hs.panelHz, w.hs.ladder.hostHz(), w.host.rf.live_hz(), w.host.driverActualMhz);
    CHECK(w.hs.ladder.downs() == 1 && w.hs.panelRequests == 1 && w.host.applied == 1 && w.host.refused == 0, "downs=%u panelReq=%u applied=%u refused=%u",
          w.hs.ladder.downs(), w.hs.panelRequests, w.host.applied, w.host.refused);
    CHECK(w.host.rf.changed(), "host should know it left the negotiated rate");
    // 編碼器照 144 fps 建立、實際 72 fps：設定值是目標的兩倍，每張的位元才是目標 ÷ 72
    CHECK(vr::refresh::enc_setting_kbps(8000, 150000, 1440, w.host.rf.live_hz_x10(), 1) == 16000, "enc=%d",
          vr::refresh::enc_setting_kbps(8000, 150000, 1440, w.host.rf.live_hz_x10(), 1));
    // 72 fps、QP 26：升一階的預估都超過 25，十分鐘不動
    w.run(600 * 1000);
    CHECK(w.allAt(72) && w.hs.ladder.ups() == 0, "ups=%u", w.hs.ladder.ups());
    // 線路變好（72 fps 的 QP 16 → 144 fps 預估 22）：升回 144，host 回到協商值
    w.host.qpX100At = qpModel(16.0);
    w.run(240 * 1000);
    CHECK(w.allAt(144), "panel=%.2f ladderHost=%.1f hostLive=%d", w.hs.panelHz, w.hs.ladder.hostHz(), w.host.rf.live_hz());
    CHECK(!w.host.rf.changed() && w.hs.ladder.ups() >= 1 && w.host.refused == 0, "ups=%u refused=%u", w.hs.ladder.ups(), w.host.refused);
}

void testPartialStep()
{
    // 144 fps 的 QP 31.5：降到 90（預估 27.4）不夠好、72（25.5）才夠 → 一次到 72；QP 31、qp72=25 時 90 就夠（預估 27.0）
    World w(144);
    w.host.qpX100At = [](int hzX10) { return hzX10 >= 1400 ? 3100 : (hzX10 >= 1150 ? 2940 : (hzX10 >= 850 ? 2690 : 2500)); };
    w.run(90 * 1000);
    CHECK(w.allAt(90), "panel=%.2f hostLive=%d", w.hs.panelHz, w.host.rf.live_hz());
}

void testOldHost()
{
    World w(144);
    w.host.understandsHz = false;
    w.host.qpX100At = qpModel(30.0);
    w.run(120 * 1000);
    CHECK(w.hs.ladder.disabled() && !w.hs.ladder.usable(), "old host must disable the ladder");
    CHECK(w.hs.panelRequests == 0 && w.allAt(144), "panel must not be touched: requests=%u panel=%.2f", w.hs.panelRequests, w.hs.panelHz);
    CHECK(w.host.requestsSeen == 0, "seen=%u", w.host.requestsSeen);
    CHECK(!w.hs.ladder.hostBecameCapable(1) && w.hs.ladder.disabled(), "a ladder that never got an answer must stay off");
}

void testOldClient()
{
    World w(144);
    w.hs.sendsHz = false;
    w.host.qpX100At = qpModel(30.0);
    uint32_t sent = 0;
    for (int i = 0; i < 6000; ++i) {
        w.nowMs += 10;
        w.host.tick(w.nowMs);
        sent += static_cast<uint32_t>(w.host.out.size());
        w.host.out.clear();
    }
    CHECK(sent == 0 && w.host.rf.live_hz() == 144, "an old client must never receive S2C_HZ: sent=%u", sent);
}

void testDriverTooOld()
{
    // 新 host、舊 SteamVR driver（HELLO 沒有 SET_REFRESH）：查詢的回覆沒有 CAPABLE → 整場停用，面板不碰
    World w(144);
    w.host.driverCapable = false;
    w.host.qpX100At = qpModel(30.0);
    w.run(120 * 1000);
    CHECK(w.hs.ladder.queried() && w.hs.ladder.disabled(), "queried=%d disabled=%d", w.hs.ladder.queried(), w.hs.ladder.disabled());
    CHECK(w.hs.panelRequests == 0 && w.allAt(144), "requests=%u", w.hs.panelRequests);
}

void testNotPcvr()
{
    World w(144);
    w.host.pcvr = false;
    w.host.qpX100At = qpModel(30.0);
    w.run(120 * 1000);
    CHECK(w.hs.ladder.disabled() && w.hs.panelRequests == 0, "requests=%u", w.hs.panelRequests);
}

void testDriverNeverConfirms()
{
    // driver 說支援、卻沒有在 1.5 秒內回報：host 拒絕並叫 driver 回原值，頭盔把面板換回去，這一場不再試
    World w(144);
    w.host.driverResponds = false;
    w.host.qpX100At = qpModel(30.0);
    w.run(60 * 1000);
    CHECK(w.hs.ladder.hostRefused() && !w.hs.ladder.usable(), "hostRefused=%d", w.hs.ladder.hostRefused());
    CHECK(w.host.rf.live_hz() == 144 && !w.host.rf.pending() && w.host.driverAskMhz == 144000u, "live=%d ask=%u", w.host.rf.live_hz(), w.host.driverAskMhz);
    CHECK(HzLadder::sameHz(w.hs.panelHz, 144.0f) && w.hs.panelRequests == 2, "panel back at 144: %.2f, requests=%u", w.hs.panelHz, w.hs.panelRequests);
    w.run(600 * 1000);
    CHECK(w.hs.panelRequests == 2, "no further attempts: %u", w.hs.panelRequests);
}

void testPanelRefuses()
{
    // Steam Frame 的 SteamVR（2026-10-02 實測只列舉目前的更新率）：runtime 當場拒絕 → host 完全沒被要求過換
    World w(144);
    w.hs.panelAccepts = false;
    w.host.qpX100At = qpModel(30.0);
    w.run(120 * 1000);
    CHECK(w.hs.ladder.panelUnavailable() && !w.hs.ladder.usable() && w.hs.panelRequests == 1, "requests=%u", w.hs.panelRequests);
    CHECK(w.host.rf.live_hz() == 144 && w.host.applied == 0 && w.host.driverAskMhz == 0u, "host must be untouched: live=%d ask=%u", w.host.rf.live_hz(),
          w.host.driverAskMhz);
    // 這時「該降半速」不歸階梯管：AutoRate 照舊
    CHECK(!w.hs.ladder.ownsDown(), "half rate must stay with AutoRate once the panel cannot change");
}

void testFollowUserChange()
{
    // 使用者在頭盔的 SteamVR 設定把這個程式的更新率改成 90：面板量到 89.91，host 跟上到 90.0
    World w(144);
    w.run(10 * 1000);
    w.hs.panelHz = HeadsetSim::measured(90.0f);
    w.run(10 * 1000);
    CHECK(w.allAt(90) && w.hs.ladder.follows() == 1 && w.hs.panelRequests == 0, "follows=%u hostLive=%d", w.hs.ladder.follows(), w.host.rf.live_hz());
    CHECK(w.host.rf.live_hz_x10() == 900, "host rounds the measured 89.9 to 90.0: %d", w.host.rf.live_hz_x10());
    // 改成比這一場協商值還高的（開場 90 的另一場）：host 拒絕，面板維持使用者設的，只問一次
    World w2(90);
    w2.run(10 * 1000);
    w2.hs.panelHz = HeadsetSim::measured(120.0f);
    w2.run(60 * 1000);
    CHECK(w2.host.rf.live_hz() == 90 && w2.host.refused == 1 && w2.hs.panelRequests == 0, "live=%d refused=%u", w2.host.rf.live_hz(), w2.host.refused);
}

void testControlLinkDrops()
{
    // 面板換好了、要求 host 的那幾筆在控制連線上掉了：重送，通了之後照樣完成（host 對重複的要求回「已經是」）
    World w(144);
    w.host.qpX100At = qpModel(26.0);
    w.run(39 * 1000);
    CHECK(w.allAt(144), "nothing before the evidence is in");
    w.s2cLost = true;  // host 換了、回覆與狀態都到不了頭盔
    w.run(6 * 1000);
    w.s2cLost = false;
    w.run(30 * 1000);
    CHECK(w.allAt(72) && w.host.refused == 0, "panel=%.2f ladderHost=%.1f hostLive=%d refused=%u", w.hs.panelHz, w.hs.ladder.hostHz(), w.host.rf.live_hz(),
          w.host.refused);
}

// ── §VR-RT-PACE：雙顯卡 VR 加速與 runtime 路徑 ──────────────────────────────────────────────────

void testDualRuntimePath()
{
    World w(144);
    w.hs.dual = true;
    w.host.ownRuntime = true;
    w.host.qpX100At = qpModel(26.0);
    w.run(90 * 1000);
    CHECK(w.allAt(72) && w.host.refused == 0 && w.hs.revived == 0, "panel=%.2f hostLive=%d", w.hs.panelHz, w.host.rf.live_hz());
}

void testDualOldPeers()
{
    // 更早的 host（沒有 RUNTIME 旗標；開發用的 SteamVR 雙影像會說 CAPABLE）：雙顯卡的場次不可以動面板
    World a(144);
    a.hs.dual = true;
    a.host.sendsRuntimeFlag = false;
    a.host.dualSteamVr = true;
    a.host.qpX100At = qpModel(30.0);
    a.run(120 * 1000);
    CHECK(a.hs.ladder.disabled() && a.hs.panelRequests == 0 && a.allAt(144), "requests=%u", a.hs.panelRequests);
    // 新的 host、同一條 SteamVR 雙影像：host 自己就說不能
    World b(144);
    b.hs.dual = true;
    b.host.dualSteamVr = true;
    b.host.qpX100At = qpModel(30.0);
    b.run(120 * 1000);
    CHECK(b.hs.ladder.disabled() && b.hs.panelRequests == 0 && b.allAt(144), "requests=%u", b.hs.panelRequests);
    // 新的 host、遊戲載入的是舊的 runtime（從來沒有回報）：整場不換、只問一次
    World c(144);
    c.hs.dual = true;
    c.host.ownRuntime = true;
    c.host.driverCapable = false;
    c.host.qpX100At = qpModel(30.0);
    c.run(120 * 1000);
    CHECK(c.hs.ladder.disabled() && c.hs.panelRequests == 0 && c.hs.revived == 0 && c.host.requestsSeen == 1, "seen=%u", c.host.requestsSeen);
    // 舊 client（不認得旗標）、單顯卡的 runtime 路徑、新 host：和 SteamVR 的場次一樣能用
    World d(144);
    d.hs.knowsRuntimeFlag = false;
    d.host.ownRuntime = true;
    d.host.qpX100At = qpModel(26.0);
    d.run(90 * 1000);
    CHECK(d.allAt(72) && d.host.refused == 0, "panel=%.2f hostLive=%d", d.hs.panelHz, d.host.rf.live_hz());
}

void testRuntimeAttachesLate()
{
    // 查詢的時候遊戲還在開：host 先說不能，接上 runtime 之後每秒的狀態變成能 → 階梯這時才開始
    World w(144);
    w.hs.dual = true;
    w.host.ownRuntime = true;
    w.host.driverCapable = false;
    w.host.qpX100At = qpModel(26.0);
    w.run(40 * 1000);
    CHECK(w.hs.ladder.disabled() && w.allAt(144), "disabled=%d", w.hs.ladder.disabled());
    w.host.driverCapable = true;
    w.run(5 * 1000);
    CHECK(!w.hs.ladder.disabled() && w.hs.ladder.usable() && w.hs.revived == 1 && w.allAt(144), "revived=%u", w.hs.revived);
    w.run(90 * 1000);
    CHECK(w.allAt(72) && w.host.refused == 0, "panel=%.2f hostLive=%d", w.hs.panelHz, w.host.rf.live_hz());
    // SteamVR 的場次不會這樣復活（行為和以前相同）
    World s(144);
    s.host.driverCapable = false;
    s.run(40 * 1000);
    s.host.driverCapable = true;
    s.run(60 * 1000);
    CHECK(s.hs.ladder.disabled() && s.hs.revived == 0, "revived=%u", s.hs.revived);
}

}  // namespace

int main()
{
    testDualRuntimePath();
    testDualOldPeers();
    testRuntimeAttachesLate();
    testDownAndUp();
    testPartialStep();
    testOldHost();
    testOldClient();
    testDriverTooOld();
    testNotPcvr();
    testDriverNeverConfirms();
    testPanelRefuses();
    testFollowUserChange();
    testControlLinkDrops();
    std::printf("%s: %d checks, %d failed\n", g_Fail ? "FAIL" : "PASS", g_Checks, g_Fail);
    return g_Fail ? 1 : 0;
}
