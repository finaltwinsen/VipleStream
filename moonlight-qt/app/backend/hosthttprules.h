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

// §REVIEW-1224 S3-9：回應本體的上限，給「收完才整包讀」的端點用。宣告的長度或還沒讀走的資料一超過就中止，finished 照常會發
inline bool isTooLarge(const QNetworkReply* reply)
{
    return reply->property("vipleTooLarge").toBool();
}

inline void limitReply(QNetworkReply* reply, qint64 maxBytes)
{
    const auto check = [reply, maxBytes](qint64 bytes) {
        if (bytes > maxBytes && !isTooLarge(reply) && !reply->isFinished()) {
            reply->setProperty("vipleTooLarge", true);
            reply->abort();
        }
    };
    QObject::connect(reply, &QNetworkReply::metaDataChanged, reply, [reply, check]() {
        check(reply->header(QNetworkRequest::ContentLengthHeader).toLongLong());  // 沒有這個欄位是 0
    });
    QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply, check]() { check(reply->bytesAvailable()); });
}

}  // namespace HostHttp
