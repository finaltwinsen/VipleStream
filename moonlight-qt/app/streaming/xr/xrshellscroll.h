#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

// §VR-SHELL-SMOOTH：頭盔 VR 介面捲動的節拍與量測（純運算，不碰 OpenXR 與 Qt）。
//
// XR frame thread 每個顯示格餵一次「這一格交給合成器的介面圖，內容捲到哪裡」。平順＝每一格都前進一樣的距離；
// 介面只畫一半的張數時會變成 0、28、0、28……：平均速度一樣，眼睛跟著內容移動時卻看到兩個影子。
// 一段捲動停下 kIdleFrames 格之後結算成一行字。
namespace xrshellscroll {

// 捲動時每幾個顯示格重畫一張：1＝每格（平順）。畫一張（含讀回）的平均時間超過一格的 85% 時退回 2，低於 60% 再回到 1
class Pace
{
public:
    // renderNs＝這一張花的時間；framePeriodNs＝一個顯示格
    uint32_t update(uint64_t renderNs, uint64_t framePeriodNs)
    {
        const double r = static_cast<double>(renderNs), p = static_cast<double>(framePeriodNs);
        m_AvgNs = m_AvgNs <= 0.0 ? (std::min)(r, p * 0.5) : m_AvgNs + (r - m_AvgNs) / 16.0;  // 第一張常常特別久，不當真
        if (m_Every == 1 && m_AvgNs > p * 0.85) {
            m_Every = 2;
        }
        else if (m_Every == 2 && m_AvgNs < p * 0.60) {
            m_Every = 1;
        }
        return m_Every;
    }
    uint32_t every() const { return m_Every; }

private:
    double m_AvgNs = 0.0;
    uint32_t m_Every = 1;
};

class Meter
{
public:
    static constexpr uint32_t kIdleFrames = 72;  // 144 Hz 的 0.5 秒：這麼久沒動才算這一段結束（中間的停頓要算進去）
    static constexpr uint32_t kMinMoves = 20;    // 太短的不記

    // pos＝這一格顯示的圖捲到哪裡（面板像素，累積值）。回 true＝剛結束一段，report() 有內容
    bool frame(double pos, uint64_t periodNs)
    {
        if (!m_Have) {
            m_Have = true;
            m_Pos = pos;
            return false;
        }
        const double step = pos - m_Pos;
        m_Pos = pos;
        const bool moved = std::fabs(step) > 1e-6;
        if (m_Moves == 0 && !moved) {
            return false;
        }
        if (moved) {
            if (m_Moves == 0) {
                reset();
            }
            else {
                // 上一次動到這一次之間停在同一個位置的格數（1＝每格都動）
                const uint32_t hold = m_Idle + 1;
                m_MaxHold = (std::max)(m_MaxHold, hold);
                m_Hold[(std::min)(hold, kHoldBins) - 1]++;
                for (uint32_t i = 0; i < m_Idle; i++) {
                    add(0.0);
                }
                add(step);
            }
            m_Moves++;
            m_Idle = 0;
            m_PeriodNs = periodNs;
            return false;
        }
        if (++m_Idle < kIdleFrames) {
            return false;
        }
        const bool worth = m_Moves >= kMinMoves;
        if (worth) {
            finish();
        }
        m_Moves = 0;
        m_Idle = 0;
        return worth;
    }

    bool moving() const { return m_Moves > 0; }
    const std::string& report() const { return m_Report; }

    // 最近結束的那一段（單元測試與 report() 用）
    uint32_t frames = 0;       // 第一次動到最後一次動之間的顯示格數
    double repeatPct = 0.0;    // 跟上一格停在同一個位置的比例
    double meanStep = 0.0;     // 每格平均移動（像素，取絕對值）
    double stdStep = 0.0;      // 每格移動量的標準差
    double jerkRms = 0.0;      // 相鄰兩格移動量之差的均方根（搖桿推的力道慢慢變時，這個比標準差準）
    double maxHoldMs = 0.0;    // 停在同一個位置最久多少毫秒

private:
    static constexpr uint32_t kHoldBins = 4;  // 1、2、3、4 格以上

    void reset()
    {
        m_N = 0;
        m_Sum = m_Sum2 = m_JerkSum2 = 0.0;
        m_Prev = 0.0;
        m_HavePrev = false;
        m_MaxHold = 1;
        std::fill(m_Hold, m_Hold + kHoldBins, 0u);
    }

    void add(double step)
    {
        m_N++;
        m_Sum += std::fabs(step);
        m_Sum2 += step * step;
        if (m_HavePrev) {
            m_JerkSum2 += (step - m_Prev) * (step - m_Prev);
        }
        m_Prev = step;
        m_HavePrev = true;
    }

    void finish()
    {
        frames = m_N;
        const double n = m_N > 0 ? static_cast<double>(m_N) : 1.0;
        meanStep = m_Sum / n;
        stdStep = std::sqrt((std::max)(0.0, m_Sum2 / n - meanStep * meanStep));
        jerkRms = m_N > 1 ? std::sqrt(m_JerkSum2 / static_cast<double>(m_N - 1)) : 0.0;
        repeatPct = 100.0 * (n - static_cast<double>(m_Moves - 1)) / n;
        maxHoldMs = static_cast<double>(m_MaxHold) * static_cast<double>(m_PeriodNs) / 1e6;
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "display frames=%u (%.2f ms) repeat=%.1f%% step mean=%.2f sd=%.2f jerk=%.2f px, longest hold %.1f ms, "
                      "hold 1/2/3/4+ = %u/%u/%u/%u",
                      frames, static_cast<double>(m_PeriodNs) / 1e6, repeatPct, meanStep, stdStep, jerkRms, maxHoldMs, m_Hold[0],
                      m_Hold[1], m_Hold[2], m_Hold[3]);
        m_Report = buf;
    }

    bool m_Have = false;
    double m_Pos = 0.0;
    uint32_t m_Moves = 0;
    uint32_t m_Idle = 0;
    uint32_t m_N = 0;
    double m_Sum = 0.0, m_Sum2 = 0.0, m_JerkSum2 = 0.0, m_Prev = 0.0;
    bool m_HavePrev = false;
    uint32_t m_MaxHold = 1;
    uint32_t m_Hold[kHoldBins] = {};
    uint64_t m_PeriodNs = 0;
    std::string m_Report;
};

}  // namespace xrshellscroll
