/**
 * @file streaming/vr/vrlosshold.h
 * @brief §VR-LOSS-HOLD-SHOW（2026-12-07）：HEVC intra 恢復的場次，丟張之後的畫面先解但不顯示，等乾淨了才恢復。
 *
 * recovery=intra 的場次丟了一張之後，後面的 P 幀照樣送進解碼器，靠 host 的 intra refresh 波把畫面洗乾淨。
 * 這段期間解碼器找不到參考畫面：ffmpeg 軟體解碼補一張灰畫面，頭盔的硬體解碼補的是沒初始化的記憶體——
 * 12-07 配戴連 CachyOS（只有家用 Wi-Fi 一條連線，每 10 秒約 4 張補不回來）看到「突然一大塊區域變色」。
 * Windows host 有熱點＋家用 Wi-Fi 兩條連線互補，幾乎沒有補不回來的張，所以之前少見。
 *
 * 做法：看到幀號跳號（中間有張沒送進解碼器）就開始「暫停顯示」——後面的張照解（參考畫面要跟上），解出來的不交給
 * 顯示端，頭盔停在上一張乾淨的畫面（照樣依頭部姿態重投影）。恢復條件：
 *   - IDR；或
 *   - intra refresh 波的最後一張（VIPLE_VR_FF_REFRESH_DONE），而且那個波是在丟張之後才開始的：
 *     波長 N 張、最後一張幀號 D → 起點 D-N+1，要大於最後一張沒收到的幀號 L，也就是 D ≥ L+N。
 *     丟張前就開始的波（丟張時正好掃到一半）洗不掉這次的損壞，不算。
 * 等太久（kMaxHoldUs）就放棄暫停、照常顯示，不讓畫面卡住；這一次記成 timeout。
 *
 * 只有純邏輯（不依賴 Qt、FFmpeg），呼叫端都在解碼執行緒，不用鎖。
 */
#pragma once

#include <atomic>
#include <cstdint>

namespace VrLossHold {

// 這一場協商到的 intra refresh 波長（irFrames；0＝沒有 intra 恢復或沒協商到，功能關閉）。
// 主執行緒在 /launch 回應之後設，解碼器建立時讀
inline std::atomic<int>& waveFramesRef()
{
    static std::atomic<int> s_Frames {0};
    return s_Frames;
}
inline void setWaveFrames(int n) { waveFramesRef().store(n > 0 ? n : 0); }
inline int waveFrames() { return waveFramesRef().load(); }

class Gate {
public:
    static constexpr uint64_t kMaxHoldUs = 250000;

    struct Stats {
        uint32_t holds = 0;      // 開始暫停的次數
        uint32_t held = 0;       // 沒顯示的畫面張數
        uint32_t releasedWave = 0;
        uint32_t releasedIdr = 0;
        uint32_t timeouts = 0;
        uint64_t heldUsSum = 0;  // 暫停的總時間（結束時才加）
        uint64_t heldUsMax = 0;
    };

    explicit Gate(int waveFrames = 0) : m_WaveFrames(waveFrames > 0 ? waveFrames : 0) {}

    void reset(int waveFrames)
    {
        m_WaveFrames = waveFrames > 0 ? waveFrames : 0;
        m_HaveLast = false;
        m_Last = 0;
        m_Holding = false;
        m_StartUs = 0;
        m_LostLast = 0;
        m_Release = -1;
        m_ReleaseIdr = false;
        m_Stats = Stats();
    }

    bool enabled() const { return m_WaveFrames > 0; }
    bool holding() const { return m_Holding; }
    const Stats& stats() const { return m_Stats; }

    // 每張送進解碼器時呼叫（送的順序）。idr＝這張是 IDR；refreshDone＝這張帶 VIPLE_VR_FF_REFRESH_DONE
    void onSubmit(uint32_t frameNumber, bool idr, bool refreshDone, uint64_t nowUs)
    {
        if (!enabled()) {
            return;
        }
        // §REVIEW-1215 R071：不修——幀號沒有做 32 位元迴繞比較（m_Last + 1 在 0xFFFFFFFF 會變 0）。同一場要連續送
        // 2^32 張才碰得到（144 Hz 約 345 天）；改成有號差值比較會動到這個狀態機的轉移（tests/vr_loss_hold 在驗），不值得
        if (m_HaveLast && frameNumber > m_Last + 1 && !idr) {
            // 中間有張沒送進解碼器：之後解出來的參考畫面是壞的
            if (!m_Holding) {
                m_Holding = true;
                m_StartUs = nowUs;
                ++m_Stats.holds;
            }
            m_LostLast = frameNumber - 1;
            m_Release = -1;  // 暫停中又丟：之前等到的恢復點不算，重新等
            m_ReleaseIdr = false;
        }
        if (m_Holding && m_Release < 0) {
            if (idr) {
                m_Release = frameNumber;
                m_ReleaseIdr = true;
            }
            else if (refreshDone && static_cast<uint64_t>(frameNumber) >= static_cast<uint64_t>(m_LostLast) + static_cast<uint64_t>(m_WaveFrames)) {
                m_Release = frameNumber;
                m_ReleaseIdr = false;
            }
        }
        if (!m_HaveLast || frameNumber > m_Last) {
            m_Last = frameNumber;
            m_HaveLast = true;
        }
    }

    // 解出來的一張（幀號 frameNumber）要不要交給顯示端
    bool shouldShow(int64_t frameNumber, uint64_t nowUs)
    {
        if (!m_Holding) {
            return true;
        }
        // §REVIEW-1215 R071：不修——恢復點那一張被解碼器吞掉時，下一張（>= m_Release）會提早放行。改成「一定要看到
        // m_Release 那一張」會改暫停的結束條件：被吞時要多等一個恢復點或等到 kMaxHoldUs，停格會變長，要在頭盔上實看
        // 才知道哪一種比較不礙眼；被吞的那一張另有 VrDecodeVerify 回報 LOSS，host 會再送一輪恢復
        if (m_Release >= 0 && frameNumber >= m_Release) {
            (m_ReleaseIdr ? m_Stats.releasedIdr : m_Stats.releasedWave)++;
            endHold(nowUs);
            return true;
        }
        if (nowUs - m_StartUs > kMaxHoldUs) {
            ++m_Stats.timeouts;
            endHold(nowUs);
            return true;
        }
        ++m_Stats.held;
        return false;
    }

private:
    void endHold(uint64_t nowUs)
    {
        const uint64_t d = nowUs > m_StartUs ? nowUs - m_StartUs : 0;
        m_Stats.heldUsSum += d;
        if (d > m_Stats.heldUsMax) {
            m_Stats.heldUsMax = d;
        }
        m_Holding = false;
        m_Release = -1;
    }

    int m_WaveFrames = 0;
    bool m_HaveLast = false;
    uint32_t m_Last = 0;
    bool m_Holding = false;
    uint64_t m_StartUs = 0;
    uint32_t m_LostLast = 0;
    int64_t m_Release = -1;
    bool m_ReleaseIdr = false;
    Stats m_Stats;
};

}  // namespace VrLossHold
