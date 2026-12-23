#pragma once

// §LAUNCH-CONNECT-RETRY（LD-020）：/launch、/resume 在「連線還沒建好」就失敗時自動再試。純邏輯，不連 Qt；
// 單元測試在 moonlight-qt/tests/launch_connect_retry/。
//
// 匿名 log 有兩次：client 剛啟動、主機在 VPN 後面，第一個 /launch 不到一秒就以 UnknownNetworkError 失敗，
// 使用者看到「連線到主機失敗」，2 秒後自己再點一次就成功。TLS 交握沒完成就表示請求的內容一個位元組都還沒送出去，
// 主機不可能已經開始處理，所以重送不會開兩次 app。交握完成之後才失敗的（主機可能已經收到）一律不重試。
namespace LaunchConnectRetry {

constexpr int kMaxRetries = 2;
// 失敗得比這個慢的多半是主機真的沒回應（TCP 連線逾時），再等也一樣，直接走原本的 relay／錯誤訊息
constexpr long long kFastFailMs = 3000;

struct Failure {
    bool tlsUp;           // 這次請求的 TLS 交握完成過
    bool connectionError; // 連線層的錯誤（不是 HTTP 狀態、憑證、逾時、我們自己中止）
    long long elapsedMs;  // 從送出到失敗
};

// attempt：已經重試過幾次（第一次失敗時是 0）。回傳要等多久再試（毫秒），-1＝不要再試
inline int nextDelayMs(int attempt, const Failure& f)
{
    if (attempt < 0 || attempt >= kMaxRetries || f.tlsUp || !f.connectionError || f.elapsedMs >= kFastFailMs) {
        return -1;
    }
    return attempt == 0 ? 400 : 1200;
}

}  // namespace LaunchConnectRetry
