#pragma once

#include <cstdint>

// §HOST-ASLEEP（見 uiactivity.h）：指標移動算不算「有人在動」。純邏輯（不用 Qt），離線測試在 tests/ui_activity
class PointerActivityGate
{
public:
    // 1 秒內離起點這麼遠才算（面板是 1280×800；約兩度多的手腕動作，比放在桌上的抖動大得多）
    static constexpr double kMovePx = 48.0;
    static constexpr int64_t kWindowMs = 1000;
    // 超過這麼久沒有移動事件（雷射離開面板又回來、滑鼠停住），下一個位置是新的起點，不跟舊的比
    static constexpr int64_t kGapMs = 500;
    // 相鄰兩個事件跳這麼遠＝追蹤遺失後重新定位，不是手在動
    static constexpr double kJumpPx = 300.0;

    bool moved(double x, double y, int64_t nowMs)
    {
        const bool fresh = m_LastMs < 0 || nowMs - m_LastMs > kGapMs || dist2(x, y, m_LastX, m_LastY) > kJumpPx * kJumpPx;
        m_LastX = x;
        m_LastY = y;
        m_LastMs = nowMs;
        if (fresh || nowMs - m_AnchorMs > kWindowMs) {
            // 起點每秒重設：慢慢漂移（陀螺儀零漂）累積再遠也不算
            anchor(x, y, nowMs);
            return false;
        }
        if (dist2(x, y, m_AnchorX, m_AnchorY) < kMovePx * kMovePx) {
            return false;
        }
        anchor(x, y, nowMs);
        return true;
    }

private:
    static double dist2(double ax, double ay, double bx, double by)
    {
        return (ax - bx) * (ax - bx) + (ay - by) * (ay - by);
    }
    void anchor(double x, double y, int64_t nowMs)
    {
        m_AnchorX = x;
        m_AnchorY = y;
        m_AnchorMs = nowMs;
    }

    double m_LastX = 0.0, m_LastY = 0.0;
    double m_AnchorX = 0.0, m_AnchorY = 0.0;
    int64_t m_LastMs = -1, m_AnchorMs = 0;
};
