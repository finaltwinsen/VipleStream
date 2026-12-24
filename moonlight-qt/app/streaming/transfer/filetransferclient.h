/**
 * @file streaming/transfer/filetransferclient.h
 * @brief In-stream file transfer client（對應 server side VipleStream §N）。
 *
 * Lifecycle = streaming session 同步。Session 啟動後 new、teardown 前 stop()。
 * 內部以 QNetworkAccessManager 對 server `/transfer/*` HTTPS endpoints 做：
 *   1. 每 2 秒 GET /transfer/poll 抓命令
 *   2. 依命令類型走 DOWNLOAD / PICK_UPLOAD / CANCEL 流程
 *      §XFER-PICK（2026-12-07）：list_dir／upload_from_client（server 指定 client 端路徑來列目錄、取檔）一律拒絕，
 *      改由 pick_upload 在 client 端跳選檔視窗、使用者自己選要送的檔案（同 Chrome 遠端桌面）
 *   3. 進度透過 IFFmpegRenderer-backed OSD overlay 顯示
 *
 * 平台差異：使用 QStandardPaths::DownloadLocation；Windows + Linux 都 OK。
 * 不動 moonlight-common-c，所有通訊都走 HTTPS sidechannel。
 */
#pragma once

#include "chunkuploadplan.h"
#include "downloadlimits.h"
#include "pollretrypolicy.h"

#include <QElapsedTimer>
#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QSslCertificate>
#include <QSslError>
#include <QString>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <memory>
#include <mutex>

class FileTransferClient : public QObject {
    Q_OBJECT

public:
    explicit FileTransferClient(const QString &hostAddress,
                                quint16 httpsPort,
                                const QSslConfiguration &sslConfig,
                                const QSslCertificate &serverCert,
                                QObject *parent = nullptr);
    ~FileTransferClient() override;

    /**
     * 啟動 polling。多次呼叫無害（idempotent）。
     */
    void start();

    /**
     * §PERF-1113：輪詢間隔（毫秒）。要在 start() 之前設；預設 2000。
     * 頭盔 VR 串流用較長的間隔：每次輪詢是一次 HTTPS 往返，會把 Wi-Fi 從省電叫醒。
     */
    void setPollIntervalMs(int ms) { m_PollIntervalMs = ms < 500 ? 500 : ms; }

    /**
     * 停止 polling 並中止 in-flight transfer。
     */
    void stop();

    /**
     * 由 hotkey 觸發。中止當前傳輸（若有），通知 server。
     */
    // 主執行緒呼叫時會用 invokeMethod 轉到 worker（opt B049）
    Q_INVOKABLE void cancelCurrent();

    // ── §XFER-PICK：client 端選檔 ─────────────────────────────────────────
    /// 選檔視窗開／關時通知 session（從 worker 執行緒呼叫，session 要自己轉到主執行緒）
    enum class PickerUiEvent { Open, Close };
    using PickerUiHook = std::function<void(PickerUiEvent)>;

    /**
     * 要在 start() 之前設。收到 pick_upload 時呼叫 hook(Open)：session 在主執行緒放開滑鼠擷取、
     * 決定能不能跳視窗（VR 不行），再呼叫 beginPick()。選檔結束（含取消）呼叫 hook(Close) 讓 session 恢復擷取。
     * 沒設 hook 時直接以無父視窗開選檔視窗。
     */
    void setPickerUiHook(PickerUiHook hook) { m_PickerUiHook = std::move(hook); }

    /// §XFER-IMPACT：實際傳輸開始／結束時從 worker 執行緒通知（true＝開始，false＝結束）。
    /// 主執行緒在串流中不跑 Qt 事件迴圈，所以由 Session 直接更新 tracker，不經過 signal。
    using TransferStateHook = std::function<void(bool active)>;
    void setTransferStateHook(TransferStateHook hook) { m_TransferStateHook = std::move(hook); }

    /**
     * 主執行緒（或任何執行緒）呼叫，轉到 worker 執行。
     * @param ownerWindow Windows：串流視窗的 HWND（選檔視窗浮在它上面）；0＝沒有
     * @param supported false＝這個模式不能跳視窗（頭盔 VR），回報 unsupported
     */
    void beginPick(quintptr ownerWindow, bool supported);

    /**
     * 主執行緒在拆串流視窗之前呼叫：Windows 的選檔視窗屬於串流視窗，要先關掉並等它結束（最多 2 秒）。
     * 其他平台什麼都不做（選檔行程由 worker 停止時收掉）。
     */
    void abortPickerBlocking();

signals:
    /**
     * 進度 / 狀態變化，給 session.cpp 顯示 OverlayManager OSD 文字。
     * @param status 一行 user-facing 訊息（譬如 "Receiving foo.zip (25%)"）
     */
    void statusChanged(const QString &status);

private slots:
    void onWorkerStarted();          ///< QThread::started 後在 worker thread 跑
    void onWorkerStopping();         ///< 停止前清理（在 worker thread）
    void onPollTimer();
    void onPollFinished();
    void onSslErrors(QNetworkReply *reply, const QList<QSslError> &errors);

private:
    enum class CommandType {
        ListDir,           ///< §XFER-PICK：舊 server 才會送，一律拒絕
        DownloadToClient,
        UploadFromClient,  ///< §XFER-PICK：舊 server 才會送，一律拒絕（picker_required）
        PickUpload,        ///< §XFER-PICK
        Cancel,
        Unknown,
    };

    struct PendingCommand {
        CommandType type = CommandType::Unknown;
        QString token;
        QString filename;
        quint64 size = 0;
        quint64 chunkSize = 0;  ///< §XFER-CHUNK：pick_upload 才有；0＝server 不支援分段（舊 server）
    };

    /// §XFER-PICK：Windows 選檔執行緒與 worker 共用的狀態（定義在 .cpp）
    struct PickState;

    QUrl buildUrl(const QString &path, const QString &query = QString()) const;
    QNetworkRequest buildRequest(const QUrl &url) const;

    void dispatch(const PendingCommand &cmd);
    void handleListDir(const PendingCommand &cmd);
    void handleDownloadToClient(const PendingCommand &cmd);
    void handleUploadFromClient(const PendingCommand &cmd);
    /// §XFER-PICK：收到 pick_upload
    void handlePickUpload(const PendingCommand &cmd);
    /// §XFER-PICK：worker 上實際開選檔視窗（beginPick 轉過來）
    void startPickerOnWorker(const QString &token, quintptr ownerWindow, bool supported);
    /// §XFER-PICK：選檔結果（worker 執行緒）。error 空＝選到 path
    void onPickResult(const QString &token, const QString &path, const QString &error);
    /// §XFER-PICK：中止進行中的選檔（server 取消、熱鍵取消、串流結束）
    void abortPick(bool notifyServer);
    /// §XFER-PICK：選檔階段結束，通知 session 恢復滑鼠擷取
    void finishPickUi();
    /// §XFER-PICK：worker 改 m_PickState 一律走這裡（abortPickerBlocking 從主執行緒讀）
    void setPickState(std::shared_ptr<PickState> state);
    /// §XFER-IMPACT：m_ActiveTransfer 狀態改變時呼叫 hook（只在 worker 執行緒）
    void setActiveTransfer(bool active);
#ifdef Q_OS_WIN
    /// §XFER-PICK：在自己的 STA 執行緒跑 IFileOpenDialog
    static void runWindowsPicker(std::shared_ptr<PickState> state, QString token, quintptr ownerWindow, QString title);
    /// §XFER-PICK：對選檔執行緒的視窗送 WM_CLOSE（＝取消）
    static void postPickerClose(const std::shared_ptr<PickState> &state);
#else
    /// §XFER-PICK：Linux 依序試 zenity、kdialog
    void tryNextLinuxPicker();
    void killPickProcess();
#endif
    /// §REVIEW-1103：實際開始上傳。§XFER-PICK：query 帶 filename／size，server 才決定落地檔名
    void startUpload(const QString &token, const QString &uploadPath, const QString &displayName);
    /// 回報 kind=failed
    void postFailed(const QString &token, const QString &error);
    /// 收檔失敗：畫面上顯示一行。reason 是固定的短代碼（no_space 等），沒有就只顯示檔名
    void showDownloadFailed(const QString &name, const QString &reason);

    // ── §XFER-CHUNK：分段上傳（server 在 pick_upload 帶 chunk_size 時才用；規則在 chunkuploadplan.h）──
    void startChunkedUpload(const QString &token, const QString &uploadPath, const QString &displayName, quint64 segment);
    void sendNextChunk();
    void onChunkReplyFinished(QNetworkReply *reply, quint64 offset, quint64 length);
    void sendChunkFinish();
    void onChunkFinishReplyFinished(QNetworkReply *reply);
    void applyChunkStep(const ChunkUpload::Step &step);
    /// 結束分段上傳（成功或失敗）。notifyServer：server 沒有回應過（它不知道結果）時回報 kind=failed
    void endChunkedUpload(bool ok, const QString &reason, bool notifyServer);
    /// 送出中的進度（offset＋這一段已送出的）→ 5% 一格更新畫面
    void noteChunkProgress(quint64 bytesDone);

    /**
     * Filename sanitize（單一檔名、無 path traversal 字元）。失敗回傳空。
     */
    static QString sanitizeFilename(const QString &raw);

    /**
     * Downloads dir resolver via QStandardPaths；建立必要時自動 mkdir。
     */
    static QString downloadsDir();

    /**
     * 發 POST /transfer/result 回 server（final ack 或 listing payload）。
     */
    void postResult(const QByteArray &json);

    /**
     * 上報 5% 步進進度（讓 server 端 progress endpoint 也能看到）。
     */
    void reportProgress(const QString &token,
                        const QString &direction,
                        quint64 bytesDone,
                        quint64 totalBytes);

    QString m_HostAddress;
    quint16 m_HttpsPort;
    QSslConfiguration m_SslConfig;
    QSslCertificate m_ServerCert;   ///< Pinned server cert (paired)
    /**
     * Session::exec() 在 stream 進行中跑 SDL main loop（SDL_WaitEventTimeout /
     * SDL_PollEvent），Qt event loop 完全被 starve。所以 FileTransferClient
     * 不能 live on main thread — 必須有自己的 QThread + event loop，QTimer
     * 才會 tick、QNAM 才會處理 reply。
     */
    QThread *m_Worker = nullptr;
    QNetworkAccessManager *m_Nam = nullptr;   ///< Heap-allocated 才能 moveToThread + lazy init
    QTimer *m_PollTimer = nullptr;
    int m_PollIntervalMs = 2000;  // §PERF-1113：見 setPollIntervalMs
    TransferPollPolicy::UnsupportedGuard m_PollUnsupported;  ///< §LOGFIX-1212：連續不支援就停止輪詢
    QPointer<QNetworkReply> m_PollReply;
    QPointer<QNetworkReply> m_ActiveTransferReply;
    // §REVIEW-1215 R058：用獨立布林值表示「傳輸中」，不要靠 m_ActiveToken 是否為空判斷狀態
    bool m_ActiveTransfer = false;
    QString m_ActiveToken;
    QString m_ActiveDirection;       ///< "in" (download to client) 或 "out"
    quint64 m_ActiveTotalBytes = 0;
    quint64 m_ActiveBytesDone = 0;
    int m_LastProgressBucket = -1;   ///< 0-20 (每 5%)，用來抑制 toast 重複更新
    QFile *m_ActiveFile = nullptr;   ///< Download writer / upload reader 共用
    DownloadLimits::Guard m_DownloadGuard;  ///< §REVIEW-1224 S3-9：這次下載的大小與磁碟空間上限
    QString m_DownloadFailure;       ///< 收到一半由這一端中止的原因（write_failed、size_mismatch、no_space）；空＝沒有
    bool m_Started = false;

    // §XFER-PICK（2026-12-07）：資料夾上傳（先壓 zip）跟著 upload_from_client 一起拿掉；選檔只支援單一檔案
    PickerUiHook m_PickerUiHook;
    TransferStateHook m_TransferStateHook;  ///< §XFER-IMPACT：Session 的傳檔時間窗追蹤
    QString m_PickToken;             ///< 正在等使用者選檔的 token（空＝沒有）
    quint64 m_PickChunkSize = 0;     ///< §XFER-CHUNK：這筆 pick_upload 的段大小（0＝整檔上傳）

    // §XFER-CHUNK：進行中的分段上傳（m_ActiveFile＝來源檔）
    bool m_ChunkMode = false;
    std::unique_ptr<ChunkUpload::Plan> m_Chunk;
    QString m_ChunkName;
    QElapsedTimer m_ChunkTimer;
    bool m_PickUiOpen = false;       ///< 已呼叫過 hook(Open)、還沒 hook(Close)
    std::shared_ptr<PickState> m_PickState;  ///< Windows 選檔執行緒（其他平台不用）；寫入持 m_PickStateMu
    std::mutex m_PickStateMu;
#ifndef Q_OS_WIN
    QProcess *m_PickProc = nullptr;  ///< Linux：zenity／kdialog 行程
    int m_PickCandidate = 0;         ///< 下一個要試的選檔程式
    QString m_PickTokenForProc;      ///< 這個行程屬於哪個 token
#endif
};
