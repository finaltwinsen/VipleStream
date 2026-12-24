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

}  // namespace xrexit
