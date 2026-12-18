/**
 * @file streaming/xr/xrdisplayhz.h
 * @brief §VR-LATCH-HZ（2026-12-18）：顯示更新率的穩定值，以及「延後挑影像」照更新率換算。純邏輯（不依賴 OpenXR／Qt），
 *        XrContext 的 frame thread 與離線測試（tests/xr_display_rules/）共用同一份。
 *
 * ---- 背景 ----
 * §VR-LATE-LATCH 的延後時間（設定 vrlatchdelayms，預設 3 ms）與「延後＋等待 ≤ 6.0 ms」（§VR-LATCH-WAIT）的上限，都是
 * 2026-10 在 120 Hz（一格 8.33 ms）量出來的。runtime 大約在顯示前 3 個週期叫醒 frame thread，延後的時間要和 xrBeginFrame、
 * 送出一起擠在這一格裡；頭盔現在跑 144 Hz（一格 6.94 ms），同樣的 3 ms 佔掉的比例從 36％ 變成 43％。
 * 所以把設定值當成「120 Hz 時的值」，更新率比 120 Hz 高時照週期等比縮短（144 Hz：3.0 → 2.5 ms）。
 *
 * 只縮不放：比 120 Hz 低（90／72 Hz）時照舊用設定值。等比放大（90 Hz：4.0 ms）的那幾個值沒有量過，6.0／6.5 ms 的上限
 * 也只在 120 Hz 量過；固定值在較長的週期裡佔的比例本來就比較小，維持原本的行為最安全。
 * 120 Hz（±3％，量測誤差）一律原值返回——120 Hz 的場次行為完全不變。
 *
 * 換算看的是「穩定的」更新率（StableHz：顯示週期連續 20 格的差都在 1％ 內才更新），不是每一格的 predictedDisplayPeriod：
 * 那個值會在 8170～8500 µs 之間抖，直接拿來算的話 120 Hz 也會每格差幾微秒。
 */
#pragma once

#include <cmath>
#include <cstdint>

namespace xrdisp {

// 顯示週期穩定之後的更新率（Hz；0＝還不知道）。切換更新率的那幾格週期會跳、runtime 暫時節流（週期短暫變兩倍）也只有
// 幾格，連續 kStableSlots 格都在 1％ 內才採用新值；和目前的值差不到 1％ 時不算變（不會因為小抖動一直改）
class StableHz {
public:
    static constexpr uint32_t kStableSlots = 20;

    // 每個顯示格呼叫一次（0＝這一格沒有週期，連續計數重來）。回傳 true＝hz() 變了
    bool update(uint64_t periodNs)
    {
        if (periodNs == 0) {
            m_LastNs = 0;
            m_Run = 0;
            return false;
        }
        const uint64_t d = periodNs > m_LastNs ? periodNs - m_LastNs : m_LastNs - periodNs;
        if (m_LastNs > 0 && d * 100u <= m_LastNs) {
            if (m_Run < kStableSlots) {
                m_Run++;
            }
        }
        else {
            m_Run = 0;
        }
        m_LastNs = periodNs;
        if (m_Run < kStableSlots) {
            return false;
        }
        const float hz = static_cast<float>(1e9 / static_cast<double>(periodNs));
        if (m_Hz > 0.0f && std::fabs(hz - m_Hz) <= m_Hz * 0.01f) {
            return false;
        }
        m_Hz = hz;
        return true;
    }

    float hz() const { return m_Hz; }

    void reset()
    {
        m_LastNs = 0;
        m_Run = 0;
        m_Hz = 0.0f;
    }

private:
    uint64_t m_LastNs = 0;
    uint32_t m_Run = 0;
    float m_Hz = 0.0f;
};

// 延後與等待的上限是在這個更新率量出來的
constexpr float kLatchRefHz = 120.0f;
// 和 120 Hz 差這麼多以內算 120 Hz（原值返回）
constexpr float kLatchRefTol = 0.03f;

// 120 Hz 時定的一段時間（µs），換成更新率 hz 時用的值。hz 比 120 Hz 高（超過容許誤差）才照週期等比縮短（四捨五入）；
// 120 Hz、比 120 Hz 低、或還不知道（hz ≤ 0、不是有限值）時原值返回
inline uint32_t latchScaledUs(uint32_t refUs, float hz)
{
    if (refUs == 0 || !std::isfinite(hz) || !(hz > kLatchRefHz * (1.0f + kLatchRefTol))) {
        return refUs;
    }
    return static_cast<uint32_t>(std::lround(static_cast<double>(refUs) * static_cast<double>(kLatchRefHz) / static_cast<double>(hz)));
}

// §VR-LATCH-WAIT：等待最多可以用到多少（µs）。「延後＋等待」的上限 spanRefUs（120 Hz 時的值，目前 6000）照同一個規則換算，
// 扣掉換算後的延後量 delayEffUs；不夠就是 0。設定的等待 waitUs 再夾在裡面
inline uint32_t latchWaitRoomUs(uint32_t waitUs, uint32_t delayEffUs, uint32_t spanRefUs, float hz)
{
    const uint32_t span = latchScaledUs(spanRefUs, hz);
    const uint32_t room = delayEffUs < span ? span - delayEffUs : 0u;
    return waitUs < room ? waitUs : room;
}

}  // namespace xrdisp
