#pragma once

#include <algorithm>
#include <cstdint>

// §AUDIO-PLAYOUT：遠端線路的聲音緩衝。
// 封包停一下（例如兩條路同時送、較快那條卡住，要等慢 80 ms 的那一份）就會斷音。平常完全不加延遲；
// 真的斷過一次之後，照那次停了多久留緩衝，之後同樣的停頓就聽不出來。很久沒再斷才一點一點還回去。
class PlayoutBuffer
{
public:
    static constexpr uint32_t kMinGapMs = 30;        // 停不到這麼久的不管：區網的正常抖動
    static constexpr uint32_t kSilenceMs = 500;      // 停超過這麼久＝主機本來就沒有聲音，不是線路問題
    static constexpr uint32_t kMaxTargetMs = 120;    // 再多，聲音會明顯落後畫面
    static constexpr uint32_t kMarginMs = 10;
    static constexpr uint32_t kDecayAfterMs = 180000;
    static constexpr uint32_t kDecayStepMs = 20;

    void reset(uint32_t frameMs)
    {
        *this = PlayoutBuffer();
        m_FrameMs = frameMs;
    }

    // 送出一格之前呼叫。queuedMs＝裝置佇列現在的深度、pendingMs＝還沒解碼的、pathLagMs＝另一條路通常晚多少。
    // 回傳要先補幾毫秒的靜音。
    uint32_t onSubmit(uint32_t nowMs, uint32_t queuedMs, uint32_t pendingMs, uint32_t pathLagMs)
    {
        uint32_t insert = 0;
        if (m_Started) {
            const uint32_t gap = nowMs - m_LastSubmitMs;
            const bool ranOut = queuedMs == 0 && gap > m_LastDepthMs;
            if (ranOut && gap >= kMinGapMs) {
                if (gap < kSilenceMs) {
                    m_Underruns++;
                    uint32_t need = std::max(gap, pathLagMs) + kMarginMs;
                    m_TargetMs = std::min(kMaxTargetMs, std::max(m_TargetMs, need));
                    m_LastTroubleMs = nowMs;
                }
                insert = m_TargetMs > pendingMs ? m_TargetMs - pendingMs : 0;
            }
            else if (m_TargetMs != 0 && nowMs - m_LastTroubleMs >= kDecayAfterMs) {
                m_TargetMs = m_TargetMs > kDecayStepMs + kMinGapMs ? m_TargetMs - kDecayStepMs : 0;
                m_LastTroubleMs = nowMs;
            }
        }
        m_Started = true;
        m_LastSubmitMs = nowMs;
        m_LastDepthMs = queuedMs + insert + m_FrameMs;
        return insert;
    }

    uint32_t targetMs() const { return m_TargetMs; }
    uint32_t underruns() const { return m_Underruns; }

private:
    uint32_t m_FrameMs = 5;
    bool m_Started = false;
    uint32_t m_LastSubmitMs = 0;
    uint32_t m_LastDepthMs = 0;
    uint32_t m_LastTroubleMs = 0;
    uint32_t m_TargetMs = 0;
    uint32_t m_Underruns = 0;
};
