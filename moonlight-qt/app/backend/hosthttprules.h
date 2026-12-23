#pragma once

// §REVIEW-1224 S3-8：連主機的 HTTP 請求（NvHTTP、FileTransferClient）共用的規則。單元測試在 moonlight-qt/tests/host_http_rules/。
// 我們的 server、上游 Sunshine、GFE 與中繼的這些端點都不用轉址，所以 3xx 一律當成錯誤，不照 Location 再送一次。
// 對外下載（更新、對照表、yt-dlp）不走這裡，照舊跟著轉址。

#include <QNetworkReply>
#include <QNetworkRequest>

namespace HostHttp {

inline void applyRules(QNetworkRequest& request)
{
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
}

// 不跟隨轉址時 Qt 把 3xx 當成功交回來（error() 是 NoError），呼叫端要自己擋
inline bool isRedirect(const QNetworkReply* reply)
{
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return status >= 300 && status < 400;
}

}  // namespace HostHttp
