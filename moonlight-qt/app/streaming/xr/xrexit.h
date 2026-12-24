// VipleStream 2.0 §XR-EXIT-PREP（2026-12-24）— 結束 VR 場次前先送空畫面的判斷（純邏輯）。
//
// 背景：頭盔上結束 VR 場次後，runtime（SteamVR 2.19.5）偶爾會在切換 Scene／Instance 後幾秒於合成器的
// InitCVPOpticalFlow 卡住、被看門狗中止；多數場次走同一步都正常，根因在 runtime。我們只能試著讓收尾溫和一點，
// 並留下可比較的紀錄：在呼叫 xrRequestExitSession 之前，先送幾個 layerCount＝0 的 xrEndFrame，再在有上限的
// 時間內確認 GPU 佇列做完，才要求 runtime 結束 session。
//
// 這個檔只做「要不要做、做幾次、總共最多等多久、GPU 閒置最多等多久」的判斷；實際送幀與等待在 XrContext。
// header-only，只用標準函式庫（不依賴 Qt／OpenXR／SDL），單元測試直接編這個檔。
//
// 硬規則：
//   - 全部動作在 kTotalBudgetUs（150 ms）內；判斷只用 elapsedUs，不讀時鐘。
//   - runtime 已經要求停止、session 已經結束／遺失、強制關閉（看門狗、停止逾時、GPU 卡住、測試注入）、
//     交還頭盔介面（handback）、Quest／Android（收尾走的是全視野黑 quad，不是 0 個 layer）都跳過。
//   - session 在 SYNCHRONIZED（頭盔拿下、runtime 暫停合成）時 xrWaitFrame 可以合法等很久，也不送空幀，
//     直接走原本的 xrRequestExitSession。
//   - 已經在送空畫面（setBlank，介面結束前先清空）也不重送。
//   - GPU 閒置等待另有較短的 kGpuIdleWaitUs 上限，實際等待取「剩餘總預算」與它的較小值；逾時就繼續原本
//     的結束流程，不再等，不能讓離開變卡或卡死。

#pragma once

#include <algorithm>
#include <cstdint>

namespace xrexit {

constexpr uint32_t kMaxEmptyFrames = 3;       // 正常情況最多送幾個空的 xrEndFrame
constexpr uint64_t kTotalBudgetUs = 150000;   // 從第一個空幀前算起，整個前置收尾的硬上限（150 ms）
constexpr uint64_t kGpuIdleWaitUs = 30000;    // 「確認 GPU 閒置」的 fence 最多等多久（30 ms）
constexpr uint64_t kFrameReserveUs = 2000;    // 決定再送一幀時留給呼叫與收尾的餘裕（2 ms）

enum class SkipReason : uint8_t {
    None = 0,
    Disabled,             // 這個平台／設定沒有啟用
    EmptyLayersDisallowed,  // 平台用黑 quad 收尾（Android／Quest）
    Forced,               // 強制關閉：看門狗、停止逾時、GPU 卡住、測試注入
    HandingBack,          // 正在把頭盔交給 VR 介面，讓 runtime 自己收
    Lost,                 // session 遺失或 GPU 已卡住
    RuntimeStopping,      // runtime 已經在 STOPPING／EXITING／IDLE／LOSS_PENDING
    NoSession,            // session 還沒 begin 或已經 xrEndSession
    AlreadyBlank,         // 這一場已經在送 layerCount＝0（setBlank）
    Paused,               // session 在 SYNCHRONIZED（頭盔拿下／待機），xrWaitFrame 可能合法等很久
};

inline const char* skipName(SkipReason r)
{
    switch (r) {
    case SkipReason::None: return "none";
    case SkipReason::Disabled: return "disabled";
    case SkipReason::EmptyLayersDisallowed: return "emptyLayersDisallowed";
    case SkipReason::Forced: return "forced";
    case SkipReason::HandingBack: return "handingBack";
    case SkipReason::Lost: return "lost";
    case SkipReason::RuntimeStopping: return "runtimeStopping";
    case SkipReason::NoSession: return "noSession";
    case SkipReason::AlreadyBlank: return "alreadyBlank";
    case SkipReason::Paused: return "paused";
    }
    return "?";
}

struct Input {
    bool enabled = true;
    bool sessionBegun = false;      // xrBeginSession 成功、尚未 xrEndSession
    bool lost = false;              // m_Lost／GPU wedged／LOSS_PENDING
    bool runtimeStopping = false;   // 狀態已在 STOPPING／EXITING／IDLE／READY／LOSS_PENDING，或測試的 m_SimExit
    bool forced = false;            // 強制關閉：watchdog、停止逾時、GPU 卡住、測試注入
    bool handingBack = false;       // 正在把頭盔交給 VR 介面
    bool alreadyBlank = false;      // 這一場已經在送 layerCount＝0（setBlank）
    bool emptyLayersAllowed = true; // false＝平台用黑 quad 收尾（Android／Quest）
    bool sessionPaused = false;     // 狀態是 SYNCHRONIZED（頭盔拿下／待機），xrWaitFrame 可能合法等很久
};

struct Plan {
    bool enabled = false;
    SkipReason skip = SkipReason::Disabled;
    uint32_t frames = 0;            // 最多送幾個空的 xrEndFrame（0＝不送）
    uint64_t budgetUs = 0;          // 總時間上限（<= kTotalBudgetUs）；從開始前置收尾起算
    uint64_t gpuIdleWaitUs = 0;     // GPU 閒置 fence 的上限
};

inline Plan decide(const Input& in)
{
    Plan p;
    if (!in.enabled) {
        p.skip = SkipReason::Disabled;
        return p;
    }
    if (!in.emptyLayersAllowed) {
        p.skip = SkipReason::EmptyLayersDisallowed;
        return p;
    }
    if (in.forced) {
        p.skip = SkipReason::Forced;
        return p;
    }
    if (in.handingBack) {
        p.skip = SkipReason::HandingBack;
        return p;
    }
    if (in.lost) {
        p.skip = SkipReason::Lost;
        return p;
    }
    if (in.runtimeStopping) {
        p.skip = SkipReason::RuntimeStopping;
        return p;
    }
    if (in.sessionPaused) {
        p.skip = SkipReason::Paused;
        return p;
    }
    if (!in.sessionBegun) {
        p.skip = SkipReason::NoSession;
        return p;
    }
    if (in.alreadyBlank) {
        p.skip = SkipReason::AlreadyBlank;
        return p;
    }
    p.enabled = true;
    p.skip = SkipReason::None;
    p.frames = kMaxEmptyFrames;
    p.budgetUs = kTotalBudgetUs;
    p.gpuIdleWaitUs = (std::min)(kGpuIdleWaitUs, kTotalBudgetUs);
    return p;
}

struct Progress {
    uint64_t elapsedUs = 0;        // 前置收尾開始後經過多久
    uint32_t sent = 0;             // 已成功送出的空 xrEndFrame 數
    uint32_t framePeriodUs = 0;    // 已知的顯示週期（µs；0＝還不知道，用已送幀的平均估）
    bool stopped = false;          // 期間看到 runtime 停止／session 遺失／被強制停止
};

// 還要再送下一幀嗎？總預算要保留 GPU 閒置等待與下一幀的時間；未知週期時，送過至少一幀就用平均間隔估。
inline bool shouldSendAnother(const Plan& p, const Progress& pr)
{
    if (!p.enabled || pr.stopped || p.frames == 0) {
        return false;
    }
    if (pr.sent >= p.frames) {
        return false;
    }
    if (pr.elapsedUs >= p.budgetUs) {
        return false;
    }
    if (p.budgetUs - pr.elapsedUs <= p.gpuIdleWaitUs + kFrameReserveUs) {
        return false;
    }
    uint64_t periodUs = pr.framePeriodUs;
    if (periodUs == 0 && pr.sent > 0) {
        periodUs = pr.elapsedUs / pr.sent;
    }
    if (periodUs > 0 &&
        pr.elapsedUs + periodUs + p.gpuIdleWaitUs + kFrameReserveUs > p.budgetUs) {
        return false;
    }
    return true;
}

// 已經送出空幀之後，GPU 閒置 fence 最多還能等多久；不吃掉總預算。
inline uint64_t gpuIdleWaitLeftUs(const Plan& p, uint64_t elapsedUs)
{
    if (!p.enabled || elapsedUs >= p.budgetUs) {
        return 0;
    }
    return (std::min)(p.gpuIdleWaitUs, p.budgetUs - elapsedUs);
}

// §XR-EXIT-ORDER：影像 render thread 與顯示卡探測的收尾決策（2026-12-24）。
// 先有期限地停 render thread（不等顯示卡、不釋放），再依顯示卡探測結果決定：正常釋放、跳過會無限等的
// GPU 步驟（gpuWedged 洩漏 Vulkan），或 render thread 停不下來時整個留著不碰。純邏輯，測試在 tests/xr_exit。
enum class VideoTeardown : uint8_t {
    None = 0,
    ReleaseNormal = 1,
    ReleaseWedged = 2,
    LeakDetached = 3,
};

struct TeardownInput {
    bool renderThreadStopped = true;  // 有期限的停止是否完成
    bool videoPresent = false;
    bool gpuWedgedBefore = false;     // 進來前已經標過 GPU 卡住
    bool canProbeQueue = false;       // 有 device／queue 與 Vulkan fence 函式
    int queueProbeResult = 0;         // probeQueueIdle()：0 沒測、1 閒置、2 逾時、3 失敗
};

struct TeardownPlan {
    VideoTeardown video = VideoTeardown::None;
    bool markGpuWedged = false;       // 這次收尾要標記 GPU 卡住
    bool runProbeBefore = false;      // 停完 render thread 後先探一次 queue
    bool runProbeAfter = false;       // 正常釋放影像後再探一次 queue
    bool abandonRuntime = false;      // render thread 還活著：不碰 runtime、不釋放 m_Video
};

// 停完 render thread、還沒探測前：要不要跑第一次探測。
inline bool probeBeforeRelease(const TeardownInput& in)
{
    return in.renderThreadStopped && !in.gpuWedgedBefore && in.canProbeQueue;
}

// 已知第一次探測結果後，決定 XrVideo 要怎麼收、要不要再探一次、要不要標 GPU 卡住。
inline TeardownPlan decideTeardown(const TeardownInput& in)
{
    TeardownPlan p;
    if (!in.renderThreadStopped) {
        p.video = VideoTeardown::LeakDetached;
        p.markGpuWedged = true;
        p.abandonRuntime = true;
        return p;
    }
    if (in.gpuWedgedBefore) {
        p.video = in.videoPresent ? VideoTeardown::ReleaseWedged : VideoTeardown::None;
        return p;
    }
    const bool probeFailed = in.canProbeQueue && (in.queueProbeResult == 2 || in.queueProbeResult == 3);
    if (probeFailed) {
        p.video = in.videoPresent ? VideoTeardown::ReleaseWedged : VideoTeardown::None;
        p.markGpuWedged = true;
        return p;
    }
    // 佇列已閒置（或這個裝置沒有可探測的 queue）：正常釋放；有影像時釋放後再確認一次。
    p.video = in.videoPresent ? VideoTeardown::ReleaseNormal : VideoTeardown::None;
    p.runProbeAfter = in.videoPresent && in.canProbeQueue;
    return p;
}

// 正常釋放之後的第二次探測是否代表 GPU 卡住。
inline bool postReleaseProbeWedged(bool canProbeQueue, int probeResult)
{
    return canProbeQueue && (probeResult == 2 || probeResult == 3);
}

// §XR-OWNER：XrContext 擁有者在 bringUp()／shutdown() 之後的處置（2026-12-24）。
// frameThreadDetached() 為真時，放生的 frame thread 或影像 render thread 回來還會碰 XrContext
// （與它持有的 XrVideo），擁有者不可 delete，也不可再開下一場 XR（runtime／GPU 已經卡住），
// 只能把物件留著並清楚結束行程。純邏輯，不依賴 OpenXR／Qt／SDL，測試在 tests/xr_exit。
enum class OwnerAction : uint8_t {
    LeaveAlone = 0,    // 不擁有（共用別人的 XrContext）：不刪、不判斷重用
    ShutdownFirst = 1, // bringUp 成功但還沒呼叫 shutdown()：先收尾再決定
    Delete = 2,        // 執行緒都已停：可以 delete，之後可再開下一場
    KeepLeaked = 3,    // 有執行緒被放生：不可 delete、不可重用，只能洩漏
};

struct OwnerInput {
    bool ownsContext = true;       // false＝共用別人的 XrContext（例如 VR 介面裡的影片播放器）
    bool bringUpSucceeded = true;  // false＝bringUp() 失敗（影像 render thread 可能已起跑後才失敗）
    bool shutdownDone = true;      // shutdown() 已呼叫（bringUp() 失敗時內部 destroyAll() 已做完）
    bool threadDetached = false;   // XrContext::frameThreadDetached()
};

struct OwnerPlan {
    OwnerAction action = OwnerAction::LeaveAlone;
    bool deleteContext = false;  // 可以 delete
    bool keepLeaked = false;     // 不可以 delete；留著（洩漏）
    bool allowNewXr = false;     // 這個行程還能再開下一場 XR
    bool reportUser = false;     // 要讓使用者清楚知道（log 與提示／結束行程）
};

inline OwnerPlan planOwner(const OwnerInput& in)
{
    OwnerPlan p;
    if (!in.ownsContext) {
        p.action = OwnerAction::LeaveAlone;
        p.allowNewXr = true;  // 由真正擁有者決定
        return p;
    }
    if (in.threadDetached) {
        p.action = OwnerAction::KeepLeaked;
        p.keepLeaked = true;
        p.allowNewXr = false;
        p.reportUser = true;
        return p;
    }
    if (in.bringUpSucceeded && !in.shutdownDone) {
        p.action = OwnerAction::ShutdownFirst;
        p.allowNewXr = false;
        return p;
    }
    p.action = OwnerAction::Delete;
    p.deleteContext = true;
    p.allowNewXr = true;
    return p;
}

}  // namespace xrexit
