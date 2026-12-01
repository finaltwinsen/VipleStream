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

    // 供單元測試／驗證呼叫的純函式介面
    static QString sanitizeForIssue(const QString& text, const QStringList& extraSecrets);
    static QString encodeGithubIssueUrl(const QString& title, const QString& body, int maxUrlLength);
    static constexpr int kBrowserMaxUrlLength = 2000;
    static constexpr int kQrMaxUrlLength = 450;

signals:
    void lastOpenedUrlChanged();

private:
    QString m_LastOpenedUrl;
};
