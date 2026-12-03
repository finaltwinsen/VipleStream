#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>

// §VIPLE-REPORT：跨桌面／頭盔 VR 介面的「問題回報」後端。
// 收集去識別化的系統與串流摘要、組裝預填 GitHub issue 網址（含長度截斷）、
// 提供離線 QR image://qrcode/... URL 與剪貼簿複製，並支援 dev 攔截驗證。
class ProblemReporter : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString lastOpenedUrl READ lastOpenedUrl NOTIFY lastOpenedUrlChanged)

public:
    explicit ProblemReporter(QObject* parent = nullptr);

    QString lastOpenedUrl() const { return m_LastOpenedUrl; }

    Q_INVOKABLE QVariantMap collectDiagnostics(bool vrActive, const QString& serverVersion = QString()) const;
    Q_INVOKABLE QVariantMap prepareIssueUrls(const QString& userTitle,
                                             const QString& userDescription,
                                             bool vrActive,
                                             const QString& serverVersion,
                                             const QString& logCode,
                                             bool logUploadAttempted,
                                             const QString& logError) const;
    Q_INVOKABLE QString qrImageSource(const QString& url) const;
    Q_INVOKABLE bool openIssueUrl(const QString& url);
    Q_INVOKABLE void copyToClipboard(const QString& text) const;
    Q_INVOKABLE void logAction(const QString& action) const;
    // §REVIEW-1203：對話框每打一個字就會重組網址；偵測 GPU（DXGI factory／Vulkan instance）、OS 字串與
    // 讀 QSettings 的已知主機名稱只在開啟對話框時做一次。openDialog 先呼叫這個清掉上一次的快取。
    Q_INVOKABLE void resetDiagnosticsCache();
    // §VIPLE-REPORT-ABUSE：本機節流。kind = "open"（開啟 issue 頁）或 "upload"（附 log）。
    // consume=true 且允許時才記下這次；回傳 allowed／reason／retryAfterSeconds／dailyRemaining。
    Q_INVOKABLE QVariantMap checkRateLimit(const QString& kind, bool consume);

    // 供單元測試／驗證呼叫的純函式介面
    static QString sanitizeForIssue(const QString& text, const QStringList& extraSecrets);
    static QString encodeGithubIssueUrl(const QString& title, const QVariantMap& fields, int maxUrlLength);
    static constexpr int kBrowserMaxUrlLength = 2000;
    static constexpr int kQrMaxUrlLength = 450;
    static constexpr int kOpenCooldownSeconds = 60;
    static constexpr int kUploadCooldownSeconds = 600;
    static constexpr int kUploadDailyLimit = 5;

signals:
    void lastOpenedUrlChanged();

private:
    // 快取的去識別化輸入（清掉後下一次 collectDiagnostics／prepareIssueUrls 重新取得）
    const QStringList& cachedSecrets() const;
    const QString& cachedOsString() const;
    const QString& cachedGpuString() const;

    QString m_LastOpenedUrl;
    mutable bool m_HaveSecrets = false;
    mutable bool m_HaveSystemInfo = false;
    mutable QStringList m_CachedSecrets;
    mutable QString m_CachedOs;
    mutable QString m_CachedGpu;
};
