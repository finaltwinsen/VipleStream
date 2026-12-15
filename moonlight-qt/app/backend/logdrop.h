#pragma once

#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>

class QThread;

// 實作在 main.cpp。logger 的鎖與檔案在那裡，logdrop 不能自己猜。
QString vipleCurrentLogFilePath();
// §LOGFIX-1215 LD-042：main.cpp 開 log 檔的結果（LogUnavailable::FileLogState 的整數值，見 logunavailable.h）
int vipleLogFileState();
void vipleFlushLogFile();

// §LOGDROP：桌面 client 的匿名 log 上傳。QML 用 LogDrop 單例。
class LogDrop : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString consent READ consent NOTIFY consentChanged)
    Q_PROPERTY(QString installId READ installId CONSTANT)
    Q_PROPERTY(QString lastCode READ lastCode NOTIFY lastResultChanged)
    Q_PROPERTY(qint64 lastTime READ lastTime NOTIFY lastResultChanged)

public:
    static LogDrop* instance();

    QString consent() const;
    QString installId() const;
    QString lastCode() const;
    qint64 lastTime() const;

    Q_INVOKABLE void setConsent(bool allow);
    Q_INVOKABLE void uploadNow(const QString& note);

    // 呼叫端立刻返回。session-end 會再等 3 秒才讀檔。
    // trigger=crash 不受間隔與每日上限。送失敗留在 logdrop_spool，下次再補。
    // 靜態：串流清理在別的執行緒，instance() 在那裡不會建立物件。
    static void autoUpload(const QString& trigger);

    // 快路徑（--help、--version、probe、fruc-offline）不要呼叫。
    static void prepareForRun();
    static void markCleanExit();
    // §LOGFIX-1215 LD-042：app 進出前景時呼叫（目前只有 Android 接，見 main.cpp）。GUI 執行緒。
    // 離開前景：把執行中標記改寫成「在背景」（streaming＝串流還開著）並把 log 刷進檔；回到前景改回來。
    // 判定規則在 logdrop_exitmark.h
    static void noteAppForeground(bool foreground, bool streaming);

signals:
    void consentChanged();
    void lastResultChanged();
    void uploadFinished(bool ok, QString code, QString error);

private slots:
    // 給別的執行緒丟回 GUI。參數用值，Q_ARG 才帶得了。
    void beginAuto(QString trigger);

private:
    explicit LogDrop();

    void startWorker(const QString& trigger, const QString& note, int delayMs, bool previous, bool manual, bool spoolOnly);
    void finishUpload(bool manual, bool ok, const QString& code, const QString& error);
    // 補送執行緒不放進 m_Threads。行程結束只等這次剛觸發的那一份。
    void ensureRetryTimers();
    void flushAsync();
    void clearSpool(const char* reason);
    QString reserve(const QString& trigger);
    bool autoEnabled() const;
    void loadState();
    // 回傳 LogDropExitMark::PreviousExit 的整數值
    int consumeStaleMarkers();
    void writeOwnMarker() const;
    void removeOwnMarker() const;
    void waitForUploads();

    class UploadThread;
    friend class UploadThread;
    class FlushThread;
    friend class FlushThread;
    friend struct LogDropSpoolOps;

    mutable QMutex m_Mu;
    QString m_Consent;
    QString m_InstallId;
    QString m_LastCode;
    qint64 m_LastTime = 0;
    std::atomic<bool> m_Shutdown {false};
    std::atomic<uint32_t> m_ConsentGen {0};  // §REVIEW-1215 R046：同意狀態世代號，撤銷／切換後舊工作不得再 claim／POST
    std::atomic<int> m_ManualBusy {0};
    bool m_RetryArmed = false;
    QMutex m_ThreadMu;
    QList<QThread*> m_Threads;
    // LD-005：這次啟動清掉的過期標記所記的 log 檔名（m_Mu 保護）。crash 上傳只在這幾份裡挑。
    QStringList m_StaleLogs;
    // §LOGFIX-1215 LD-042：只在 GUI 執行緒讀寫。m_MarkerWritten＝這次行程有寫執行中標記（prepareForRun 之後、
    // markCleanExit 之前）；m_Background 是 LogDropExitMark::Background 的整數值
    bool m_MarkerWritten = false;
    int m_Background = 0;
};
