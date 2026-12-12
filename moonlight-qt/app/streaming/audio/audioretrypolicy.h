/**
 * @file streaming/audio/audioretrypolicy.h
 * @brief 音訊裝置開啟失敗的退避規則（純邏輯、不依賴 Qt／SDL）。
 *
 * §LOGFIX-1212：WASAPI 裝置開不起來時原本每秒重試、每次失敗都印一行，log 被洗版。
 * 改成 1→5→30 秒退避；失敗原因只印一次，之後每次退避印一行。
 */
#pragma once

namespace AudioRetryPolicy {

constexpr int kFirstDelayMs = 1000;
constexpr int kSecondDelayMs = 5000;
constexpr int kMaxDelayMs = 30000;

/// 第 1 次失敗後等 1 秒、第 2 次等 5 秒，之後固定 30 秒。
inline int delayForAttempt(int attempt)
{
    if (attempt <= 1) {
        return kFirstDelayMs;
    }
    if (attempt == 2) {
        return kSecondDelayMs;
    }
    return kMaxDelayMs;
}

class Backoff {
public:
    /// 開啟成功後呼叫：下次失敗重新從 1 秒開始，且重新允許印一次原因。
    void reset()
    {
        m_attempts = 0;
        m_failureLogged = false;
    }

    /// 記一次失敗，回傳這次之後要等幾毫秒。
    int noteFailure()
    {
        ++m_attempts;
        return delayForAttempt(m_attempts);
    }

    /// 第一次失敗回 true（呼叫端印完整原因），之後回 false（只印退避行）。
    bool shouldLogReason()
    {
        if (m_failureLogged) {
            return false;
        }
        m_failureLogged = true;
        return true;
    }

    int attempts() const { return m_attempts; }
    bool failureLogged() const { return m_failureLogged; }

private:
    int m_attempts = 0;
    bool m_failureLogged = false;
};

}  // namespace AudioRetryPolicy
