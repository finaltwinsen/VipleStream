// VipleStream §FRUC-VK-QUEUE：Vulkan 補幀在 FIFO 下送出佇列墊高時少送一張補幀（純邏輯）。
// 不依賴 Qt／SDL／Vulkan；單元測試在 moonlight-qt/tests/fruc_vk_queue_pace。
// (std::min)／(std::max) 的括號是為了避開 windows.h 的巨集。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace PresentQueuePace {

enum class PresentMode {
    Fifo,
    FifoRelaxed,
    Mailbox,
    Immediate,
    Other,
};

struct Conditions {
    bool interpolating = false;  // 這一張真的要補幀，且補幀資源齊了
    PresentMode presentMode = PresentMode::Fifo;
    bool vrr = false;            // 可變更新率：螢幕自己配合送出節奏，不套用
    double displayHz = 0.0;      // 0＝不知道
    double sourceFps = 0.0;      // 主機實際送出的來源張數／秒
    int presentsPerSourceFrame = 2;  // 正常節奏下每張來源畫面送出幾張（2 或 3）
};

// 只有 FIFO 類（含 FIFO_RELAXED）且螢幕跟得上送出張數時才套用。兩邊相等（120 Hz 配 60 張補成 120）最需要：墊高後進出一樣快，
// 自己退不回來，少送一張就永久少一格。螢幕跟不上時佇列本來就會滿，少送一張馬上又滿，只是白白少一張畫面。
// 留 1%：查到的更新率常是整數（119.88 回 119 或 120）。
inline bool applies(const Conditions& c)
{
    if (!c.interpolating || c.vrr) {
        return false;
    }
    if (c.presentMode != PresentMode::Fifo && c.presentMode != PresentMode::FifoRelaxed) {
        return false;
    }
    if (!(c.displayHz > 0.0) || !(c.displayHz < 2000.0)) {
        return false;
    }
    if (!(c.sourceFps > 0.0) || !(c.sourceFps < 2000.0)) {
        return false;
    }
    if (c.presentsPerSourceFrame < 2) {
        return false;
    }
    const double out = c.sourceFps * static_cast<double>(c.presentsPerSourceFrame);
    return c.displayHz >= out * 0.99;
}

// 沒有 VK_KHR_present_wait 時，用這張所有 acquire 被擋的總時間推估送出佇列深度：
// FIFO 滿了以後 acquire 要等前面的畫面亮完、緩衝區還回來，換算成幾個更新週期就是前面大約排了幾張。
// 回傳 -1＝不知道（更新率不明）；其餘夾在 0..maxQueued。
inline int estimateQueuedFromAcquire(uint64_t waitedUs, double displayHz, int maxQueued)
{
    if (!(displayHz > 0.0) || !(displayHz < 2000.0)) {
        return -1;
    }
    if (maxQueued < 1) {
        maxQueued = 1;
    }
    if (waitedUs == 0) {
        return 0;
    }
    const double refreshUs = 1000000.0 / displayHz;
    const double refreshes = static_cast<double>(waitedUs) / refreshUs;
    // 偶爾晚不到四分之一格是排程抖動，不算排隊；滿佇列時一個 acquire 約等一格、兩個 calls 合計更多。
    int queued = static_cast<int>(std::ceil(refreshes - 0.25));
    if (queued < 0) {
        queued = 0;
    }
    if (queued > maxQueued) {
        queued = maxQueued;
    }
    return queued;
}

// 每 kWindow 張來源畫面看一次「已送出、還沒亮」的最小值；只有整段都高於門檻才算持續墊高。
// 門檻從 2 開始，視窗合成（桌面合成多排一格）可能讓平常值就是 2：少送之後高度馬上又回來、
// 或根本沒降，代表那不是墊高；連續兩次就把門檻加一，加到 4（通常交換鏈只有 4～5 張，達不到）等於停用。
// 很久沒少送就把門檻降回去重新學。一秒內最多少送 kMaxSkipsPerSec 張。
class Guard {
public:
    static constexpr int kWindow = 30;
    static constexpr int kFirstThreshold = 2;
    static constexpr int kMaxThreshold = 4;
    static constexpr int kMaxQueued = 8;
    static constexpr int kMaxSkipsPerSec = 2;
    static constexpr double kReboundMs = 3000.0;
    static constexpr double kRelaxMs = 300000.0;
    static constexpr double kSkipWindowMs = 1000.0;

    // 換尺寸、換螢幕、最小化還原、補幀重新開始：平常值可能不同，整個重新學。
    void reset()
    {
        clearWindow();
        m_Threshold = kFirstThreshold;
        m_Rebounds = 0;
        m_HasTrigger = false;
        m_Fell = false;
        m_LastMin = -1;
        m_SkipTimeCount = 0;
    }

    // 這張沒有照正常的補幀流程送（最小化、節流丟掉、直接顯示真幀）：這一段不算。
    void clearWindow()
    {
        m_Count = 0;
        m_Min = kMaxQueued + 1;
    }

    // 每張來源畫面送出前呼叫一次。queued＝已送出、還沒亮的張數（-1＝不知道）。
    // 回傳 true＝這一張少送一張補幀（絕不跳過真幀）。
    bool observe(const Conditions& conditions, int queued, double nowMs)
    {
        if (!applies(conditions)) {
            clearWindow();
            return false;
        }
        if (queued < 0 || queued > kMaxQueued) {
            clearWindow();
            return false;
        }
        m_Min = (std::min)(m_Min, queued);
        if (++m_Count < kWindow) {
            return false;
        }
        const int low = m_Min;
        clearWindow();
        m_LastMin = low;

        if (m_Threshold > kFirstThreshold && m_HasTrigger && nowMs - m_TriggerMs > kRelaxMs) {
            --m_Threshold;
            m_Rebounds = 0;
            m_HasTrigger = false;
        }
        if (low < m_Threshold) {
            m_Fell = true;
            return false;
        }
        if (m_HasTrigger) {
            const bool rebound = m_Fell ? nowMs - m_TriggerMs < kReboundMs : low >= m_TriggerMin;
            if (rebound) {
                if (++m_Rebounds >= 2 && m_Threshold < kMaxThreshold) {
                    ++m_Threshold;
                    m_Rebounds = 0;
                    m_TriggerMs = nowMs;
                    if (low < m_Threshold) {
                        m_Fell = true;
                        return false;
                    }
                }
            } else if (m_Fell) {
                m_Rebounds = 0;
            }
        }
        if (!allowSkip(nowMs)) {
            return false;
        }
        m_HasTrigger = true;
        m_TriggerMs = nowMs;
        m_TriggerMin = low;
        m_Fell = false;
        return true;
    }

    int threshold() const { return m_Threshold; }
    int lastMin() const { return m_LastMin; }  // 上一段的最小值；-1＝還沒有

private:
    bool allowSkip(double nowMs)
    {
        int keep = 0;
        for (int i = 0; i < m_SkipTimeCount; ++i) {
            if (nowMs - m_SkipTimes[i] < kSkipWindowMs) {
                m_SkipTimes[keep++] = m_SkipTimes[i];
            }
        }
        m_SkipTimeCount = keep;
        if (m_SkipTimeCount >= kMaxSkipsPerSec) {
            return false;
        }
        m_SkipTimes[m_SkipTimeCount++] = nowMs;
        return true;
    }

    int m_Count = 0;
    int m_Min = kMaxQueued + 1;
    int m_LastMin = -1;
    int m_Threshold = kFirstThreshold;
    int m_Rebounds = 0;
    int m_TriggerMin = 0;
    double m_TriggerMs = 0.0;
    bool m_HasTrigger = false;
    bool m_Fell = false;
    double m_SkipTimes[kMaxSkipsPerSec + 2] = {};
    int m_SkipTimeCount = 0;
};

}  // namespace PresentQueuePace
