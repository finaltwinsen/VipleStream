// VipleStream 2.0 §VR-HUD（2026-12-17）：頭盔「串流狀態」面板的純邏輯——狀態結構、STATS 判讀、「和前一秒不同」的判斷、
// 顯示時機、組合鍵、每秒資料的快照、把面板投影到左眼影像（驗圖用）。
//
// 使用者 12-17：「我在串流的時候常常根本不知道你開了什麼關了什麼」。所以面板的規則是：
//   - 不知道的就不寫，不猜（舊主機的 STATS 只有 40 B；開發中的主機會送 56 B 但欄位全是 0）；
//   - 要求了卻沒生效的一定寫原因；
//   - 自動改變的項目標記一段時間，數值正常跳動不算改變。
//
// 只依賴標準函式庫與 VipleVr.h：不連 Qt／OpenXR 就能測（moonlight-qt/tests/xr_status_panel）。文字與貼圖在 xrstatuspanel.cpp。
#pragma once

#include <VipleVr.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace xrstatus {

// ── 版面（XrContext 的 quad 與貼圖共用）──
// 頭鎖（view space）、水平正中、垂直中心偏下約 13.5°（12～15° 之間，不擋正中央視線也不低到看不到），
// 兩眼皆可見，深度固定 1.8 m（1.5～2 m 之間）。所有位置與大小參數集中於此。
constexpr int kImageW = 640;
constexpr int kImageH = 256;
constexpr float kPosX = 0.0f;       // 水平正中
constexpr float kPosY = -0.432f;    // 深度 1.8 m 下俯角約 13.5°（atan(0.432 / 1.8) ≈ 13.5°）
constexpr float kPosZ = -1.8f;      // 固定深度 1.8 m
constexpr float kWidthM = 0.58f;    // 水平視角約 18.3°（寬高比 640:256）
constexpr float kHeightM = 0.232f;  // 垂直視角約 7.4°（上緣約 -9.8°、下緣約 -17.2°）

// 五列（也是「哪一列改變了」的位元位置）
enum Row : int { kRowVideo = 0, kRowResolution, kRowFovea, kRowGpu, kRowLink, kRowCount };

// ── 狀態 ──
enum class Fovea : uint8_t { Unknown = 0, Off, On, NotActive };
enum class Gpu : uint8_t { Unknown = 0, One, Two, Stopped };  // Stopped＝這一場開始時用兩張、中途改成一張
enum class Link : uint8_t { Unknown = 0, Hotspot, Wifi, Wired, TailscaleDirect, TailscaleRelay, Vpn };
enum class DualMode : uint8_t { Auto = 0, On = 1, Off = 2 };  // 同 StreamingPreferences::vrDualGpuMode

// §VR-HUD T56：串流不順的原因。Normal 也會出現在 log 裡（原因恢復時）；面板正常時不畫這一列
enum class Cause : uint8_t { Normal = 0, HostNoFrames, HostSlow, LinkBad, HeadsetSlow };

constexpr int kReasonNone = -1;  // 沒有人說過原因（和代碼 0「其他原因」不同）

struct State {
    // 影像
    char codec[12] = {};     // 顯示用的名稱（"AV1"、"HEVC"…）；空字串＝不知道
    int streamHz = 0;        // 這一刻主機每秒該送幾張（面板更新率 ÷ 分頻）；0＝不知道
    int shownFps = -1;       // 頭盔每秒真正換上幾張新影像；-1＝還沒有資料
    bool halfRate = false;
    bool synth = false;      // 正在補幀
    bool synthPaused = false;  // 頭盔的顯示晶片負擔太重，暫時不補（§VR-SYNTH-LOADGUARD）
    // 解析度（每眼）
    int eyeW = 0, eyeH = 0;
    bool tiles = false;      // 每眼兩塊影像（eyeW×eyeH 是一塊的大小）
    int renderW = 0, renderH = 0;  // 0＝不知道
    bool renderMeasured = false;   // false＝只是給遊戲的建議值
    // 注視點
    Fovea fovea = Fovea::Unknown;
    int foveaReason = 0;     // NotActive 時的 VIPLE_VR_FOVEA_OFF_*；0＝主機沒說
    // 顯示卡
    Gpu gpu = Gpu::Unknown;
    int gpuReason = kReasonNone;  // One：VIPLE_VR_DUAL_UNAVAIL_*；Stopped：NOTICE 6 的 reason
    DualMode gpuMode = DualMode::Auto;
    int splitPermille = -1;  // 只送一張卡畫的繪圖佔全部的千分比；-1＝不知道
    bool eyesDiffer = false;
    // 連線
    int recvMbps = -1;
    int targetMbps = -1;
    int latencyMs = -1;
    Link link = Link::Unknown;
    int hotspotBand = 0;     // 2、5、6（GHz）；0＝不知道
    int dropped10s = 0;      // 最近 10 秒網路掉的幀
    int decoderStalls = 0;   // 這一場解碼器卡住幾次
    bool stale = false;      // 資料暫時沒有更新（保留最後一筆顯示，並以視覺標記提示）
    // §VR-HUD T56：遲滯之後的目前原因；Normal 時面板不佔位置
    Cause cause = Cause::Normal;
};

// ── 主機的 STATS ──
struct HostInfo {
    int renderW = 0, renderH = 0;  // 0＝不知道
    bool renderMeasured = false;
    int targetKbps = 0;            // 0＝不知道
    int splitPermille = -1;        // -1＝不知道
    uint8_t gpuState = VIPLE_VR_GPU_UNKNOWN;
    uint8_t gpuReason = 0;
    uint8_t foveaState = VIPLE_VR_FOVEA_UNKNOWN;
    bool eyesDiffer = false;
};

// 依 len 與每一個欄位自己的「不知道」判讀（不可以只看 len）。舊主機（40 B）全部回「不知道」——包括分工比例：
// 沒收到的欄位補 0 的話會變成「分工 0%」
inline HostInfo parseStats(const void* payload, size_t len)
{
    HostInfo h;
    if (payload == nullptr || len < offsetof(VIPLE_VR_TLV_STATS, statusFlags) + 1) {
        return h;
    }
    VIPLE_VR_TLV_STATS st;
    std::memset(&st, 0, sizeof(st));
    std::memcpy(&st, payload, (std::min)(len, sizeof(st)));
    if (st.renderW >= 64 && st.renderH >= 64) {
        h.renderW = st.renderW;
        h.renderH = st.renderH;
        h.renderMeasured = (st.statusFlags & VIPLE_VR_STATUS_F_RENDER_MEASURED) != 0;
    }
    h.targetKbps = static_cast<int>((std::min<uint32_t>)(st.targetKbps, 10000000u));
    if (st.gpuState <= VIPLE_VR_GPU_DUAL_STOPPED) {
        h.gpuState = st.gpuState;
    }
    h.gpuReason = st.gpuReason;
    // 分工比例只有「正在用兩張」才有意義；開發中的主機整段是 0，gpuState 也會是 0
    if (h.gpuState == VIPLE_VR_GPU_DUAL && st.splitPermille <= 1000) {
        h.splitPermille = st.splitPermille;
    }
    h.foveaState = st.foveaState;
    h.eyesDiffer = (st.statusFlags & VIPLE_VR_STATUS_F_EYES_DIFFER) != 0;
    return h;
}

// 顯示卡：主機 STATS 說的、兩種 NOTICE、client 自己知道的（有沒有協商成一幀兩張、設定是什麼）合在一起。
// stoppedReason／unavailReason＝收過的 NOTICE 6／7 的 reason，kReasonNone＝沒收過。先設好 s.gpuMode 再呼叫
inline void mergeGpu(State& s, const HostInfo& h, bool negotiatedDual, bool offeredDual, int stoppedReason, int unavailReason)
{
    s.splitPermille = -1;
    s.eyesDiffer = false;
    s.gpuReason = kReasonNone;
    if (h.gpuState == VIPLE_VR_GPU_DUAL_STOPPED || stoppedReason != kReasonNone) {
        // NOTICE 比每秒一則的 STATS 早到：收過停用通知之後，不管 STATS 還說兩張或已經說一張，這一場就是「改成一張」
        s.gpu = Gpu::Stopped;
        const bool hostSays = h.gpuState == VIPLE_VR_GPU_DUAL_STOPPED && (h.gpuReason != 0 || stoppedReason == kReasonNone);
        s.gpuReason = hostSays ? h.gpuReason : stoppedReason;
        return;
    }
    if (h.gpuState == VIPLE_VR_GPU_DUAL || (h.gpuState == VIPLE_VR_GPU_UNKNOWN && negotiatedDual)) {
        s.gpu = Gpu::Two;
        s.splitPermille = h.splitPermille;
        s.eyesDiffer = h.eyesDiffer;
        return;
    }
    s.gpu = Gpu::One;
    if (s.gpuMode == DualMode::Off) {
        s.gpuReason = VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF;  // 自己的設定，不必等主機說
    }
    else if (h.gpuState == VIPLE_VR_GPU_ONE) {
        s.gpuReason = h.gpuReason == 0 && unavailReason != kReasonNone ? unavailReason : h.gpuReason;
    }
    else if (unavailReason != kReasonNone) {
        s.gpuReason = unavailReason;
    }
    else if (!offeredDual) {
        s.gpuReason = VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER;  // 我們沒提「一幀兩張」，主機不可能選它
    }
}

// 注視點：requested＝設定開著、active＝協商結果真的有（client 照它還原，最可信）
inline void mergeFovea(State& s, const HostInfo& h, bool requested, bool active)
{
    s.foveaReason = 0;
    if (active) {
        s.fovea = Fovea::On;
    }
    else if (!requested) {
        s.fovea = Fovea::Off;
    }
    else {
        s.fovea = Fovea::NotActive;
        s.foveaReason = h.foveaState >= VIPLE_VR_FOVEA_OFF_RENDER ? h.foveaState : 0;
    }
}

// 面板更新率：runtime 的預測週期有 ±1% 的抖動，直接四捨五入會在 143／144 之間跳（還會被當成「改變了」）。
// 差不到 3% 就沿用上一個值；launchHz＝開場協商的值，差不到 3% 就用它
inline int snapHz(int prevHz, float measuredHz, int launchHz)
{
    if (!(measuredHz > 1.0f) || measuredHz > 1000.0f) {
        return prevHz;
    }
    const auto isNear = [measuredHz](int hz) {
        return hz > 0 && std::fabs(measuredHz - static_cast<float>(hz)) < 0.03f * static_cast<float>(hz);
    };
    if (isNear(prevHz)) {
        return prevHz;
    }
    return isNear(launchHz) ? launchHz : static_cast<int>(std::lround(measuredHz));
}

// §VR-HUD：面板更新率換成串流更新率。換到不同的更新率要連續兩次取樣都看到才採用，單次漏格量成一半，
// 不可以讓 streamHz 跟著跳、把狀態面板彈出來。第一次取樣與 x.div 改變（真的切半速）立刻生效，不可延遲。
class StreamRate
{
public:
    int update(float measuredHz, int div, int launchHz)
    {
        div = div > 1 ? div : 1;
        const bool divChanged = m_Div != div;
        m_Div = div;
        if (!(measuredHz > 1.0f) || measuredHz > 1000.0f) {
            m_PendingHz = 0;
            m_PendingCount = 0;
            return streamFromPanel();
        }
        const int candidate = snapHz(m_PanelHz, measuredHz, launchHz);
        if (m_PanelHz == 0 || divChanged || candidate == m_PanelHz) {
            m_PanelHz = candidate;
            m_PendingHz = 0;
            m_PendingCount = 0;
            return streamFromPanel();
        }
        m_PendingCount = m_PendingHz == candidate ? m_PendingCount + 1 : 1;
        m_PendingHz = candidate;
        if (m_PendingCount >= 2) {
            m_PanelHz = candidate;
            m_PendingHz = 0;
            m_PendingCount = 0;
        }
        return streamFromPanel();
    }
    int panelHz() const { return m_PanelHz; }
    int divisor() const { return m_Div; }
    void reset() { *this = StreamRate(); }

private:
    int streamFromPanel() const
    {
        if (m_PanelHz <= 0) {
            return 0;
        }
        return m_Div > 1 ? (m_PanelHz + m_Div / 2) / m_Div : m_PanelHz;
    }

    int m_PanelHz = 0;
    int m_PendingHz = 0;
    int m_PendingCount = 0;
    int m_Div = 1;
};

// 目標碼率比實收高很多才寫出來（「92 / 150 Mbps」）：差不到四分之一是正常的起伏
inline bool showTarget(int recvMbps, int targetMbps)
{
    return recvMbps >= 0 && targetMbps > 0 && targetMbps >= recvMbps + 10 && targetMbps * 4 >= recvMbps * 5;
}

// ── 「和前一秒不同」──
// 每秒餵一次，回傳這一次改變了的列（bit＝Row）。規則：
//   - 「不知道 → 知道」不算改變（開場、第一筆 STATS 到的時候）；
//   - 連線種類要新的值連續 3 秒、渲染解析度要連續 5 秒而且差超過一成，才算——連線偶爾閃一下、用動態解析度的遊戲，
//     不可以讓面板一直跳出來。
class ChangeTracker
{
public:
    static constexpr int kLinkStableTicks = 3;
    static constexpr int kRenderStableTicks = 5;

    uint32_t update(const State& s)
    {
        uint32_t mask = 0;
        // 影像
        if (s.codec[0] != '\0') {
            if (m_Codec[0] != '\0' && std::strncmp(m_Codec, s.codec, sizeof(m_Codec)) != 0) {
                mask |= 1u << kRowVideo;
            }
            std::memcpy(m_Codec, s.codec, sizeof(m_Codec));
        }
        if (s.streamHz > 0) {
            if (m_Hz > 0 && (m_Hz != s.streamHz || m_Half != s.halfRate || m_Synth != s.synth ||
                             m_SynthPaused != s.synthPaused)) {
                mask |= 1u << kRowVideo;
            }
            m_Hz = s.streamHz;
            m_Half = s.halfRate;
            m_Synth = s.synth;
            m_SynthPaused = s.synthPaused;
        }
        // 解析度
        if (s.eyeW > 0) {
            if (m_EyeW > 0 && (m_EyeW != s.eyeW || m_EyeH != s.eyeH || m_Tiles != s.tiles)) {
                mask |= 1u << kRowResolution;
            }
            m_EyeW = s.eyeW;
            m_EyeH = s.eyeH;
            m_Tiles = s.tiles;
        }
        if (s.renderW > 0 && s.renderMeasured && renderChanged(s.renderW, s.renderH)) {  // 建議值不比：只有量到的值之間才算
            mask |= 1u << kRowResolution;
        }
        // 注視點
        if (s.fovea != Fovea::Unknown) {
            if (m_Fovea != Fovea::Unknown && m_Fovea != s.fovea) {
                mask |= 1u << kRowFovea;
            }
            m_Fovea = s.fovea;
        }
        // 顯示卡
        if (s.gpu != Gpu::Unknown) {
            if (m_Gpu != Gpu::Unknown && (m_Gpu != s.gpu || m_EyesDiffer != s.eyesDiffer)) {
                mask |= 1u << kRowGpu;
            }
            m_Gpu = s.gpu;
            m_EyesDiffer = s.eyesDiffer;
        }
        // 連線
        if (s.link != Link::Unknown && linkChanged(s.link)) {
            mask |= 1u << kRowLink;
        }
        return mask;
    }

private:
    static bool closeTo(int w, int h, int refW, int refH)
    {
        return std::abs(w - refW) * 10 <= refW && std::abs(h - refH) * 10 <= refH;
    }
    bool renderChanged(int w, int h)
    {
        if (m_RenderW == 0) {
            m_RenderW = w;
            m_RenderH = h;
            return false;
        }
        if (closeTo(w, h, m_RenderW, m_RenderH)) {
            m_PendRenderTicks = 0;
            return false;
        }
        if (m_PendRenderTicks > 0 && closeTo(w, h, m_PendRenderW, m_PendRenderH)) {
            m_PendRenderTicks++;
        }
        else {
            m_PendRenderW = w;
            m_PendRenderH = h;
            m_PendRenderTicks = 1;
        }
        if (m_PendRenderTicks < kRenderStableTicks) {
            return false;
        }
        m_RenderW = w;
        m_RenderH = h;
        m_PendRenderTicks = 0;
        return true;
    }
    bool linkChanged(Link l)
    {
        if (m_Link == Link::Unknown || m_Link == l) {
            m_Link = l;
            m_PendLinkTicks = 0;
            return false;
        }
        m_PendLinkTicks = m_PendLinkTicks > 0 && m_PendLink == l ? m_PendLinkTicks + 1 : 1;
        m_PendLink = l;
        if (m_PendLinkTicks < kLinkStableTicks) {
            return false;
        }
        m_Link = l;
        m_PendLinkTicks = 0;
        return true;
    }

    char m_Codec[sizeof(State::codec)] = {};
    int m_Hz = 0;
    bool m_Half = false, m_Synth = false;
    bool m_SynthPaused = false;
    int m_EyeW = 0, m_EyeH = 0;
    bool m_Tiles = false;
    int m_RenderW = 0, m_RenderH = 0;
    int m_PendRenderW = 0, m_PendRenderH = 0, m_PendRenderTicks = 0;
    Fovea m_Fovea = Fovea::Unknown;
    Gpu m_Gpu = Gpu::Unknown;
    bool m_EyesDiffer = false;
    Link m_Link = Link::Unknown, m_PendLink = Link::Unknown;
    int m_PendLinkTicks = 0;
};

// ── 不順的原因（T56，T57 改為先確認使用者真的感覺得到不順才歸因）──
// 輸入是最近幾秒的訊號（呼叫端每秒餵一次），不依賴 Qt／OpenXR。分不出來就回 Normal，不猜。
// 先決條件（沒成立一律 Normal）：頭盔換上的新影像低於目標 93%、三類重複格合計超過顯示更新率 15 秒總格數的 2%、
// 最近 10 秒掉幀達到門檻，或補幀因負載暫停。成立之後：
//   - 三類重複格（主機少出／網路／頭盔端）有一類是唯一最大且佔一半以上，就直接用它；
//   - 分不出多數時才看輔助訊號：掉幀→線路、補幀暫停或解碼／合成超時（超過兩個目標格且至少 20 ms）→頭盔、
//     主機供幀低於目標 80% 或主機時間超標（同上，至少 20 ms）→主機；兩類輔助訊號互相矛盾就不報；
//   - 連輔助訊號都沒有，但影像幾乎都收到、換上的少了一成五以上→頭盔；
//   - 主機真的沒出幀（收到的張數低於目標 5%、主機供幀低於 10%）時歸成 HostNoFrames；載入中／暫停／相容性重啟
//     （hostSuppressed／hostStatic）期間不報主機的原因。
// 補包次數與穩定偏高的往返時間在正常場次也很常見，只放進 log，不當證據。
// 目標 fps 用 streamHz（已經除過分頻）；重複格門檻用 panelHz（顯示更新率）換算——自動分頻的 sum 數的是顯示格，
// 半速時 streamHz 只剩一半，不能拿它算總格數。不知道的欄位給 -1。
struct CauseSignals {
    bool valid = false;          // 這一秒的資料夠不夠判斷（遊戲畫面已出現、資料不是舊的）
    bool hostSuppressed = false; // 主機提示期間：載入中、暫停、相容性重啟；不報主機沒出幀／跟不上
    bool hostStatic = false;     // 主機主要送重複幀（暫停或靜態畫面），不是主機跟不上
    int streamHz = 0;            // 目標串流 fps（除過分頻；0＝不知道）
    int panelHz = 0;             // 顯示更新率（重複格 15 秒總格數的基準；0＝同 streamHz）
    int shownFps = -1;           // 頭盔實際換上的新影像 fps（-1＝不知道）
    int receivedFps = -1;        // 收到的張數 fps（-1＝不知道）
    int hostSuppliedFps = -1;    // 主機送來的供幀 fps（-1＝不知道）
    int hostMissedSlots = 0;     // 最近約 15 秒主機沒出的顯示格（HostCadence）
    int networkSlots = 0;        // 最近約 15 秒網路造成的重複格
    int headsetSlots = 0;        // 最近約 15 秒頭盔端（收到但趕不上）的重複格
    int hostMs = -1;             // 主機回報的擷取＋編碼時間（ms；-1＝不知道）
    int dropped10s = 0;          // 最近 10 秒網路掉的幀
    int repaired10s = 0;         // 最近 10 秒補包用上的次數
    int rttMs = -1;              // 往返時間（ms；-1＝不知道）
    int decodeMs = -1;           // 頭盔解碼 p50（ms；-1＝不知道）
    int renderMs = -1;           // 頭盔合成／算圖 p50（ms；-1＝不知道）
    bool synthPaused = false;    // 補幀因頭盔 GPU 負載暫停（§VR-SYNTH-LOADGUARD）
    bool headsetLate = false;    // 這一秒確定是頭盔端趕不上（收到的影格來不及解出／顯示）
};

// 沒有任何遲滯的即時判斷（純函式）。CauseTracker 每秒呼叫它一次。
inline Cause classifyCause(const CauseSignals& s)
{
    if (!s.valid || !(s.streamHz > 0)) {
        return Cause::Normal;
    }
    const int hz = s.streamHz;
    const int panelHz = s.panelHz > 0 ? s.panelHz : hz;
    const double periodMs = 1000.0 / static_cast<double>(hz);

    // 先確認使用者真的感覺得到不順；門檻以目標 fps（streamHz，已除過分頻）與顯示更新率換算
    const bool shownLow = s.shownFps >= 0 && s.shownFps * 100 < hz * 93;
    const int hostSlots = (std::max)(0, s.hostMissedSlots);
    const int networkSlots = (std::max)(0, s.networkSlots);
    const int headsetSlots = (std::max)(0, s.headsetSlots);
    const int dupTotal = hostSlots + networkSlots + headsetSlots;
    // 15 秒＝最近 3 個 5 秒視窗；每個視窗數的是顯示格，半速時仍然是 panelHz 的格數
    const bool dupHeavy = dupTotal * 100 > panelHz * 15 * 2;
    const int dropLimit = (std::max)(3, hz * 10 / 200);
    const bool dropped = s.dropped10s >= dropLimit;
    if (!(shownLow || dupHeavy || dropped || s.synthPaused)) {
        return Cause::Normal;
    }

    const bool hostSuppressed = s.hostSuppressed || s.hostStatic;
    // 收到的張數優先；舊 host 沒有解碼統計時退回頭盔換上的新影像
    const int fps = s.receivedFps >= 0 ? s.receivedFps : (s.hostSuppliedFps >= 0 ? s.hostSuppliedFps : s.shownFps);
    const int hostFps = s.hostSuppliedFps >= 0 ? s.hostSuppliedFps : fps;
    const bool hostNoFrames = fps >= 0 && fps * 100 < hz * 5 && hostFps >= 0 && hostFps * 100 < hz * 10;
    const Cause hostCause = hostNoFrames ? Cause::HostNoFrames : Cause::HostSlow;

    // 重複格有一類是唯一最大且佔一半以上：直接採用，不再看輔助訊號
    const auto uniqueMajor = [dupTotal](int a, int b, int c) {
        return a > 0 && a * 2 >= dupTotal && a > b && a > c;
    };
    if (uniqueMajor(networkSlots, hostSlots, headsetSlots)) {
        return Cause::LinkBad;
    }
    if (uniqueMajor(headsetSlots, hostSlots, networkSlots)) {
        return Cause::HeadsetSlow;
    }
    if (uniqueMajor(hostSlots, networkSlots, headsetSlots) && !hostSuppressed) {
        return hostCause;
    }

    // 分不出多數：輔助訊號分成線路／頭盔／主機三類，只有剛好一類成立才報；互相矛盾就不猜
    const double timeoutMs = (std::max)(2.0 * periodMs, 20.0);
    const bool linkAux = dropped;
    const bool headsetTimeout = (s.decodeMs >= 0 && static_cast<double>(s.decodeMs) > timeoutMs) ||
                                (s.renderMs >= 0 && static_cast<double>(s.renderMs) > timeoutMs) ||
                                s.headsetLate;
    const bool headsetAux = s.synthPaused || headsetTimeout;
    const bool hostLow = hostFps >= 0 && hostFps * 100 < hz * 80;
    const bool hostSlowTime = s.hostMs >= 0 && static_cast<double>(s.hostMs) > timeoutMs;
    const bool hostAux = !hostSuppressed && (hostLow || hostSlowTime);
    const int kinds = (linkAux ? 1 : 0) + (headsetAux ? 1 : 0) + (hostAux ? 1 : 0);
    if (kinds == 0) {
        // 沒有別的線索，但影像幾乎都收到了、換上的卻明顯比收到的少＝頭盔來不及換。頭盔過載時 runtime 會把畫面更新率砍半，
        // 每一格都有新影像、重複格是 0，解碼也正常，只看得出這一點（2026-12-23 真頭盔加顯示晶片負載：收到 72、換上 36）。
        // 主機或網路的重複格多時不算：那是影像擠在一起才到。
        const bool receivedNotShown = shownLow && s.receivedFps * 100 >= hz * 93 && s.shownFps * 100 < s.receivedFps * 85 &&
                                      (hostSlots + networkSlots) * 100 <= panelHz * 15 * 2;
        return receivedNotShown ? Cause::HeadsetSlow : Cause::Normal;
    }
    if (kinds != 1) {
        return Cause::Normal;
    }
    if (linkAux) {
        return Cause::LinkBad;
    }
    if (headsetAux) {
        return Cause::HeadsetSlow;
    }
    return hostCause;
}

// 遲滯：同一個原因要連續成立約 3 秒才顯示；顯示中要恢復（或換成別的原因）也要連續約 5 秒才清掉，
// 避免短暫波動讓面板閃現。換成另一個原因要連續約 3 秒才切換（舊原因確實消失了才切）。
class CauseTracker
{
public:
    static constexpr uint64_t kShowMs = 3000;
    static constexpr uint64_t kClearMs = 5000;

    Cause update(uint64_t nowMs, const CauseSignals& causeSignals)
    {
        const Cause candidate = classifyCause(causeSignals);
        if (candidate == m_Shown) {
            m_HavePending = false;
            return m_Shown;
        }
        if (!m_HavePending || m_Pending != candidate) {
            m_Pending = candidate;
            m_PendingSinceMs = nowMs;
            m_HavePending = true;
        }
        // 從 Normal 出現新原因、或顯示中換成別的原因：連續約 3 秒；恢復成 Normal：連續約 5 秒
        const uint64_t wait = (m_Shown != Cause::Normal && candidate == Cause::Normal) ? kClearMs : kShowMs;
        if (nowMs - m_PendingSinceMs >= wait) {
            m_Shown = candidate;
            m_HavePending = false;
        }
        return m_Shown;
    }

    Cause shown() const { return m_Shown; }
    void reset()
    {
        m_Shown = Cause::Normal;
        m_Pending = Cause::Normal;
        m_PendingSinceMs = 0;
        m_HavePending = false;
    }

private:
    Cause m_Shown = Cause::Normal;
    Cause m_Pending = Cause::Normal;
    uint64_t m_PendingSinceMs = 0;
    bool m_HavePending = false;
};

// ── 顯示時機 ──
// 設定檔的鍵（QSettings 根層；SettingsView.qml 用 QtCore Settings 讀寫同一個鍵，做法同 xrhotkeyhelp），值是字串 auto／on／off
constexpr const char* kPrefKey = "xrstatuspanel";
enum class Mode : int { Auto = 0, Always = 1, Off = 2 };

inline Mode modeFromString(const std::string& v)
{
    return v == "on" ? Mode::Always : v == "off" ? Mode::Off : Mode::Auto;
}
// 設定是開的（xrstatuspanel="on"，或預設 auto 時使用者開了「顯示效能資訊」）就一直顯示；明確選 off 才關
inline Mode resolveMode(const std::string& panelPref, bool perfOverlayPref)
{
    const Mode m = modeFromString(panelPref);
    if (m == Mode::Off) {
        return Mode::Off;
    }
    if (m == Mode::Always || perfOverlayPref) {
        return Mode::Always;
    }
    return Mode::Auto;
}
inline const char* modeName(Mode m)
{
    return m == Mode::Always ? "on" : m == Mode::Off ? "off" : "auto";
}

// XrContext 端暫時不能把面板圖層疊進畫面的原因（診斷 log 用）
enum class BlockReason : uint8_t {
    None = 0,
    NoSwapchain,
    NotRendering,
    NotVisible,
    IntroRunning,
    KeyboardOpen,
};
inline const char* blockReasonName(BlockReason b)
{
    switch (b) {
    case BlockReason::None: return "none";
    case BlockReason::NoSwapchain: return "no-swapchain";
    case BlockReason::NotRendering: return "not-rendering";
    case BlockReason::NotVisible: return "session-not-visible";
    case BlockReason::IntroRunning: return "intro-running";
    case BlockReason::KeyboardOpen: return "keyboard-open";
    }
    return "?";
}

// Visibility 端顯示或隱藏的原因（診斷 log 用）
enum class HideReason : uint8_t {
    Shown = 0,
    ModeOff,
    AutoWaitingGame,
    AutoExpired,
    ManualHidden,
    Blocked,
};
inline const char* hideReasonName(HideReason r)
{
    switch (r) {
    case HideReason::Shown: return "visible";
    case HideReason::ModeOff: return "mode-off";
    case HideReason::AutoWaitingGame: return "waiting-game";
    case HideReason::AutoExpired: return "auto-expired";
    case HideReason::ManualHidden: return "manual-hidden";
    case HideReason::Blocked: return "blocked";
    }
    return "?";
}

// 規則：
//   - 自動：第一張真正的遊戲畫面之後顯示 10 秒、狀態改變時 6 秒。秒數只在「真的看得到」的時候扣：改變發生在過場、
//     虛擬鍵盤或系統畫面蓋著的時候，等看得到了才開始算，不會白白過掉；
//   - 一律顯示：除非用按鍵收起來；關閉：只有用按鍵叫出來才顯示；
//   - 按鍵：現在看得到 → 收起來（這一場之後的改變也不再跳出來）；看不到 → 一直顯示。只管這一場；
//   - blocked（session 不是 FOCUSED、過場還在播、虛擬鍵盤開著）時一律不顯示。
// 改變的標記（琥珀色）也是沒有東西擋著才扣秒；面板只是沒在顯示時照時鐘扣，之後叫出來不會看到很久以前的標記
class Visibility
{
public:
    static constexpr int kIntroMs = 10000;
    static constexpr int kChangeMs = 6000;
    static constexpr int kAlertMs = 8000;            // 不順的原因剛出現
    static constexpr int kAlertCooldownMs = 60000;   // 同一段時間內不為原因再彈一次

    explicit Visibility(Mode mode = Mode::Auto) : m_Mode(mode) {}

    // dtMs＝距離上一次呼叫；changed＝這一次改變了的列；alert＝目前有不順的原因（剛出現時彈出一次）。回傳這一刻要不要顯示
    bool tick(int dtMs, bool gameShown, bool blocked, uint32_t changed, bool alert = false)
    {
        if (!blocked && m_GameShown) {
            const int dt = (std::max)(0, dtMs);
            m_AutoLeftMs = (std::max)(0, m_AutoLeftMs - dt);
            for (int& left : m_MarkLeftMs) {
                left = (std::max)(0, left - dt);
            }
        }
        if (gameShown && !m_GameShown) {
            m_GameShown = true;
            m_AutoLeftMs = (std::max)(m_AutoLeftMs, kIntroMs);
        }
        for (int r = 0; r < kRowCount; r++) {
            if (changed & (1u << r)) {
                m_MarkLeftMs[r] = kChangeMs;
                m_AutoLeftMs = (std::max)(m_AutoLeftMs, kChangeMs);
            }
        }
        // 原因剛出現時彈出一次，之後照平常的時間收起：有些遊戲本來就跑不到更新率，原因會一直成立，不可以整場蓋在畫面上。
        // 60 秒內不為原因重複彈出（在門檻邊緣反覆出現時不會一直閃）；面板開著時那一列照樣看得到
        if (!blocked) {
            m_AlertCooldownMs = (std::max)(0, m_AlertCooldownMs - (std::max)(0, dtMs));
            if (alert && !m_Alert && m_AlertCooldownMs == 0) {
                m_AutoLeftMs = (std::max)(m_AutoLeftMs, kAlertMs);
                m_AlertCooldownMs = kAlertCooldownMs;
            }
            m_Alert = alert;
        }
        m_WantVisible = m_Manual >= 0 ? m_Manual == 1
                                        : (m_Mode == Mode::Always || (m_Mode == Mode::Auto && m_GameShown && m_AutoLeftMs > 0));
        m_Visible = m_WantVisible && !blocked;
        return m_Visible;
    }

    // 按鍵切換；回傳切換後是不是「一直顯示」
    bool toggle()
    {
        m_Manual = m_Visible ? 0 : 1;
        return m_Manual == 1;
    }

    uint32_t marks() const
    {
        uint32_t m = 0;
        for (int r = 0; r < kRowCount; r++) {
            m |= m_MarkLeftMs[r] > 0 ? 1u << r : 0u;
        }
        return m;
    }
    bool visible() const { return m_Visible; }
    // 不含 blocked：呼叫端用來先畫好並上傳貼圖，避免暫時解除阻擋後還要等下一秒才出現
    bool wantVisible() const { return m_WantVisible; }
    HideReason hideReason() const
    {
        if (m_Visible) {
            return HideReason::Shown;
        }
        if (m_Manual == 0) {
            return HideReason::ManualHidden;
        }
        if (m_Manual != 1) {
            if (m_Mode == Mode::Off) {
                return HideReason::ModeOff;
            }
            if (m_Mode == Mode::Auto) {
                if (!m_GameShown) {
                    return HideReason::AutoWaitingGame;
                }
                if (m_AutoLeftMs <= 0) {
                    return HideReason::AutoExpired;
                }
            }
        }
        return HideReason::Blocked;
    }
    bool gameShown() const { return m_GameShown; }
    int manual() const { return m_Manual; }
    Mode mode() const { return m_Mode; }

private:
    Mode m_Mode;
    int m_Manual = -1;  // -1＝這一場沒按過、0＝收起來、1＝一直顯示
    bool m_GameShown = false;
    int m_AutoLeftMs = 0;
    int m_AlertCooldownMs = 0;
    bool m_Alert = false;
    int m_MarkLeftMs[kRowCount] = {};
    bool m_WantVisible = false;
    bool m_Visible = false;
};

// ── 控制器組合：同一手按住選單鍵＋按下搖桿 1 秒 ──
// 同手的扳機、握把按著時不算（選單＋扳機＝系統鍵、選單＋握把＝虛擬鍵盤），另一手的選單或搖桿按著時也不算
//（兩支搖桿＝方向盤模式、兩支選單＝Xbox 手把模式）
constexpr uint64_t kToggleHoldNs = 1000000000ull;

inline bool toggleHeld(uint32_t hand, uint32_t otherHand)
{
    constexpr uint32_t need = VIPLE_VR_BTN_MENU | VIPLE_VR_BTN_THUMBSTICK;
    return (hand & need) == need && (hand & (VIPLE_VR_BTN_TRIGGER | VIPLE_VR_BTN_GRIP)) == 0 && (otherHand & need) == 0;
}

// 按住滿 holdNs 觸發一次，放開才能再觸發
struct HoldOnce {
    uint64_t startNs = 0;
    bool fired = false;
    bool step(bool held, uint64_t nowNs, uint64_t holdNs = kToggleHoldNs)
    {
        if (!held) {
            startNs = 0;
            fired = false;
            return false;
        }
        if (startNs == 0) {
            startNs = nowNs;
        }
        if (!fired && nowNs - startNs >= holdNs) {
            fired = true;
            return true;
        }
        return false;
    }
};

// ── 每秒資料的快照 ──
// XR frame thread 與解碼執行緒在各自既有的「每秒一次」裡發布，主執行緒讀。frame thread 那一邊用 try_lock：
// 搶不到就跳過這一秒，不在挑影像到 xrEndFrame 之間等任何人
class Live
{
public:
    struct Xr {
        bool valid = false;
        float panelHz = 0.0f;
        int div = 1;             // 串流每幾個顯示格一張（主機實際套用的）
        bool synth = false;
        bool synthPaused = false;
        uint32_t latencyUs = 0;  // 動作到顯示的中位數；0＝這一秒沒有樣本
        // §VR-HUD T56：判斷不順原因用的訊號（-1＝這一秒不知道）
        int decodeMs = -1;        // 解碼 p50
        int renderMs = -1;        // 合成／算圖 p50
        int hostSlots15s = 0;     // 最近 15 秒主機沒出的格（HostCadence）
        int networkSlots15s = 0;  // 最近 15 秒網路造成的重複格
        int headsetSlots15s = 0;  // 最近 15 秒頭盔端造成的重複格
        bool slotsValid = false;  // 上面三個格數有足夠的歷史視窗
    };
    struct Decoder {
        bool valid = false;
        double recvMbps = 0.0;
        uint32_t dropped10s = 0;
        // §VR-HUD T56
        double receivedFps = -1.0;     // 收到的張數 fps（-1＝不知道）
        double hostLatencyMs = -1.0;   // 主機回報的擷取＋編碼時間（-1＝不知道）
        double hostRepeatRatio = -1.0; // 主機重複幀佔收到的比例（-1＝不知道）
    };

    void reset()
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        m_Xr = Xr();
        m_XrMs = 0;
        m_Mbps = 0.0;
        m_ReceivedFps = -1.0;
        m_HostLatencyMs = -1.0;
        m_HostRepeatRatio = -1.0;
        m_DecMs = 0;
        for (Drop& d : m_Drops) {
            d = Drop();
        }
        m_DropAt = 0;
        m_Stalls.store(0, std::memory_order_relaxed);
    }
    void publishXr(const Xr& x, uint64_t nowMs)
    {
        std::unique_lock<std::mutex> lk(m_Mutex, std::try_to_lock);
        if (lk.owns_lock()) {
            m_Xr = x;
            m_Xr.valid = true;
            m_XrMs = nowMs;
        }
    }
    void publishDecoder(double recvMbps, uint32_t dropped, uint64_t nowMs, double hostLatencyMs = -1.0,
                        double receivedFps = -1.0, double hostRepeatRatio = -1.0)
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        m_Mbps = recvMbps;
        m_HostLatencyMs = hostLatencyMs;
        m_ReceivedFps = receivedFps;
        m_HostRepeatRatio = hostRepeatRatio;
        m_DecMs = nowMs;
        m_Drops[m_DropAt].ms = nowMs;
        m_Drops[m_DropAt].n = dropped;
        m_DropAt = (m_DropAt + 1) % kDrops;
    }
    void noteDecoderStall() { m_Stalls.fetch_add(1, std::memory_order_relaxed); }
    int decoderStalls() const { return m_Stalls.load(std::memory_order_relaxed); }

    // 超過這麼久沒更新：XR 那份當作不知道；解碼那份代表沒有收到影像，實收就是 0
    static constexpr uint64_t kStaleMs = 3500;
    static constexpr uint64_t kDecodeFreshMs = 2000;
    void read(uint64_t nowMs, Xr* x, Decoder* d) const
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        *x = m_Xr;
        x->valid = m_Xr.valid && nowMs - m_XrMs <= kStaleMs;
        *d = Decoder();
        if (m_DecMs != 0) {
            const bool fresh = nowMs - m_DecMs <= kStaleMs;
            d->valid = true;
            d->recvMbps = fresh ? m_Mbps : 0.0;
            // 主機停止出幀時 submitDecodeUnit 不會再被呼叫，統計也就停在上一秒：超過一段時間沒更新就是 0 張
            d->receivedFps = m_ReceivedFps >= 0.0 ? (nowMs - m_DecMs <= kDecodeFreshMs ? m_ReceivedFps : 0.0) : -1.0;
            d->hostLatencyMs = fresh ? m_HostLatencyMs : -1.0;
            d->hostRepeatRatio = fresh ? m_HostRepeatRatio : -1.0;
            for (const Drop& e : m_Drops) {
                if (e.ms != 0 && nowMs - e.ms <= 10000) {
                    d->dropped10s += e.n;
                }
            }
        }
    }

    static uint64_t steadyMs()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch()).count());
    }

private:
    struct Drop {
        uint64_t ms = 0;
        uint32_t n = 0;
    };
    static constexpr size_t kDrops = 12;  // 每秒一筆，留 10 秒以上
    mutable std::mutex m_Mutex;
    Xr m_Xr;
    uint64_t m_XrMs = 0;
    double m_Mbps = 0.0;
    double m_ReceivedFps = -1.0;
    double m_HostLatencyMs = -1.0;
    double m_HostRepeatRatio = -1.0;
    uint64_t m_DecMs = 0;
    Drop m_Drops[kDrops];
    size_t m_DropAt = 0;
    std::atomic<int> m_Stalls{0};
};
inline Live& live()
{
    static Live s_Live;
    return s_Live;
}

// PCVR 的 XrContext 在跑（Session 設）：效能資訊的快捷鍵（Ctrl+Alt+Shift+S、Back+LB+RB+X）改成切這個面板
inline std::atomic<bool> g_PanelActive{false};

// ── log ──（英文、固定格式；內容和面板相同，對 log 用）
inline const char* linkName(Link l)
{
    switch (l) {
    case Link::Hotspot: return "hotspot";
    case Link::Wifi: return "wifi";
    case Link::Wired: return "wired";
    case Link::TailscaleDirect: return "tailscale-direct";
    case Link::TailscaleRelay: return "tailscale-relay";
    case Link::Vpn: return "vpn";
    default: return "?";
    }
}
inline const char* causeName(Cause c)
{
    switch (c) {
    case Cause::Normal: return "normal";
    case Cause::HostNoFrames: return "host-no-frames";
    case Cause::HostSlow: return "host-slow";
    case Cause::LinkBad: return "link-bad";
    case Cause::HeadsetSlow: return "headset-slow";
    }
    return "?";
}
inline std::string logFields(const State& s)
{
    static const char* const kFovea[] = {"?", "off", "on", "not-active"};
    static const char* const kGpu[] = {"?", "one", "two", "changed-to-one"};
    static const char* const kMode[] = {"auto", "on", "off"};
    const auto num = [](int v, bool known) { return known ? std::to_string(v) : std::string("?"); };
    const auto size = [](int w, int h) { return w > 0 ? std::to_string(w) + "x" + std::to_string(h) : std::string("?"); };
    std::string o = "video=";
    o += s.codec[0] ? s.codec : "?";
    o += " fps=" + num(s.shownFps, s.shownFps >= 0) + "/" + num(s.streamHz, s.streamHz > 0);
    o += std::string(" half=") + (s.halfRate ? "1" : "0") + " synth=" + (s.synth ? "1" : "0");
    o += s.synthPaused ? "(paused: headset load)" : "";
    o += " | eye=" + size(s.eyeW, s.eyeH) + (s.tiles ? "(x2 tiles)" : "") + " render=" + size(s.renderW, s.renderH);
    o += s.renderW > 0 ? (s.renderMeasured ? "(measured)" : "(suggested)") : "";
    o += std::string(" | fovea=") + kFovea[static_cast<int>(s.fovea)];
    if (s.fovea == Fovea::NotActive) {
        o += " reason=" + std::to_string(s.foveaReason);
    }
    o += std::string(" | gpu=") + kGpu[static_cast<int>(s.gpu)] + " setting=" + kMode[static_cast<int>(s.gpuMode)];
    if (s.gpu == Gpu::One || s.gpu == Gpu::Stopped) {
        o += " reason=" + num(s.gpuReason, s.gpuReason != kReasonNone);
    }
    if (s.gpu == Gpu::Two) {
        char split[24] = "?";
        if (s.splitPermille >= 0) {
            std::snprintf(split, sizeof(split), "%d.%d%%", s.splitPermille / 10, s.splitPermille % 10);
        }
        o += std::string(" split=") + split + (s.eyesDiffer ? " EYES-DIFFER" : "");
    }
    o += " | recv=" + num(s.recvMbps, s.recvMbps >= 0) + " target=" + num(s.targetMbps, s.targetMbps > 0) +
         " Mbps latency=" + num(s.latencyMs, s.latencyMs >= 0) + " ms link=" + linkName(s.link);
    o += s.link == Link::Hotspot && s.hotspotBand > 0 ? "-" + std::to_string(s.hotspotBand) + "GHz" : "";
    o += " dropped10s=" + std::to_string(s.dropped10s) + " decoderStalls=" + std::to_string(s.decoderStalls);
    if (s.stale) {
        o += " stale=1";
    }
    return o;
}

// ── 把面板投影到一隻眼的影像（.shot 的合成圖；驗「在哪裡、多大、擋到什麼」用）──
// eyeFov＝這隻眼的視角 tan（左、右、上、下；左與下通常是負的）、eyePos／eyeQuat＝眼睛相對頭的姿態（quat x,y,z,w）、
// w×h＝影像像素。out＝面板四個角（左上、右上、右下、左下）在影像上的像素位置。面板在眼睛後面回 false。
// 不含合成器的重投影與鏡片變形
inline bool projectPanel(const float eyeFov[4], const float eyePos[3], const float eyeQuat[4], int w, int h, float out[4][2])
{
    const float spanX = eyeFov[1] - eyeFov[0];
    const float spanY = eyeFov[2] - eyeFov[3];
    if (!(spanX > 0.0f) || !(spanY > 0.0f) || w <= 0 || h <= 0) {
        return false;
    }
    static const float kSign[4][2] = {{-0.5f, 0.5f}, {0.5f, 0.5f}, {0.5f, -0.5f}, {-0.5f, -0.5f}};
    const float qx = -eyeQuat[0], qy = -eyeQuat[1], qz = -eyeQuat[2], qw = eyeQuat[3];  // 反旋轉＝共軛四元數
    for (int i = 0; i < 4; i++) {
        const float vx = kPosX + kSign[i][0] * kWidthM - eyePos[0];
        const float vy = kPosY + kSign[i][1] * kHeightM - eyePos[1];
        const float vz = kPosZ - eyePos[2];
        const float tx = 2.0f * (qy * vz - qz * vy);
        const float ty = 2.0f * (qz * vx - qx * vz);
        const float tz = 2.0f * (qx * vy - qy * vx);
        const float x = vx + qw * tx + (qy * tz - qz * ty);
        const float y = vy + qw * ty + (qz * tx - qx * tz);
        const float z = vz + qw * tz + (qx * ty - qy * tx);
        if (!(z < -0.01f)) {
            return false;
        }
        out[i][0] = (x / -z - eyeFov[0]) / spanX * static_cast<float>(w);
        out[i][1] = (eyeFov[2] - y / -z) / spanY * static_cast<float>(h);
    }
    return true;
}

}  // namespace xrstatus
