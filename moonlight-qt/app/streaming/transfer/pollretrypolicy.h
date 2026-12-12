/**
 * @file streaming/transfer/pollretrypolicy.h
 * @brief /transfer/poll 對舊主機的停止規則（純邏輯、不依賴 Qt）。
 *
 * §LOGFIX-1212：舊 host 沒有 /transfer/poll，client 每 2 秒拿到一次錯誤，一場寫了上千行。
 * 連續 3 次「主機不支援」就停止輪詢，並且只記一行警告。
 *
 * 為什麼不只數 HTTP 404：舊版 server 的 not_found() 會先送一份 200＋XML，再串上
 * 「HTTP/1.1 404 NOT FOUND」；client 端有時看到 404，有時看到 200 但本體是
 * status_code="404" 的 XML。兩種都算同一個「主機不支援」訊號。
 */
#pragma once

#include <string_view>

namespace TransferPollPolicy {

constexpr int kStopAfterConsecutiveUnsupported = 3;

/// 這個回應是否代表「主機不支援 /transfer/poll」。
/// 真正的 404，或舊版 server 的 not_found() 回 200＋XML（status_code="404"）都算。
inline bool isUnsupportedResponse(int httpStatus, std::string_view body)
{
    if (httpStatus == 404) {
        return true;
    }
    return httpStatus == 200 && body.find("status_code=\"404\"") != std::string_view::npos;
}

class UnsupportedGuard {
public:
    enum class Note {
        Continue,
        Stop,
    };

    /// 收到一次「主機不支援」的回應；回傳 Stop 表示呼叫端應停止輪詢（只會回一次）。
    Note noteUnsupported()
    {
        if (m_stopped) {
            return Note::Continue;
        }
        if (++m_count >= kStopAfterConsecutiveUnsupported) {
            m_stopped = true;
            return Note::Stop;
        }
        return Note::Continue;
    }

    /// 收到可正常解讀的回應（204 或合法的 JSON），把連續次數歸零。
    void noteValidResponse() { m_count = 0; }

    int count() const { return m_count; }
    bool stopped() const { return m_stopped; }

private:
    int m_count = 0;
    bool m_stopped = false;
};

}  // namespace TransferPollPolicy
