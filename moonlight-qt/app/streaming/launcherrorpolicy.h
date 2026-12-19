#pragma once

// §VR-NEEDS-VR-MSG（2026-12-13）：/launch 被 host 拒絕時，把機器讀的錯誤碼換成使用者看得懂的處理方式。
// 12-12 匿名 log：同一台頭盔 10 分鐘內對純 VR 遊戲用平面方式開了 4 次，每次都只看到
// 「Host returned error: VR_NEEDS_VR_CLIENT: ... (Error 400)」，不知道該改從 VR 開。
//
// host 的錯誤（Sunshine nvhttp.cpp put_vr_error）是 status_message＝"<代碼>: <英文說明>"，
// 說明文字有兩種（SteamVR Home 與純 VR 遊戲），所以只比對開頭的代碼，不比對說明。
// 純邏輯，不依賴 Qt，單元測試在 moonlight-qt/tests/client_policies_1213。

#include <cstring>

namespace LaunchErrorPolicy {

enum class Kind {
    Other = 0,
    NeedsVrClient,   // VR_NEEDS_VR_CLIENT：純 VR 遊戲（或 SteamVR Home）不能用平面方式開
    // §RESUME-STALE（LD-020）：/resume 時 host 已經沒有 app 在跑（Sunshine nvhttp.cpp resume()：503
    // "No running app to resume"）。client 快取的 currentGameId 過期才會走到，呼叫端改送 /launch
    NoRunningAppToResume,
};

// statusMessage：GfeHttpResponseException::getStatusMessage()（UTF-8，可為 nullptr）
inline Kind classify(int statusCode, const char* statusMessage)
{
    if (statusMessage == nullptr) {
        return Kind::Other;
    }
    // 前面可能有空白（舊 host 或轉送時多出來的）
    while (*statusMessage == ' ' || *statusMessage == '\t') {
        statusMessage++;
    }
    static const char kNeedsVr[] = "VR_NEEDS_VR_CLIENT";
    const size_t n = sizeof(kNeedsVr) - 1;
    if (std::strncmp(statusMessage, kNeedsVr, n) == 0) {
        // 代碼後面只能是結尾、冒號或空白（避免把別的、更長的代碼當成同一個）
        const char next = statusMessage[n];
        if (next == '\0' || next == ':' || next == ' ') {
            // host 目前固定回 400；其他狀態碼也照代碼認，代碼才是契約
            (void)statusCode;
            return Kind::NeedsVrClient;
        }
    }
    // §RESUME-STALE：這一則沒有代碼，整句就是契約（上游 Sunshine 也是同一句）；狀態碼一起比對，
    // 後面只能是結尾或空白
    static const char kNoRunningApp[] = "No running app to resume";
    const size_t m = sizeof(kNoRunningApp) - 1;
    if (statusCode == 503 && std::strncmp(statusMessage, kNoRunningApp, m) == 0) {
        const char next = statusMessage[m];
        if (next == '\0' || next == ' ') {
            return Kind::NoRunningAppToResume;
        }
    }
    return Kind::Other;
}

} // namespace LaunchErrorPolicy
