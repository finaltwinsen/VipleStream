#pragma once

#include <QObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QFile>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonObject>

#include "updateassetrules.h"

class QEventLoop;
class QProcess;

// VipleStream 自動更新器 — 從 GitHub Releases 抓 asset、下載，再交給另一個
// 行程換檔並重開。流程：
//   1. queryAssetList()  → GitHub /releases/latest，挑符合平台的 asset
//   2. downloadAsset()    → 串流寫入 staging 檔，progressChanged 推進
//   3. spawnHelperAndQuit() → Windows：用 --apply-update 再啟動自己（§UPDATE-SELF，
//      updateapply_win.h，不經 PowerShell）；Linux：sh。等本 PID 退出後
//      解壓 / 覆蓋（失敗還原）+ 啟動新版
//   4. emit readyToRestart() → QML 端呼叫 Qt.quit()
//
// Windows 寫不到 install dir（Program Files）時自動 elevate 用 UAC；
// portable 解壓位置自動跳過 elevation。
class Updater : public QObject
{
    Q_OBJECT
    Q_PROPERTY(qint64 bytesReceived READ bytesReceived NOTIFY progressChanged)
    Q_PROPERTY(qint64 bytesTotal    READ bytesTotal    NOTIFY progressChanged)
    Q_PROPERTY(QString status       READ status        NOTIFY statusChanged)
    // §F9：本平台能不能自動下載安裝（Windows x64、AppImage 或 /opt 的 .deb 的 Linux x64）。
    // false 時 UpdateDialog 只通知新版＋顯示 manualUpdateHint，不下載。
    Q_PROPERTY(bool autoInstallSupported READ autoInstallSupported CONSTANT)
    // Quest（Android）：可以下載並交給系統安裝程式，但一定要使用者按下更新才做，
    // 不做「啟動就自動下載」。Windows／Linux 維持原本的自動安裝行為。
    Q_PROPERTY(bool backgroundInstallSupported READ backgroundInstallSupported CONSTANT)
    // Quest（Android）：按下更新後是叫出系統安裝程式，app 不會自己關閉重啟；
    // 更新對話框要顯示對應的說明，而不是 Windows／Linux 的「自動重啟」。
    Q_PROPERTY(bool usesSystemInstaller READ usesSystemInstaller CONSTANT)
    Q_PROPERTY(QString manualUpdateHint  READ manualUpdateHint     CONSTANT)
    // §UPDATE-NOTES：更新對話框顯示的更新摘要（Markdown）。
    // releaseNotesState："" 未查／"loading"／"ready"／"failed"
    Q_PROPERTY(QString releaseNotes      READ releaseNotes      NOTIFY releaseNotesChanged)
    Q_PROPERTY(QString releaseNotesState READ releaseNotesState NOTIFY releaseNotesChanged)

public:
    explicit Updater(QObject *parent = nullptr);
    ~Updater();

    // 啟動完整流程。version＝UI 顯示的新版號，只當初值與 log 用；§F9：實際
    // 安裝的版號以 GET /releases/latest 抓到的 tag_name 為準（兩者可能不同），
    // 抓到後會覆寫 m_Version，helper 腳本檔名跟著用。
    Q_INVOKABLE void startUpdate(const QString& version);

    // §UPDATE-PROBE：自動安裝前問這版是否曾被記為在這台機器跑不起來（QSettings）；
    // 記住的那一版不自動下載，使用者手動按更新仍會走 startUpdate 重試，下一版不受影響。
    Q_INVOKABLE bool autoInstallAllowed(const QString& version) const;

    // 任何時間呼叫都安全 — 進度未過 readyToRestart 之前都能取消。
    Q_INVOKABLE void cancel();

    // Quest（Android）：啟動時清掉 files 目錄裡過期或不比目前新的更新下載檔（約 85 MB）。其他平台什麼都不做。
    static void cleanupStaleDownloads(const QString& currentVersion);

    // §UPDATE-NOTES：抓 v<version> 的 release notes 並整理成摘要。只在使用者打開
    // 更新對話框時呼叫（吃一次 GitHub API 配額）；同一版已抓到就不再打。
    // 摘要規則在 updatenotes.h。
    Q_INVOKABLE void fetchReleaseNotes(const QString& version);

    qint64 bytesReceived() const { return m_BytesReceived; }
    qint64 bytesTotal()    const { return m_BytesTotal; }
    QString status()       const { return m_Status; }
    QString releaseNotes()      const { return m_NotesText; }
    QString releaseNotesState() const { return m_NotesState; }
    bool autoInstallSupported() const;
    bool backgroundInstallSupported() const;
    bool usesSystemInstaller() const;
    QString manualUpdateHint() const;

signals:
    void progressChanged();
    void statusChanged();
    void updateFailed(QString errorMessage);
    void readyToRestart();
    // Quest：下載、驗 sha256 後已把 APK 交給系統安裝程式；app 不結束，等使用者在
    // 系統畫面確認。QML 收到後顯示「安裝程式已開啟」的說明。
    void installerOpened();
    void releaseNotesChanged();

private slots:
    void handleAssetListFinished();
    void handleSumsFinished();
    void handleDownloadProgress(qint64 bytesReceived, qint64 bytesTotal);
    void handleDownloadFinished();
    void handleNotesFinished();

private:
    void setStatus(const QString& s);
    void fail(const QString& errorMessage);
    // §F9：把 /releases/latest 的 JSON 交給 UpdateAssetRules::planRelease 決策
    // （版號取自 JSON 的 tag_name），並記 [VIPLE-UPDATE] log
    UpdateAssetRules::ReleasePlan selectAssetForPlatform(const QJsonObject& release);
    // 拿到 release JSON（API 或校驗檔備援）之後的共用流程：選檔、檢查網址、開始下載
    void processRelease(const QJsonObject& release);
    // §UPDATE-SUMS：API 失敗時改抓 release 附的 SHA256SUMS。開始了回 true
    bool startSumsFallback(int httpStatus, const QString& apiError);
    bool spawnHelperAndQuit();
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // §UPDATE-PROBE：Linux AppImage 覆蓋前在暫存位置試跑新檔 `--version`；
    // 失敗回 false 並把介面文字放進 *errorMessage（暫存清理由呼叫端的 fail() 做）。
    bool checkAppImageCanRun(QString* errorMessage);
#endif

    QNetworkAccessManager* m_Nam;
    QNetworkReply*         m_CurrentReply;
    QFile*                 m_DownloadFile;
    QString                m_Version;
    QString                m_AssetUrl;
    QString                m_AssetName;
    QString                m_DownloadPath;
    QString                m_AssetSha256;    // §UPDATE-DIGEST：release 回報的雜湊
    QString                m_ApiError;       // §UPDATE-SUMS：API 失敗的原因（備援也失敗時一起顯示）
    QCryptographicHash     m_DownloadHash {QCryptographicHash::Sha256};
    QString                m_StageDir;       // 這次更新用的暫存目錄（隨機名稱、只有自己可讀寫）
    qint64                 m_BytesReceived;
    qint64                 m_BytesTotal;
    QString                m_Status;
    bool                   m_Cancelled;
    // §UPDATE-PROBE：試跑新檔時用的是區域事件迴圈（不收輸入）；這段期間拒絕另一個
    // startUpdate，離開或物件被收掉時也要叫得醒迴圈、殺得掉探測行程。
    bool                   m_ProbeActive = false;
    QEventLoop*            m_ActiveProbeLoop = nullptr;
    QProcess*              m_ActiveProbeProcess = nullptr;
    // §REVIEW-1104：下載寫入失敗（磁碟滿、位元組數不符）時不要發 readyToRestart
    bool                   m_DownloadWriteFailed;
    UpdateAssetRules::Platform m_Platform;  // §F9：建構時偵測一次
    QNetworkReply*         m_NotesReply;     // §UPDATE-NOTES：跟下載流程分開
    QString                m_NotesVersion;
    QString                m_NotesText;
    QString                m_NotesState;
};
