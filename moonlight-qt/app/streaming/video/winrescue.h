#pragma once

// §WIN-RESCUE：Windows 桌面串流卡住時的判斷。純 C++17，不依賴 Qt／SDL／Windows（tests/win_rescue 單獨編譯）。

#include <cstdint>

namespace WinRescue {

enum class Action { None, DecoderStuck, RendererStuck };

// 解碼或繪製卡在「同一次呼叫」多久算卡死。Windows 的顯示驅動逾時重設（TDR）要兩秒多才會完成，
// 太短會搶在它自己恢復之前重建。
constexpr uint64_t kStuckUs = 4000000;
constexpr int kMaxRebuilds = 2;

// decInCallUs／renderInCallUs：目前這一次硬體呼叫已經多久沒回來，不在呼叫裡就是 0。
// 繪製優先：它握著顯示卡的鎖時，解碼會跟著卡住，兩邊都超過時真正的原因是繪製。
inline Action decide(uint64_t decInCallUs, uint64_t renderInCallUs, bool minimized)
{
    // 最小化時呈現可以停很久，不是卡死
    if (minimized) {
        return Action::None;
    }
    if (renderInCallUs >= kStuckUs) {
        return Action::RendererStuck;
    }
    return decInCallUs >= kStuckUs ? Action::DecoderStuck : Action::None;
}

// §FRUC-GPU-SLOW：補幀那張卡不是螢幕接的那張時，每一幀都要跨卡。多數電腦沒問題，少數一張要一秒。
// 只有「時間幾乎都花在畫、而且每張遠超過來源間隔」連續兩窗才成立；主機送得慢、內容靜止都不會成立。
class SlowRender
{
public:
    // 每畫完一張呼叫一次。回 true＝該換卡（只會回一次）
    bool onFrame(uint64_t startUs, uint64_t endUs, uint64_t sourceIntervalUs)
    {
        if (m_Fired || endUs < startUs) {
            return false;
        }
        if (m_FirstUs == 0) {
            m_FirstUs = endUs;
        }
        // 開場在編 pipeline、配記憶體，不算
        if (endUs - m_FirstUs < kWarmupUs) {
            return false;
        }
        if (m_WinStartUs == 0) {
            m_WinStartUs = endUs;
            return false;
        }
        m_BusyUs += endUs - startUs;
        m_Frames++;
        const uint64_t wall = endUs - m_WinStartUs;
        if (wall < kWindowUs) {
            return false;
        }
        const uint64_t mean = m_BusyUs / m_Frames;
        const bool bad = m_Frames >= 3 && m_BusyUs * 100 >= wall * 85 && mean >= kSlowUs && mean >= sourceIntervalUs * 3;
        m_MeanUs = mean;
        m_WinStartUs = endUs;
        m_BusyUs = 0;
        m_Frames = 0;
        m_BadWindows = bad ? m_BadWindows + 1 : 0;
        m_Fired = m_BadWindows >= 2;
        return m_Fired;
    }
    uint64_t meanUs() const { return m_MeanUs; }

private:
    static constexpr uint64_t kWarmupUs = 2000000;
    static constexpr uint64_t kWindowUs = 3000000;
    static constexpr uint64_t kSlowUs = 60000;
    uint64_t m_FirstUs = 0, m_WinStartUs = 0, m_BusyUs = 0, m_MeanUs = 0;
    uint32_t m_Frames = 0;
    int m_BadWindows = 0;
    bool m_Fired = false;
};

}  // namespace WinRescue
