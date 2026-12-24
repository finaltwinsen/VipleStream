/**
 * @file streaming/transfer/filetransferclient.cpp
 * @brief In-stream file transfer client 實作。對應 server VipleStream §N。
 */

#include "filetransferclient.h"

#include "backend/hosthttprules.h"
#include "webmark.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QMutex>
#include <QNetworkRequest>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QStringList>
#include <QUuid>
#include <QProcessEnvironment>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string_view>
#include <thread>

#ifdef Q_OS_WIN
// §XFER-PICK：IFileOpenDialog。用 __uuidof(FileOpenDialog)，不必多連 uuid.lib（ole32／shell32 已在 app.pro）
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#endif

// §PERF-1113-R2（A12）：預設等級設成 Info。沒有指定時 Qt 的分類連 debug 都開著，下面「poll firing」那行
// 每次輪詢都寫進 log 檔（頭盔上每小時約 160 KB）。要看時用 QT_LOGGING_RULES="viple.xfer.debug=true" 打開。
Q_LOGGING_CATEGORY(lcXfer, "viple.xfer", QtInfoMsg)

namespace {
constexpr int k_PollTimeoutMs = 15000;       // 從 5s 提高 — 連線握手 + 偶發網路延遲不算錯
constexpr int k_TransferTimeoutMs = 0;       // 無 timeout — 大檔可能很久
constexpr qint64 k_ChunkBytes = 64 * 1024;
constexpr int k_PickerAbortWaitMs = 2000;    // §XFER-PICK：拆視窗前等選檔視窗關掉的上限

// §REVIEW-1215 R058：token 是 /transfer/blob 的存取憑證，日誌只留前 8 碼或完全遮罩
QString redactToken(const QString &token)
{
    if (token.isEmpty()) {
        return QStringLiteral("<empty>");
    }
    if (token.size() <= 8) {
        return QStringLiteral("<redacted>");
    }
    return token.left(8) + QStringLiteral("…");
}

// 這個資料夾還能寫多少；-1＝查不到。先取真正的位置：下載資料夾可能連到別的磁碟
qint64 freeSpaceOf(const QString &dir)
{
    const QStorageInfo storage(QFileInfo(dir).canonicalFilePath());
    return storage.isValid() && storage.isReady() ? storage.bytesAvailable() : -1;
}
}

/**
 * §XFER-PICK：Windows 選檔執行緒與 worker 共用。target 只在持 mu 時使用：worker 停止時（onWorkerStopping，
 * 物件還活著）在鎖內清成 nullptr，選檔執行緒在鎖內才 invokeMethod，所以不會碰到已刪掉的物件。
 */
struct FileTransferClient::PickState {
    std::mutex mu;
    std::condition_variable cv;
    FileTransferClient *target = nullptr;
    unsigned long threadId = 0;   ///< 選檔執行緒（Windows DWORD）；0＝還沒開始
    bool abort = false;
    bool finished = false;
};

FileTransferClient::FileTransferClient(const QString &hostAddress,
                                       quint16 httpsPort,
                                       const QSslConfiguration &sslConfig,
                                       const QSslCertificate &serverCert,
                                       QObject *parent)
    : QObject(parent)
    , m_HostAddress(hostAddress)
    , m_HttpsPort(httpsPort)
    , m_SslConfig(sslConfig)
    , m_ServerCert(serverCert)
{
    // 注意：m_Nam / m_PollTimer 都不在這裡建構。Stream 期間 SDL 主迴圈會
    // starve Qt event loop，必須讓這些物件 live on dedicated worker thread。
    // 真正建構在 start() → m_Worker thread 啟動後的 onWorkerStarted() 內。
}

void FileTransferClient::onWorkerStarted()
{
    // 此函式跑在 worker thread。從這刻起，QNAM / QTimer 才有事件迴圈可用。
    qCInfo(lcXfer) << "[VIPLE-XFER] worker thread started, initializing Nam + timer";
    m_Nam = new QNetworkAccessManager();
    m_PollTimer = new QTimer();
    m_PollTimer->setInterval(m_PollIntervalMs);
    m_PollTimer->setSingleShot(false);
    connect(m_PollTimer, &QTimer::timeout, this, &FileTransferClient::onPollTimer);
    connect(m_Nam, &QNetworkAccessManager::sslErrors,
            this, &FileTransferClient::onSslErrors);
    m_PollTimer->start();
    // 第一次 poll 不等 2s，立刻試一次
    QTimer::singleShot(200, this, &FileTransferClient::onPollTimer);
}

void FileTransferClient::onWorkerStopping()
{
    qCInfo(lcXfer) << "[VIPLE-XFER] worker thread stopping, cleaning up";
    // §XFER-PICK：串流結束時還在選檔：關掉選檔視窗／行程，結果不再回來（server 那筆由 abort_all 收掉）
    if (!m_PickToken.isEmpty()) {
        abortPick(false);
    }
    if (m_PickState) {
        std::lock_guard<std::mutex> lk(m_PickState->mu);
        m_PickState->target = nullptr;
    }
    setPickState(nullptr);
    if (m_PollTimer) {
        m_PollTimer->stop();
        m_PollTimer->deleteLater();
        m_PollTimer = nullptr;
    }
    // 注意：abort() 會「同步」emit finished signal，觸發 onPollFinished →
    // 把 m_PollReply QPointer clear 掉。如果我們先 abort 再 .clear()，外層
    // 的後續 `m_PollReply->deleteLater()` 會 null-deref。所以**先取出本地
    // pointer + clear QPointer**，再用本地 pointer 安全 abort/delete。
    if (m_PollReply) {
        auto *p = m_PollReply.data();
        m_PollReply.clear();
        if (p) {
            p->abort();
            p->deleteLater();
        }
    }
    if (m_ActiveTransferReply) {
        auto *p = m_ActiveTransferReply.data();
        m_ActiveTransferReply.clear();
        if (p) {
            p->abort();
            p->deleteLater();
        }
    }
    if (m_ActiveFile) {
        const QString path = m_ActiveFile->fileName();
        m_ActiveFile->close();
        delete m_ActiveFile;
        m_ActiveFile = nullptr;
        // 串流結束時下載還沒完成：半個檔案留著沒用（opt B049）；上傳的原始檔不動
        if (m_ActiveDirection == QStringLiteral("in")) {
            QFile::remove(path);
        }
    }
    m_ActiveToken.clear();
    setActiveTransfer(false);
    m_TransferStateHook = nullptr;  // 收場後 Session 可能先不在了，之後不可以再回呼
    m_ChunkMode = false;  // §XFER-CHUNK：server 端由串流結束的 abort_all 刪暫存檔
    m_Chunk.reset();
    if (m_Nam) {
        m_Nam->deleteLater();
        m_Nam = nullptr;
    }
    // §REVIEW-1103：呼叫端在 stop() 之後 deleteLater()，但物件還屬於 worker 執行緒、而它的事件迴圈馬上就結束，
    // DeferredDelete 永遠不會被處理 → 每場串流洩漏一個物件。搬回主執行緒（只能在目前所屬的執行緒上推出去，這裡就是）。
    if (QCoreApplication::instance() != nullptr) {
        moveToThread(QCoreApplication::instance()->thread());
    }
}

void FileTransferClient::onSslErrors(QNetworkReply *reply, const QList<QSslError> &errors)
{
    if (m_ServerCert.isNull()) {
        qCWarning(lcXfer) << "[VIPLE-XFER] SSL errors but no pinned cert to verify against";
        return;
    }
    bool ignoreAll = true;
    for (const QSslError &err : errors) {
        if (err.certificate() != m_ServerCert) {
            // pinning mismatch 是安全事件，per-error 細節只在這條路徑印
            qCWarning(lcXfer) << "[VIPLE-XFER] SSL error cert mismatch (rejecting):"
                              << err.error() << err.errorString()
                              << "count=" << errors.size();
            ignoreAll = false;
            break;
        }
    }
    if (ignoreAll) {
        // 自簽憑證每個 request 都會觸發 sslErrors；pinning 通過屬預期路徑，
        // 每 host 只印一次摘要。static 跨 instance 共用（worker thread 各自
        // 獨立），用 mutex 保護。
        static QMutex s_PinOkLogMutex;
        static QSet<QString> s_PinOkLoggedHosts;
        {
            QMutexLocker locker(&s_PinOkLogMutex);
            if (!s_PinOkLoggedHosts.contains(m_HostAddress)) {
                s_PinOkLoggedHosts.insert(m_HostAddress);
                qCInfo(lcXfer) << "[VIPLE-XFER] SSL pinning ok host=" << m_HostAddress
                               << "errorsIgnored=" << errors.size();
            }
        }
        reply->ignoreSslErrors(errors);
    }
}

FileTransferClient::~FileTransferClient()
{
    stop();
}

void FileTransferClient::start()
{
    if (m_Started) return;
    m_Started = true;
    // interval=：逐次輪詢的行預設不印了，輪詢節奏（§PERF-1113：頭盔 10 秒）從這一行看
    qCInfo(lcXfer) << "[VIPLE-XFER] FileTransferClient start — host" << m_HostAddress << "port" << m_HttpsPort
                   << qPrintable(QStringLiteral("interval=%1ms").arg(m_PollIntervalMs));
    m_Worker = new QThread();
    moveToThread(m_Worker);
    connect(m_Worker, &QThread::started, this, &FileTransferClient::onWorkerStarted);
    connect(m_Worker, &QThread::finished, m_Worker, &QObject::deleteLater);
    m_Worker->start();
}

void FileTransferClient::stop()
{
    if (!m_Started) return;
    m_Started = false;
    if (!m_Worker) {
        qCInfo(lcXfer) << "[VIPLE-XFER] FileTransferClient stop (no worker)";
        return;
    }
    // 先丟一個 cleanup invocation 到 worker thread（仍有 event loop），等執行完
    // 再 quit() event loop、wait join。BlockingQueuedConnection 確保
    // cleanup 完成才返回。
    QMetaObject::invokeMethod(this, "onWorkerStopping", Qt::BlockingQueuedConnection);
    m_Worker->quit();
    if (!m_Worker->wait(3000)) {
        // §REVIEW-1215 R058：逾時時不保留可能 dangling 的指標；QThread 的 finished→deleteLater 會在真正結束後自行釋放
        qCWarning(lcXfer) << "[VIPLE-XFER] worker thread did not stop within 3000 ms";
    }
    m_Worker = nullptr;
    qCInfo(lcXfer) << "[VIPLE-XFER] FileTransferClient stop";
}

void FileTransferClient::setActiveTransfer(bool active)
{
    if (m_ActiveTransfer == active) {
        return;
    }
    m_ActiveTransfer = active;
    if (m_TransferStateHook) {
        m_TransferStateHook(active);
    }
}

void FileTransferClient::cancelCurrent()
{
    // 熱鍵在主執行緒呼叫，但 reply／QFile 屬於 worker 執行緒：轉到 worker 上執行（opt B049）
    if (m_Worker && QThread::currentThread() != m_Worker) {
        QMetaObject::invokeMethod(this, "cancelCurrent", Qt::QueuedConnection);
        return;
    }
    if (!m_ActiveTransfer && !m_PickToken.isEmpty()) {
        // §XFER-PICK：還在選檔：關掉選檔視窗並告訴 server
        abortPick(true);
        return;
    }
    if (!m_ActiveTransfer) {
        emit statusChanged(tr("File transfer: nothing to cancel"));
        return;
    }
    // abort() 會同步觸發 finished，上傳的處理函式在那裡就清掉 m_ActiveToken，先留一份
    const QString token = m_ActiveToken;
    const bool isDownload = (m_ActiveDirection == QStringLiteral("in"));
    // §REVIEW-1215 R058：token 是存取憑證，日誌只印遮罩後的前綴
    qCInfo(lcXfer) << "[VIPLE-XFER] cancel requested token=" << redactToken(token);
    if (m_ActiveTransferReply) {
        auto *p = m_ActiveTransferReply.data();
        m_ActiveTransferReply.clear();
        if (m_ChunkMode) {
            // §XFER-CHUNK：abort() 會同步發 finished，分段的處理函式會把它當成斷線而重試；先斷開
            p->disconnect(this);
        }
        p->abort();
        p->deleteLater();
    }
    if (m_ChunkMode) {
        qCInfo(lcXfer) << "[VIPLE-XFER] chunked upload canceled by user token=" << redactToken(token)
                       << "offset=" << (m_Chunk ? m_Chunk->offset() : 0);
        m_ChunkMode = false;
        m_Chunk.reset();
    }
    QJsonObject obj;
    obj["kind"] = QStringLiteral("canceled");
    obj["token"] = token;
    postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
    emit statusChanged(tr("File transfer cancelled"));
    m_ActiveToken.clear();
    setActiveTransfer(false);
    if (m_ActiveFile) {
        QString tmpPath = m_ActiveFile->fileName();
        m_ActiveFile->close();
        delete m_ActiveFile;
        m_ActiveFile = nullptr;
        // 只刪下載到一半的檔案：上傳時 m_ActiveFile 是使用者的原始檔，刪了就是資料遺失（opt B049）
        if (isDownload) {
            QFile::remove(tmpPath);
        }
    }
    m_ActiveTotalBytes = 0;
    m_ActiveBytesDone = 0;
    m_LastProgressBucket = -1;
}

QUrl FileTransferClient::buildUrl(const QString &path, const QString &query) const
{
    QUrl url;
    url.setScheme(QStringLiteral("https"));
    url.setHost(m_HostAddress);
    url.setPort(m_HttpsPort);
    url.setPath(path);
    if (!query.isEmpty()) {
        url.setQuery(query);
    }
    return url;
}

QNetworkRequest FileTransferClient::buildRequest(const QUrl &url) const
{
    QNetworkRequest req(url);
    HostHttp::applyRules(req);  // §REVIEW-1224 S3-8：不跟隨轉址
    req.setSslConfiguration(m_SslConfig);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
#endif
    // 註：NvHTTP 那邊用 ConnectionCacheExpiryTimeoutSecondsAttribute=0 是因為
    // GFE 不喜歡 persistent connections。我們對的是 Sunshine（這個 fork 自己），
    // persistent connection 沒問題。**不要**設這個 attribute — 之前實測在 Qt
    // 6.10 + Sunshine 反而讓第一次 poll 直接 hang 15s 被 watchdog 砍掉。
    return req;
}

void FileTransferClient::onPollTimer()
{
    if (!m_Started || !m_Nam) return;
    if (m_PollReply) return;            // 上一次 poll 還在跑，跳過
    // §REVIEW-1103：原本傳輸中不 poll，Web UI 按取消排進來的 cancel 命令要等傳完才收得到 = 取消無效。
    // 現在傳輸中照常 poll；dispatch 對「傳輸中又來一筆傳輸」回報 busy（server 的 busy() 本來就擋，實務上不會發生）。

    QUrl url = buildUrl(QStringLiteral("/transfer/poll"));
    // 每次輪詢一發，常態靜音（lcXfer 預設等級是 Info）；錯誤路徑在 onPollFinished 已有 qCWarning
    qCDebug(lcXfer) << "[VIPLE-XFER] poll firing url=" << url.toString();
    QNetworkRequest req = buildRequest(url);
    m_PollReply = m_Nam->get(req);
    HostHttp::limitReply(m_PollReply, DownloadLimits::kMaxReplyBytes);  // §REVIEW-1224 S3-9
    connect(m_PollReply.data(), &QNetworkReply::finished,
            this, &FileTransferClient::onPollFinished);
    QTimer::singleShot(k_PollTimeoutMs, m_PollReply.data(), [reply = m_PollReply]() {
        if (reply && !reply->isFinished()) {
            reply->abort();
        }
    });
}

void FileTransferClient::onPollFinished()
{
    if (!m_PollReply) return;
    QNetworkReply *reply = m_PollReply.data();
    m_PollReply.clear();
    auto cleanup = qScopeGuard([reply] { reply->deleteLater(); });

    if (HostHttp::isTooLarge(reply)) {
        qCWarning(lcXfer) << "[VIPLE-XFER] poll response larger than" << DownloadLimits::kMaxReplyBytes << "bytes - aborted";
        return;
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();

    // §LOGFIX-1212：舊 host 沒有 /transfer/poll。除了真正的 404，舊版 server 的 not_found() 還會
    // 回一份 200＋XML（status_code="404"），兩種都算「主機不支援」。連續 3 次就停掉 timer，
    // 只印一行；中間出現可正常解讀的回應（204／JSON）才把次數歸零。
    const bool unsupported = TransferPollPolicy::isUnsupportedResponse(
        status, std::string_view(body.constData(), static_cast<std::size_t>(body.size())));
    if (unsupported) {
        if (m_PollUnsupported.noteUnsupported() == TransferPollPolicy::UnsupportedGuard::Note::Stop) {
            if (m_PollTimer) {
                m_PollTimer->stop();
            }
            qCWarning(lcXfer) << "[VIPLE-XFER] host does not support /transfer/poll ("
                              << TransferPollPolicy::kStopAfterConsecutiveUnsupported
                              << " consecutive unsupported responses); polling stopped — update the host to use file transfer";
        }
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        // Bump 到 warning 讓 default log level 看得到（diagnosing 失敗用）
        qCWarning(lcXfer) << "[VIPLE-XFER] poll error" << reply->error() << reply->errorString();
        return;
    }
    if (status == 204) {
        m_PollUnsupported.noteValidResponse();
        return;  // no command
    }
    if (status != 200) {
        qCWarning(lcXfer) << "[VIPLE-XFER] poll non-200" << status;
        return;
    }
    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qCWarning(lcXfer) << "[VIPLE-XFER] poll bad JSON" << err.errorString() << "bytes=" << body.size();
        // §REVIEW-1215 R058：回應 body 可能含 token 等敏感欄位，只在明確開啟的 debug 分類輸出
        qCDebug(lcXfer) << "[VIPLE-XFER] poll bad JSON body" << body;
        return;
    }
    m_PollUnsupported.noteValidResponse();
    QJsonObject obj = doc.object();
    PendingCommand cmd;
    cmd.token = obj.value("token").toString();
    cmd.filename = obj.value("filename").toString();
    cmd.size = DownloadLimits::declaredSize(obj.value("size").toDouble());
    // §XFER-CHUNK：能力協商。舊 server 不帶這個欄位 → 0＝照舊整檔上傳
    cmd.chunkSize = ChunkUpload::segmentSizeFromCommand(obj.value("chunk_size").toDouble(0));
    QString typeStr = obj.value("type").toString();
    if (typeStr == "list_dir") cmd.type = CommandType::ListDir;
    else if (typeStr == "download_to_client") cmd.type = CommandType::DownloadToClient;
    else if (typeStr == "upload_from_client") cmd.type = CommandType::UploadFromClient;
    else if (typeStr == "pick_upload") cmd.type = CommandType::PickUpload;  // §XFER-PICK
    else if (typeStr == "cancel") cmd.type = CommandType::Cancel;
    else cmd.type = CommandType::Unknown;

    qCInfo(lcXfer) << "[VIPLE-XFER] poll got cmd type=" << typeStr
                   << "token=" << redactToken(cmd.token)
                   << "size=" << cmd.size;
    // §REVIEW-1215 R058：檔名屬於敏感資訊，降到 debug
    qCDebug(lcXfer) << "[VIPLE-XFER] poll cmd filename=" << cmd.filename;
    dispatch(cmd);
}

void FileTransferClient::dispatch(const PendingCommand &cmd)
{
    switch (cmd.type) {
    case CommandType::ListDir:
        handleListDir(cmd);
        break;
    case CommandType::DownloadToClient:
        handleDownloadToClient(cmd);
        break;
    case CommandType::UploadFromClient:
        handleUploadFromClient(cmd);
        break;
    case CommandType::PickUpload:
        handlePickUpload(cmd);
        break;
    case CommandType::Cancel:
        if (m_ActiveTransfer && m_ActiveToken == cmd.token) {
            cancelCurrent();
        }
        else if (!m_PickToken.isEmpty() && m_PickToken == cmd.token) {
            // §XFER-PICK：server（tray／串流結束）取消了還在選檔的那一筆，server 已經知道，不必再回報
            abortPick(false);
        }
        break;
    default:
        qCWarning(lcXfer) << "[VIPLE-XFER] dispatch unknown command type";
        break;
    }
}

void FileTransferClient::handleListDir(const PendingCommand &cmd)
{
    // §XFER-PICK：不再把 client 的目錄內容交給 server（舊 server 的 Receive 網頁會用 server 指定的任意路徑來列）。
    // 回一份空清單：舊 server 的網頁顯示空的就停在那裡，不會一直等；新 server 不會送這個命令
    // §REVIEW-1215 R058：遮罩 query_id/token
    qCWarning(lcXfer) << "[VIPLE-XFER] list_dir rejected (picker_required) query_id=" << redactToken(cmd.token);
    QJsonObject obj;
    obj["kind"] = QStringLiteral("listing");
    obj["query_id"] = cmd.token;
    obj["path"] = QString();
    obj["entries"] = QJsonArray();
    obj["error"] = QStringLiteral("picker_required");
    postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

void FileTransferClient::handleDownloadToClient(const PendingCommand &cmd)
{
    // §REVIEW-1215 R058：空 token 會讓 m_ActiveToken 維持空字串、狀態保護被繞過；直接拒絕且不動任何狀態
    if (cmd.token.isEmpty()) {
        qCWarning(lcXfer) << "[VIPLE-XFER] download: rejected empty token";
        postFailed(cmd.token, QStringLiteral("invalid_token"));
        return;
    }
    if (m_ActiveTransfer) {
        qCWarning(lcXfer) << "[VIPLE-XFER] download requested but transfer in progress";
        postFailed(cmd.token, QStringLiteral("busy"));  // §REVIEW-1103
        return;
    }
    QString safeName = sanitizeFilename(cmd.filename);
    if (safeName.isEmpty()) {
        qCWarning(lcXfer) << "[VIPLE-XFER] download: rejected filename";
        qCDebug(lcXfer) << "[VIPLE-XFER] download rejected filename=" << cmd.filename;
        // 回報失敗，server 不必等到逾時（opt B049）
        QJsonObject obj;
        obj["kind"] = QStringLiteral("failed");
        obj["token"] = cmd.token;
        obj["error"] = QStringLiteral("invalid_filename");
        postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        return;
    }
    QString dir = downloadsDir();
    const auto freeSpace = [dir]() { return freeSpaceOf(dir); };
    m_DownloadGuard = DownloadLimits::Guard(cmd.size);
    if (const char *why = m_DownloadGuard.next(0, freeSpace)) {
        qCWarning(lcXfer) << "[VIPLE-XFER] download refused:" << why << "size=" << cmd.size << "free=" << freeSpace();
        showDownloadFailed(safeName, QString::fromLatin1(why));
        postFailed(cmd.token, QString::fromLatin1(why));
        return;
    }
    // §REVIEW-1219：不修——下載直接寫最終檔名，失敗／取消／串流結束都會刪，只有行程當掉會留下半個檔；它和使用者自己的檔
    // 分不出來，不可在啟動時自動清。不會被續寫（NewOnly 撞名就換 -1）。要根治得改成「暫存檔收完再不覆寫改名」，另案處理。
    // §REVIEW-1215 R058：用 NewOnly 原子建立新檔（不跟隨符號連結、不截斷既有檔）；撞名或懸空連結就換下一個候選
    const QFileInfo nameInfo(safeName);
    const QString stem = nameInfo.completeBaseName();
    const QString suffix = nameInfo.suffix();
    const QString sep = suffix.isEmpty() ? QString() : QStringLiteral(".");
    QString target;
    QFile *file = nullptr;
    bool canRetry = true;
    for (int i = 0; i < 1000 && file == nullptr && canRetry; ++i) {
        const QString candidate = (i == 0)
            ? QDir(dir).filePath(safeName)
            : QDir(dir).filePath(stem + QStringLiteral("-") + QString::number(i) + sep + suffix);
        QFile *f = new QFile(candidate);
        if (f->open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            file = f;
            target = candidate;
            break;
        }
        delete f;
        const QFileInfo existing(candidate);
        if (!existing.exists() && !existing.isSymLink()) {
            canRetry = false;  // 不是撞名（例如權限／磁碟錯誤），不用再試其他名字
        }
    }
    if (file == nullptr && canRetry) {
        const QString candidate = QDir(dir).filePath(
            stem + QStringLiteral("-") + QUuid::createUuid().toString(QUuid::WithoutBraces) + sep + suffix);
        QFile *f = new QFile(candidate);
        if (f->open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            file = f;
            target = candidate;
        }
        else {
            delete f;
        }
    }
    if (file == nullptr) {
        qCWarning(lcXfer) << "[VIPLE-XFER] open write failed";
        showDownloadFailed(safeName, QStringLiteral("open_write_failed"));
        // 回報失敗，server 不必等到逾時（opt B049）
        QJsonObject obj;
        obj["kind"] = QStringLiteral("failed");
        obj["token"] = cmd.token;
        obj["error"] = QStringLiteral("open_write_failed");
        postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        return;
    }
    m_ActiveFile = file;
    m_ActiveToken = cmd.token;
    setActiveTransfer(true);
    m_ActiveDirection = QStringLiteral("in");
    m_DownloadFailure.clear();
    m_ActiveTotalBytes = cmd.size;
    m_ActiveBytesDone = 0;
    m_LastProgressBucket = -1;

    QUrl url = buildUrl(QStringLiteral("/transfer/blob"),
                        QStringLiteral("token=") + cmd.token);
    QNetworkRequest req = buildRequest(url);
    m_ActiveTransferReply = m_Nam->get(req);

    emit statusChanged(tr("Receiving file: %1 (0%)").arg(safeName));
    qCInfo(lcXfer) << "[VIPLE-XFER] download started token=" << redactToken(cmd.token)
                   << "size=" << cmd.size;
    qCDebug(lcXfer) << "[VIPLE-XFER] download target=" << target;

    QPointer<FileTransferClient> self(this);
    QString filenameCopy = safeName;
    connect(m_ActiveTransferReply.data(), &QNetworkReply::readyRead, this, [self, freeSpace]() {
        if (!self || !self->m_ActiveFile || !self->m_ActiveTransferReply) return;
        QByteArray chunk = self->m_ActiveTransferReply->readAll();
        const int status = self->m_ActiveTransferReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (chunk.isEmpty() || status != 200) return;  // 錯誤回應的本體不是檔案，finished 會回報原因
        // §REVIEW-1224 S3-9：寫之前先看
        if (const char *why = self->m_DownloadGuard.next(static_cast<quint64>(chunk.size()), freeSpace)) {
            qCWarning(lcXfer) << "[VIPLE-XFER] download aborted:" << why << "got=" << self->m_DownloadGuard.done() + chunk.size()
                              << "expected=" << self->m_ActiveTotalBytes;
            self->m_DownloadFailure = QString::fromLatin1(why);
            self->m_ActiveTransferReply->abort();  // 同下
            return;
        }
        // §REVIEW-1103：寫檔失敗（磁碟滿等）原本不檢查，網路端照樣 NoError → 回報 done、留下截斷的檔案
        if (self->m_ActiveFile->write(chunk) != chunk.size()) {
            qCWarning(lcXfer) << "[VIPLE-XFER] download write failed:" << self->m_ActiveFile->errorString();
            self->m_DownloadFailure = QStringLiteral("write_failed");
            self->m_ActiveTransferReply->abort();  // 同步觸發 finished，在那裡清理並回報失敗
            return;
        }
        self->m_ActiveBytesDone = self->m_DownloadGuard.done();
        const int bucket = self->m_DownloadGuard.bucket();
        if (bucket != self->m_LastProgressBucket && bucket >= 0) {
            self->m_LastProgressBucket = bucket;
            int pct = bucket * 5;
            emit self->statusChanged(tr("Receiving file: %1 (%2%)")
                                         .arg(QFileInfo(self->m_ActiveFile->fileName()).fileName())
                                         .arg(pct));
            self->reportProgress(self->m_ActiveToken, QStringLiteral("in"),
                                 self->m_ActiveBytesDone, self->m_ActiveTotalBytes);
        }
    });

    connect(m_ActiveTransferReply.data(), &QNetworkReply::finished, this, [self, filenameCopy, freeSpace]() {
        if (!self) return;
        QNetworkReply *r = self->m_ActiveTransferReply.data();
        self->m_ActiveTransferReply.clear();
        if (!r) return;
        bool ok = (r->error() == QNetworkReply::NoError) && self->m_DownloadFailure.isEmpty();
        QString errText = self->m_DownloadFailure.isEmpty() ? r->errorString() : self->m_DownloadFailure;
        if (ok && HostHttp::isRedirect(r)) {
            ok = false;
            errText = QStringLiteral("unexpected_redirect");
        }
        bool webMarked = false;
        if (self->m_ActiveFile) {
            // flush 剩餘 readyRead 沒被觸發到的尾段
            const QByteArray tail = ok ? r->readAll() : QByteArray();
            if (!tail.isEmpty()) {
                if (const char *why = self->m_DownloadGuard.next(static_cast<quint64>(tail.size()), freeSpace)) {
                    ok = false;
                    errText = QString::fromLatin1(why);
                }
                else if (self->m_ActiveFile->write(tail) != tail.size()) {
                    ok = false;
                    errText = QStringLiteral("write_failed");
                }
                self->m_ActiveBytesDone = self->m_DownloadGuard.done();
            }
            if (ok && !self->m_ActiveFile->flush()) {
                ok = false;
                errText = QStringLiteral("write_failed");
            }
            // §REVIEW-1103：大小對不上（連線中途被切但沒報錯）也算失敗
            if (const char *why = self->m_DownloadGuard.finish(); ok && why != nullptr) {
                qCWarning(lcXfer) << "[VIPLE-XFER] download size mismatch got=" << self->m_ActiveBytesDone
                                  << "expected=" << self->m_ActiveTotalBytes;
                ok = false;
                errText = QString::fromLatin1(why);
            }
            self->m_ActiveFile->close();
            QString finalPath = self->m_ActiveFile->fileName();
            delete self->m_ActiveFile;
            self->m_ActiveFile = nullptr;
            if (!ok) {
                QFile::remove(finalPath);
                // 使用者取消、串流結束不會走到這裡（那兩條先把 reply 拿走了）。網路層的錯誤說明帶著網址，不顯示
                const bool ownReason = r->error() == QNetworkReply::NoError || !self->m_DownloadFailure.isEmpty();
                self->showDownloadFailed(filenameCopy, ownReason ? errText : QString());
            } else {
                webMarked = WebMark::apply(finalPath);  // §REVIEW-1224 S3-5
                emit self->statusChanged(tr("Received: %1 → Downloads").arg(filenameCopy));
            }
        }
        QJsonObject obj;
        obj["kind"] = ok ? QStringLiteral("done") : QStringLiteral("failed");
        obj["token"] = self->m_ActiveToken;
        if (!ok) obj["error"] = errText;
        self->postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        qCInfo(lcXfer) << "[VIPLE-XFER] download finished token=" << redactToken(self->m_ActiveToken)
                       << "ok=" << ok << "webmark=" << webMarked;
        self->m_ActiveToken.clear();
        self->setActiveTransfer(false);
        self->m_ActiveTotalBytes = 0;
        self->m_ActiveBytesDone = 0;
        self->m_LastProgressBucket = -1;
        r->deleteLater();
        // 大檔長 GET 結束之後 QNAM 內部 socket pool state 可能不乾淨 —
        // 下一輪 poll 會卡到 watchdog timeout。強制 flush 連線池後再讓下一次
        // 請求建新 TCP / TLS handshake，避免重用半關閉的連線。
        if (self->m_Nam) self->m_Nam->clearAccessCache();
    });
}

// 跟 Android 一樣，收檔失敗時畫面上要說一聲（原本停在最後的百分比）。沿用更新對話框那一句，30 種語言都已經有翻譯
void FileTransferClient::showDownloadFailed(const QString &name, const QString &reason)
{
    emit statusChanged(QCoreApplication::translate("Updater", "Download failed: %1")
                           .arg(reason.isEmpty() ? name : name + QStringLiteral(" (") + reason + QStringLiteral(")")));
}

void FileTransferClient::postFailed(const QString &token, const QString &error)
{
    QJsonObject obj;
    obj["kind"] = QStringLiteral("failed");
    obj["token"] = token;
    obj["error"] = error;
    postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

void FileTransferClient::handleUploadFromClient(const PendingCommand &cmd)
{
    // §XFER-PICK：不再讀 server 指定的 client 端路徑（原本可以取走 client 上任意檔案、client 端沒有同意）。
    // 要從 client 拿檔案，server 要送 pick_upload，由使用者在這台裝置上自己選
    // §REVIEW-1215 R058：遮罩 token
    qCWarning(lcXfer) << "[VIPLE-XFER] upload_from_client rejected (picker_required) token=" << redactToken(cmd.token);
    postFailed(cmd.token, QStringLiteral("picker_required"));
}

void FileTransferClient::startUpload(const QString &token, const QString &uploadPath,
                                     const QString &displayName)
{
    QFileInfo uploadInfo(uploadPath);
    m_ActiveFile = new QFile(uploadPath);
    if (!m_ActiveFile->open(QIODevice::ReadOnly)) {
        qCWarning(lcXfer) << "[VIPLE-XFER] upload: open read failed";
        // §REVIEW-1215 R058：檔案路徑降為 debug
        qCDebug(lcXfer) << "[VIPLE-XFER] upload open path=" << uploadPath;
        delete m_ActiveFile;
        m_ActiveFile = nullptr;
        emit statusChanged(tr("Send failed: %1 (%2)").arg(displayName, QStringLiteral("open_read_failed")));
        // 回報失敗，server 不必等到逾時（opt B049）
        postFailed(token, QStringLiteral("open_read_failed"));
        return;
    }
    m_ActiveToken = token;
    setActiveTransfer(true);
    m_ActiveDirection = QStringLiteral("out");
    m_ActiveTotalBytes = static_cast<quint64>(uploadInfo.size());
    m_ActiveBytesDone = 0;
    m_LastProgressBucket = -1;

    // §XFER-PICK：server 依 filename 決定 host 端的落地檔名（只取檔名、落在 host 的 Downloads）、size 用來檢查長度。
    // 用 toPercentEncoding 而不是 QUrlQuery：QUrlQuery 不編 '+'，server 解碼時會把它當成空白
    const QString query = QStringLiteral("token=") + token +
                          QStringLiteral("&filename=") + QString::fromLatin1(QUrl::toPercentEncoding(displayName)) +
                          QStringLiteral("&size=") + QString::number(uploadInfo.size());
    QUrl url = buildUrl(QStringLiteral("/transfer/blob"), query);
    QNetworkRequest req = buildRequest(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/octet-stream");
    req.setHeader(QNetworkRequest::ContentLengthHeader, uploadInfo.size());

    // QNetworkAccessManager::post(QIODevice*) 會自動以 streaming 方式發送
    m_ActiveTransferReply = m_Nam->post(req, m_ActiveFile);
    HostHttp::limitReply(m_ActiveTransferReply, DownloadLimits::kMaxReplyBytes);

    emit statusChanged(tr("Sending: %1 (0%)").arg(displayName));
    // §REVIEW-1215 R058：token 遮罩、檔名降到 debug
    qCInfo(lcXfer) << "[VIPLE-XFER] upload started token=" << redactToken(token)
                   << "size=" << uploadInfo.size();
    qCDebug(lcXfer) << "[VIPLE-XFER] upload name=" << displayName;

    QPointer<FileTransferClient> self(this);
    QString filenameCopy = displayName;
    connect(m_ActiveTransferReply.data(), &QNetworkReply::uploadProgress,
            this, [self, filenameCopy](qint64 sent, qint64 total) {
                if (!self || total <= 0) return;
                self->m_ActiveBytesDone = static_cast<quint64>(sent);
                int bucket = static_cast<int>(sent * 20 / total);
                if (bucket != self->m_LastProgressBucket && bucket >= 0) {
                    self->m_LastProgressBucket = bucket;
                    int pct = bucket * 5;
                    emit self->statusChanged(tr("Sending: %1 (%2%)").arg(filenameCopy).arg(pct));
                    self->reportProgress(self->m_ActiveToken, QStringLiteral("out"),
                                         self->m_ActiveBytesDone,
                                         static_cast<quint64>(total));
                }
            });

    connect(m_ActiveTransferReply.data(), &QNetworkReply::finished, this, [self, filenameCopy]() {
        if (!self) return;
        QNetworkReply *r = self->m_ActiveTransferReply.data();
        self->m_ActiveTransferReply.clear();
        if (!r) return;
        const bool redirected = HostHttp::isRedirect(r);
        bool ok = (r->error() == QNetworkReply::NoError) && !redirected;
        if (self->m_ActiveFile) {
            self->m_ActiveFile->close();
            delete self->m_ActiveFile;
            self->m_ActiveFile = nullptr;
        }
        if (ok) {
            emit self->statusChanged(tr("Sent: %1").arg(filenameCopy));
        } else {
            emit self->statusChanged(tr("Send failed: %1 (%2)").arg(filenameCopy,
                                         redirected ? QStringLiteral("unexpected_redirect") : r->errorString()));
            // §XFER-PICK：server 根本沒回應（連線失敗）時它不知道結果，回報失敗；有 HTTP 狀態碼的 server 已自己 finalize
            if (r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 0 && !self->m_ActiveToken.isEmpty()) {
                self->postFailed(self->m_ActiveToken, QStringLiteral("upload_failed"));
            }
        }
        // §REVIEW-1215 R058：遮罩 token
        qCInfo(lcXfer) << "[VIPLE-XFER] upload finished token=" << redactToken(self->m_ActiveToken)
                       << "ok=" << ok;
        self->m_ActiveToken.clear();
        self->setActiveTransfer(false);
        self->m_ActiveTotalBytes = 0;
        self->m_ActiveBytesDone = 0;
        self->m_LastProgressBucket = -1;
        r->deleteLater();
        // 同 download：長 POST 結束後 flush 連線池，避免重用半關閉的 socket
        if (self->m_Nam) self->m_Nam->clearAccessCache();
    });
}

// ── §XFER-CHUNK：分段上傳（2026-12-18）──────────────────────────────────────
//
// server 在 pick_upload 帶 chunk_size 時才走這條（舊 server 照舊整檔 POST /transfer/blob）。
// 每段一個 POST /transfer/chunk（本體只放這一段，記憶體＝一段）；連線斷了就退避重送這一段，server 已經寫了
// 一部分時回 409 offset_mismatch＋next，從 next 接著送。全部送完 POST /transfer/chunk/finish，server 核對長度後改名。
// 進度、取消（cancelCurrent）、串流結束（onWorkerStopping）跟整檔上傳一樣。

void FileTransferClient::startChunkedUpload(const QString &token, const QString &uploadPath,
                                            const QString &displayName, quint64 segment)
{
    QFileInfo uploadInfo(uploadPath);
    m_ActiveFile = new QFile(uploadPath);
    if (!m_ActiveFile->open(QIODevice::ReadOnly)) {
        qCWarning(lcXfer) << "[VIPLE-XFER] chunked upload: open read failed";
        qCDebug(lcXfer) << "[VIPLE-XFER] chunked upload open path=" << uploadPath;
        delete m_ActiveFile;
        m_ActiveFile = nullptr;
        emit statusChanged(tr("Send failed: %1 (%2)").arg(displayName, QStringLiteral("open_read_failed")));
        postFailed(token, QStringLiteral("open_read_failed"));
        return;
    }
    const quint64 total = static_cast<quint64>(m_ActiveFile->size());
    m_ActiveToken = token;
    setActiveTransfer(true);
    m_ActiveDirection = QStringLiteral("out");
    m_ActiveTotalBytes = total;
    m_ActiveBytesDone = 0;
    m_LastProgressBucket = -1;
    m_ChunkMode = true;
    m_Chunk = std::make_unique<ChunkUpload::Plan>(total, segment);
    m_ChunkName = displayName;
    m_ChunkTimer.start();

    emit statusChanged(tr("Sending: %1 (0%)").arg(displayName));
    qCInfo(lcXfer) << "[VIPLE-XFER] chunked upload started token=" << redactToken(token)
                   << "size=" << total << "seg=" << segment;
    qCDebug(lcXfer) << "[VIPLE-XFER] chunked upload name=" << displayName;
    applyChunkStep(m_Chunk->start());
}

void FileTransferClient::applyChunkStep(const ChunkUpload::Step &step)
{
    if (!m_ChunkMode || !m_Chunk) {
        return;
    }
    switch (step.action) {
    case ChunkUpload::Action::SendNext:
        sendNextChunk();
        break;
    case ChunkUpload::Action::Finish:
        sendChunkFinish();
        break;
    case ChunkUpload::Action::RetryAfter: {
        qCInfo(lcXfer) << "[VIPLE-XFER] chunked upload retry token=" << redactToken(m_ActiveToken)
                       << "offset=" << m_Chunk->offset() << "in_ms=" << step.delayMs;
        // 半關閉的連線不要再用
        if (m_Nam) {
            m_Nam->clearAccessCache();
        }
        const QString token = m_ActiveToken;
        const bool finishing = m_Chunk->offset() >= m_Chunk->total() && m_Chunk->segmentsSent() > 0;
        QTimer::singleShot(step.delayMs, this, [this, token, finishing]() {
            // 等待期間被取消、串流結束或換了別筆：不做
            if (!m_Started || !m_ChunkMode || !m_Chunk || m_ActiveToken != token || m_ActiveTransferReply) {
                return;
            }
            if (finishing) {
                sendChunkFinish();
            }
            else {
                sendNextChunk();
            }
        });
        break;
    }
    case ChunkUpload::Action::Fail:
        // 重試用完或兩邊不同步：server 不知道 client 放棄了，告訴它（它會刪暫存檔；送不到的話閒置 120 秒後自己收）
        endChunkedUpload(false, QString::fromLatin1(step.reason), true);
        break;
    }
}

void FileTransferClient::sendNextChunk()
{
    if (!m_Started || !m_Nam || !m_ChunkMode || !m_Chunk || !m_ActiveFile) {
        return;
    }
    const quint64 offset = m_Chunk->offset();
    const quint64 length = m_Chunk->nextLength();
    // 每段都重新讀：記憶體只有一段；重送時也從檔案拿，不必留著上一段
    if (!m_ActiveFile->seek(static_cast<qint64>(offset))) {
        endChunkedUpload(false, QStringLiteral("read_failed"), true);
        return;
    }
    const QByteArray data = m_ActiveFile->read(static_cast<qint64>(length));
    if (static_cast<quint64>(data.size()) != length) {
        // 檔案在傳輸中被改短了
        qCWarning(lcXfer) << "[VIPLE-XFER] chunked upload: short read at offset" << offset
                          << "wanted" << length << "got" << data.size();
        endChunkedUpload(false, QStringLiteral("read_failed"), true);
        return;
    }
    QString query = QStringLiteral("token=") + m_ActiveToken + QStringLiteral("&offset=") + QString::number(offset);
    if (offset == 0) {
        // 第一段決定 host 端的落地檔名（同整檔上傳的 §XFER-PICK）；重送時 server 已決定過會忽略
        query += QStringLiteral("&filename=") + QString::fromLatin1(QUrl::toPercentEncoding(m_ChunkName)) +
                 QStringLiteral("&size=") + QString::number(m_Chunk->total());
    }
    QNetworkRequest req = buildRequest(buildUrl(QStringLiteral("/transfer/chunk"), query));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/octet-stream");
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    // 每段的逾時：這段時間內沒有任何進出就當連線斷了（整檔上傳沒有逾時，分段後一段卡住只重送這一段）
    req.setTransferTimeout(ChunkUpload::kSegmentIdleTimeoutMs);
#endif
    QNetworkReply *reply = m_Nam->post(req, data);
    HostHttp::limitReply(reply, DownloadLimits::kMaxReplyBytes);
    m_ActiveTransferReply = reply;
    connect(reply, &QNetworkReply::uploadProgress, this, [this, reply, offset](qint64 sent, qint64) {
        if (reply != m_ActiveTransferReply || sent < 0) {
            return;
        }
        noteChunkProgress(offset + static_cast<quint64>(sent));
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, offset, length]() {
        onChunkReplyFinished(reply, offset, length);
    });
    qCDebug(lcXfer) << "[VIPLE-XFER] chunk sent offset=" << offset << "len=" << length;
}

void FileTransferClient::noteChunkProgress(quint64 bytesDone)
{
    m_ActiveBytesDone = bytesDone;
    if (m_ActiveTotalBytes == 0) {
        return;
    }
    const int bucket = static_cast<int>(bytesDone * 20 / m_ActiveTotalBytes);
    if (bucket != m_LastProgressBucket && bucket >= 0) {
        m_LastProgressBucket = bucket;
        emit statusChanged(tr("Sending: %1 (%2%)").arg(m_ChunkName).arg(bucket * 5));
        reportProgress(m_ActiveToken, QStringLiteral("out"), bytesDone, m_ActiveTotalBytes);
    }
}

void FileTransferClient::onChunkReplyFinished(QNetworkReply *reply, quint64 offset, quint64 length)
{
    reply->deleteLater();
    if (reply != m_ActiveTransferReply) {
        return;  // 已經被取消或換掉
    }
    m_ActiveTransferReply.clear();
    if (!m_Started || !m_ChunkMode || !m_Chunk) {
        return;
    }
    if (HostHttp::isTooLarge(reply)) {
        endChunkedUpload(false, QStringLiteral("response_too_large"), true);
        return;
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QJsonObject body = QJsonDocument::fromJson(reply->readAll()).object();
    const QString error = body.value(QStringLiteral("error")).toString();
    const bool hasNext = body.value(QStringLiteral("next")).isDouble();
    const quint64 next = static_cast<quint64>(body.value(QStringLiteral("next")).toDouble(0));
    switch (ChunkUpload::classify(status, error == QStringLiteral("offset_mismatch") && hasNext,
                                  error == QStringLiteral("busy"))) {
    case ChunkUpload::Reply::Accepted:
        if (!hasNext) {
            endChunkedUpload(false, QStringLiteral("bad_next"), true);
            return;
        }
        applyChunkStep(m_Chunk->onAccepted(next, length));
        return;
    case ChunkUpload::Reply::OffsetMismatch:
        qCInfo(lcXfer) << "[VIPLE-XFER] chunked upload resync token=" << redactToken(m_ActiveToken)
                       << "offset=" << offset << "server_next=" << next;
        applyChunkStep(m_Chunk->onOffsetMismatch(next));
        return;
    case ChunkUpload::Reply::Transient:
        qCInfo(lcXfer) << "[VIPLE-XFER] chunked upload segment failed token=" << redactToken(m_ActiveToken)
                       << "offset=" << offset << "status=" << status << "error=" << reply->error()
                       << (error.isEmpty() ? QString() : error);
        applyChunkStep(m_Chunk->onTransientError());
        return;
    case ChunkUpload::Reply::Fatal:
        qCWarning(lcXfer) << "[VIPLE-XFER] chunked upload rejected token=" << redactToken(m_ActiveToken)
                          << "offset=" << offset << "status=" << status << "error=" << error;
        // server 有回應＝它已經自己收掉這一筆，不必再回報
        endChunkedUpload(false, error.isEmpty() ? QString::number(status) : error, false);
        return;
    }
}

void FileTransferClient::sendChunkFinish()
{
    if (!m_Started || !m_Nam || !m_ChunkMode || !m_Chunk) {
        return;
    }
    const QString query = QStringLiteral("token=") + m_ActiveToken +
                          QStringLiteral("&size=") + QString::number(m_Chunk->offset());
    QNetworkRequest req = buildRequest(buildUrl(QStringLiteral("/transfer/chunk/finish"), query));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/octet-stream");
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    req.setTransferTimeout(ChunkUpload::kSegmentIdleTimeoutMs);
#endif
    QNetworkReply *reply = m_Nam->post(req, QByteArray());
    HostHttp::limitReply(reply, DownloadLimits::kMaxReplyBytes);
    m_ActiveTransferReply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onChunkFinishReplyFinished(reply);
    });
}

void FileTransferClient::onChunkFinishReplyFinished(QNetworkReply *reply)
{
    reply->deleteLater();
    if (reply != m_ActiveTransferReply) {
        return;
    }
    m_ActiveTransferReply.clear();
    if (!m_Started || !m_ChunkMode || !m_Chunk) {
        return;
    }
    if (HostHttp::isTooLarge(reply)) {
        endChunkedUpload(false, QStringLiteral("response_too_large"), true);
        return;
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QJsonObject body = QJsonDocument::fromJson(reply->readAll()).object();
    const QString error = body.value(QStringLiteral("error")).toString();
    if (status == 200) {
        endChunkedUpload(true, QString(), false);
        return;
    }
    if (ChunkUpload::classify(status, false, error == QStringLiteral("busy")) == ChunkUpload::Reply::Transient) {
        qCInfo(lcXfer) << "[VIPLE-XFER] chunked upload finish failed token=" << redactToken(m_ActiveToken)
                       << "status=" << status << "error=" << reply->error();
        applyChunkStep(m_Chunk->onTransientError());
        return;
    }
    qCWarning(lcXfer) << "[VIPLE-XFER] chunked upload finish rejected token=" << redactToken(m_ActiveToken)
                      << "status=" << status << "error=" << error;
    endChunkedUpload(false, error.isEmpty() ? QString::number(status) : error, false);
}

void FileTransferClient::endChunkedUpload(bool ok, const QString &reason, bool notifyServer)
{
    const QString token = m_ActiveToken;
    const QString name = m_ChunkName;
    const quint64 bytes = m_Chunk ? m_Chunk->offset() : 0;
    const qint64 ms = m_ChunkTimer.isValid() ? m_ChunkTimer.elapsed() : 0;
    if (m_ActiveFile) {
        m_ActiveFile->close();
        delete m_ActiveFile;
        m_ActiveFile = nullptr;
    }
    if (ok) {
        emit statusChanged(tr("Sent: %1").arg(name));
    }
    else {
        emit statusChanged(tr("Send failed: %1 (%2)").arg(name, reason));
        if (notifyServer && !token.isEmpty()) {
            postFailed(token, reason);
        }
    }
    qCInfo(lcXfer) << "[VIPLE-XFER] chunked upload finished token=" << redactToken(token)
                   << "ok=" << ok << "bytes=" << bytes
                   << "segs=" << (m_Chunk ? m_Chunk->segmentsSent() : 0)
                   << "retries=" << (m_Chunk ? m_Chunk->retries() : 0)
                   << "resyncs=" << (m_Chunk ? m_Chunk->resyncs() : 0)
                   << "ms=" << ms
                   << qPrintable(QStringLiteral("MBps=%1").arg(ms > 0 ? (bytes / 1048576.0) / (ms / 1000.0) : 0.0, 0, 'f', 1))
                   << (ok ? QString() : QStringLiteral("reason=") + reason);
    m_ChunkMode = false;
    m_Chunk.reset();
    m_ActiveToken.clear();
    setActiveTransfer(false);
    m_ActiveTotalBytes = 0;
    m_ActiveBytesDone = 0;
    m_LastProgressBucket = -1;
    if (m_Nam) {
        m_Nam->clearAccessCache();
    }
}

// ── §XFER-PICK：client 端選檔（2026-12-07）──────────────────────────────────
//
// 流程：server 排 pick_upload → handlePickUpload（worker）回報 kind=picking、呼叫 hook(Open)
//   → session 在主執行緒放開滑鼠擷取、判斷能不能跳視窗（VR 不行）→ beginPick()（轉回 worker）
//   → startPickerOnWorker：Windows 開一條 STA 執行緒跑 IFileOpenDialog；Linux 在 worker 上非同步跑 zenity／kdialog
//   → onPickResult（worker）：hook(Close) 讓 session 恢復擷取；選到檔就 startUpload，取消／失敗回報 kind=failed
// 選檔期間 worker 的事件迴圈不會被卡住：poll 照常跑，收得到 server 的 cancel。

void FileTransferClient::handlePickUpload(const PendingCommand &cmd)
{
    if (cmd.token.isEmpty()) {
        return;
    }
    if (m_ActiveTransfer || !m_PickToken.isEmpty()) {
        qCWarning(lcXfer) << "[VIPLE-XFER] pick_upload requested but a transfer or picker is in progress";
        postFailed(cmd.token, QStringLiteral("busy"));
        return;
    }
    m_PickToken = cmd.token;
    m_PickChunkSize = cmd.chunkSize;
    // §REVIEW-1215 R058：遮罩 token
    qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload received token=" << redactToken(cmd.token)
                   << "chunk=" << cmd.chunkSize;

    // 告訴 server 選檔視窗要開了：server 把等待上限從 30 秒放寬（使用者要時間選檔）
    QJsonObject ack;
    ack["kind"] = QStringLiteral("picking");
    ack["token"] = cmd.token;
    postResult(QJsonDocument(ack).toJson(QJsonDocument::Compact));

    emit statusChanged(tr("Choose a file on this device to send to the host…"));

    if (m_PickerUiHook) {
        m_PickUiOpen = true;
        m_PickerUiHook(PickerUiEvent::Open);  // session 在主執行緒處理完會呼叫 beginPick()
    }
    else {
        startPickerOnWorker(cmd.token, 0, true);
    }
}

void FileTransferClient::beginPick(quintptr ownerWindow, bool supported)
{
    // 主執行緒呼叫：token 在 worker 上讀，避免跨執行緒碰 m_PickToken
    QMetaObject::invokeMethod(this, [this, ownerWindow, supported]() {
        startPickerOnWorker(m_PickToken, ownerWindow, supported);
    }, Qt::QueuedConnection);
}

void FileTransferClient::startPickerOnWorker(const QString &token, quintptr ownerWindow, bool supported)
{
    if (!m_Started || token.isEmpty() || token != m_PickToken) {
        // 主執行緒處理 Open 之前就被取消了（或上一場留在 SDL 佇列裡的 Open）：主執行緒已放開擷取，一律請它恢復
        m_PickUiOpen = false;
        if (m_PickerUiHook) {
            m_PickerUiHook(PickerUiEvent::Close);
        }
        return;
    }
    if (!supported) {
        qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload: picker unsupported in this mode (VR) token=" << redactToken(token);
        onPickResult(token, QString(), QStringLiteral("unsupported"));
        return;
    }
    const QString title = tr("VipleStream — Choose a file to send to the host");
#ifdef Q_OS_WIN
    if (m_PickState) {
        std::lock_guard<std::mutex> lk(m_PickState->mu);
        m_PickState->target = nullptr;  // 上一個（理論上已結束）的結果不再回來
    }
    auto newState = std::make_shared<PickState>();
    newState->target = this;
    setPickState(newState);
    // §REVIEW-1215 R058：遮罩 token
    qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload: opening Windows file dialog token=" << redactToken(token)
                   << "owner=" << (ownerWindow != 0 ? "stream window" : "none");
    try {
        std::thread(&FileTransferClient::runWindowsPicker, m_PickState, token, ownerWindow, title).detach();
    }
    catch (const std::exception &e) {
        qCWarning(lcXfer) << "[VIPLE-XFER] pick_upload: picker thread failed to start:" << e.what();
        setPickState(nullptr);
        onPickResult(token, QString(), QStringLiteral("picker_error"));
    }
#elif defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN)
    Q_UNUSED(ownerWindow);
    Q_UNUSED(title);
    // moonlight-qt 沒有連 QtDBus，xdg-desktop-portal 的 FileChooser 要等 Response 訊號、不好用命令列做；
    // 依序試 zenity、kdialog（非同步，在 worker 的事件迴圈上）
    m_PickCandidate = 0;
    m_PickTokenForProc = token;
    tryNextLinuxPicker();
#else
    Q_UNUSED(ownerWindow);
    Q_UNUSED(title);
    onPickResult(token, QString(), QStringLiteral("no_picker"));
#endif
}

void FileTransferClient::onPickResult(const QString &token, const QString &path, const QString &error)
{
    if (!m_Started || token.isEmpty() || token != m_PickToken) {
        // 已取消（server／熱鍵）或串流結束：結果丟掉
        // §REVIEW-1215 R058：遮罩 token
        qCInfo(lcXfer) << "[VIPLE-XFER] pick result ignored token=" << redactToken(token) << "error=" << error;
        return;
    }
    m_PickToken.clear();
    setPickState(nullptr);
    finishPickUi();

    if (!error.isEmpty()) {
        // §REVIEW-1215 R058：遮罩 token
        qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload ended without a file token=" << redactToken(token) << "error=" << error;
        postFailed(token, error);
        if (error == QStringLiteral("cancelled")) {
            emit statusChanged(tr("File transfer cancelled"));
        }
        else if (error == QStringLiteral("unsupported")) {
            emit statusChanged(tr("Choosing a file to send isn't available in VR"));
        }
        else if (error == QStringLiteral("no_picker")) {
            emit statusChanged(tr("No file picker available on this device (install zenity or kdialog)"));
        }
        else {
            emit statusChanged(tr("File picker failed (%1)").arg(error));
        }
        return;
    }

    QFileInfo fi(path);
    if (!fi.isFile() || !fi.isReadable()) {
        qCWarning(lcXfer) << "[VIPLE-XFER] pick_upload: chosen path is not a readable file";
        // §REVIEW-1215 R058：檔案路徑降為 debug
        qCDebug(lcXfer) << "[VIPLE-XFER] pick_upload unreadable path=" << path;
        postFailed(token, QStringLiteral("src_missing"));
        emit statusChanged(tr("Send failed: %1 (%2)").arg(fi.fileName(), QStringLiteral("src_missing")));
        return;
    }
    if (m_ActiveTransfer) {
        postFailed(token, QStringLiteral("busy"));
        return;
    }
    // server 只接受單一檔名（不含 / \ : * ? " < > | 與控制字元）。這些字元在 Linux 檔名裡是合法的，換成底線
    QString name = fi.fileName();
    static const QString forbidden = QStringLiteral("/\\:*?\"<>|");
    for (QChar &ch : name) {
        if (ch.unicode() < 0x20 || forbidden.contains(ch)) {
            ch = QLatin1Char('_');
        }
    }
    // §REVIEW-1215 R058：token 遮罩、檔名降到 debug
    qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload: user chose a file token=" << redactToken(token)
                   << "size=" << fi.size();
    qCDebug(lcXfer) << "[VIPLE-XFER] pick_upload chosen name=" << name;
    if (m_PickChunkSize > 0) {
        startChunkedUpload(token, fi.absoluteFilePath(), name, m_PickChunkSize);  // §XFER-CHUNK
    }
    else {
        startUpload(token, fi.absoluteFilePath(), name);
    }
}

void FileTransferClient::abortPick(bool notifyServer)
{
    const QString token = m_PickToken;
    if (token.isEmpty()) {
        return;
    }
    // §REVIEW-1215 R058：遮罩 token
    qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload aborted token=" << redactToken(token) << "notifyServer=" << notifyServer;
    m_PickToken.clear();
#ifdef Q_OS_WIN
    if (m_PickState) {
        {
            std::lock_guard<std::mutex> lk(m_PickState->mu);
            m_PickState->abort = true;
            m_PickState->target = nullptr;
        }
        postPickerClose(m_PickState);  // 選檔視窗收到 WM_CLOSE＝取消；還沒建出來的話執行緒開窗前會看到 abort
        setPickState(nullptr);
    }
#else
    killPickProcess();
#endif
    finishPickUi();
    if (notifyServer) {
        QJsonObject obj;
        obj["kind"] = QStringLiteral("canceled");
        obj["token"] = token;
        postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
    }
    emit statusChanged(tr("File transfer cancelled"));
}

void FileTransferClient::setPickState(std::shared_ptr<PickState> state)
{
    std::lock_guard<std::mutex> lk(m_PickStateMu);
    m_PickState = std::move(state);
}

void FileTransferClient::finishPickUi()
{
    if (!m_PickUiOpen) {
        return;
    }
    m_PickUiOpen = false;
    if (m_PickerUiHook) {
        m_PickerUiHook(PickerUiEvent::Close);
    }
}

void FileTransferClient::abortPickerBlocking()
{
#ifdef Q_OS_WIN
    // 主執行緒呼叫（拆串流視窗之前）
    std::shared_ptr<PickState> st;
    // m_PickState 由 worker 改、這裡從主執行緒讀，用 m_PickStateMu 保護（不用 BlockingQueued：worker 正在停的話會死結）
    {
        std::lock_guard<std::mutex> lk(m_PickStateMu);
        st = m_PickState;
    }
    if (!st) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->finished) {
            return;
        }
        st->abort = true;
    }
    qCInfo(lcXfer) << "[VIPLE-XFER] closing the file dialog before the stream window goes away";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(k_PickerAbortWaitMs);
    while (std::chrono::steady_clock::now() < deadline) {
        postPickerClose(st);
        // 選檔視窗的父視窗是串流視窗（屬於這條執行緒）：關窗時會對它 SendMessage（啟用／焦點），
        // 這裡要處理送進來的訊息，否則選檔執行緒卡住、要等到逾時
        MSG msg;
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        std::unique_lock<std::mutex> lk(st->mu);
        if (st->cv.wait_for(lk, std::chrono::milliseconds(50), [&]() { return st->finished; })) {
            return;
        }
    }
    qCWarning(lcXfer) << "[VIPLE-XFER] file dialog did not close within" << k_PickerAbortWaitMs << "ms";
#endif
}

#ifdef Q_OS_WIN
namespace {
BOOL CALLBACK closePickerWindow(HWND hwnd, LPARAM)
{
    if (IsWindowVisible(hwnd)) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    return TRUE;
}
}

void FileTransferClient::postPickerClose(const std::shared_ptr<PickState> &state)
{
    DWORD tid = 0;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        // §REVIEW-1215 R058：執行緒結束後 TID 可能被系統重用，finished 或 threadId==0 時不可再送 WM_CLOSE
        if (state->finished || state->threadId == 0) {
            return;
        }
        tid = static_cast<DWORD>(state->threadId);
    }
    if (tid != 0) {
        EnumThreadWindows(tid, closePickerWindow, 0);
    }
}

void FileTransferClient::runWindowsPicker(std::shared_ptr<PickState> state, QString token,
                                          quintptr ownerWindow, QString title)
{
    {
        std::lock_guard<std::mutex> lk(state->mu);
        state->threadId = GetCurrentThreadId();
    }
    QString path;
    QString error;
    const HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(initHr)) {
        error = QStringLiteral("picker_error");
    }
    else {
        bool aborted;
        {
            std::lock_guard<std::mutex> lk(state->mu);
            aborted = state->abort;
        }
        IFileOpenDialog *dlg = nullptr;
        if (aborted) {
            error = QStringLiteral("cancelled");
        }
        else if (FAILED(CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) ||
                 dlg == nullptr) {
            error = QStringLiteral("no_picker");
        }
        else {
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts))) {
                // 只選一個實體檔案（資料夾不支援）
                dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT);
            }
            dlg->SetTitle(reinterpret_cast<LPCWSTR>(title.utf16()));
            HWND owner = reinterpret_cast<HWND>(ownerWindow);
            if (owner != nullptr && !IsWindow(owner)) {
                owner = nullptr;
            }
            const HRESULT hr = dlg->Show(owner);
            if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                error = QStringLiteral("cancelled");
            }
            else if (FAILED(hr)) {
                error = QStringLiteral("picker_error");
            }
            else {
                IShellItem *item = nullptr;
                PWSTR wpath = nullptr;
                if (SUCCEEDED(dlg->GetResult(&item)) && item != nullptr &&
                        SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &wpath)) && wpath != nullptr) {
                    path = QString::fromWCharArray(wpath);
                    CoTaskMemFree(wpath);
                }
                if (item != nullptr) {
                    item->Release();
                }
                if (path.isEmpty()) {
                    error = QStringLiteral("picker_error");
                }
            }
            dlg->Release();
        }
        CoUninitialize();
    }
    {
        std::lock_guard<std::mutex> lk(state->mu);
        state->finished = true;
        // §REVIEW-1215 R058：與 finished 同鎖清掉 threadId，避免 postPickerClose 再對被重用的 TID 送訊息
        state->threadId = 0;
        if (state->abort && error.isEmpty()) {
            // 中止請求跟使用者按「開啟」撞在一起：當成取消
            path.clear();
            error = QStringLiteral("cancelled");
        }
        if (state->target != nullptr) {
            FileTransferClient *target = state->target;
            QMetaObject::invokeMethod(target, [target, token, path, error]() {
                target->onPickResult(token, path, error);
            }, Qt::QueuedConnection);
        }
    }
    state->cv.notify_all();
}
#else
void FileTransferClient::tryNextLinuxPicker()
{
    const QString token = m_PickTokenForProc;
    if (token.isEmpty() || token != m_PickToken) {
        return;
    }
    const QString title = tr("VipleStream — Choose a file to send to the host");
    QString program;
    QStringList args;
    switch (m_PickCandidate++) {
    case 0:
        program = QStringLiteral("zenity");
        args << QStringLiteral("--file-selection") << (QStringLiteral("--title=") + title);
        break;
    case 1:
        program = QStringLiteral("kdialog");
        args << QStringLiteral("--title") << title << QStringLiteral("--getopenfilename")
             << QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
        break;
    default:
        qCWarning(lcXfer) << "[VIPLE-XFER] pick_upload: no file picker available (tried zenity, kdialog)";
        onPickResult(token, QString(), QStringLiteral("no_picker"));
        return;
    }

    killPickProcess();
    m_PickProc = new QProcess();
    // AppImage 的 AppRun 會設 LD_LIBRARY_PATH、QT_PLUGIN_PATH 指到自己帶的函式庫；外部的 zenity（GTK）／kdialog（系統 Qt）
    // 吃到會載錯版本而開不起來
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const char *var : {"LD_LIBRARY_PATH", "LD_PRELOAD", "QT_PLUGIN_PATH", "QML2_IMPORT_PATH",
                            "QML_IMPORT_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH"}) {
        env.remove(QString::fromLatin1(var));
    }
    m_PickProc->setProcessEnvironment(env);

    QProcess *proc = m_PickProc;
    connect(proc, &QProcess::errorOccurred, this, [this, proc, token, program](QProcess::ProcessError err) {
        if (proc != m_PickProc || err != QProcess::FailedToStart) {
            return;  // 其他錯誤會接著發 finished
        }
        qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload:" << program << "not available, trying the next picker";
        m_PickProc = nullptr;
        proc->disconnect(this);
        proc->deleteLater();
        tryNextLinuxPicker();
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, token, program](int exitCode, QProcess::ExitStatus status) {
                if (proc != m_PickProc) {
                    return;  // 已被 killPickProcess 收掉
                }
                m_PickProc = nullptr;
                const QString out = QString::fromLocal8Bit(proc->readAllStandardOutput()).split(QLatin1Char('\n')).value(0).trimmed();
                proc->deleteLater();
                if (status == QProcess::NormalExit && exitCode == 0 && !out.isEmpty()) {
                    onPickResult(token, out, QString());
                }
                else if (status == QProcess::NormalExit && exitCode == 1) {
                    onPickResult(token, QString(), QStringLiteral("cancelled"));  // 兩者的「取消」都是 1
                }
                else {
                    // 開不起來（沒有 display、版本不合等）：換下一個
                    qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload:" << program << "exited code=" << exitCode
                                   << "status=" << status << ", trying the next picker";
                    tryNextLinuxPicker();
                }
            });
    // §REVIEW-1215 R058：遮罩 token
    qCInfo(lcXfer) << "[VIPLE-XFER] pick_upload: starting" << program << "token=" << redactToken(token);
    proc->start(program, args);
}

void FileTransferClient::killPickProcess()
{
    if (!m_PickProc) {
        return;
    }
    QProcess *p = m_PickProc;
    m_PickProc = nullptr;
    p->disconnect(this);
    p->kill();
    p->waitForFinished(1000);
    delete p;
}
#endif

void FileTransferClient::postResult(const QByteArray &json)
{
    QNetworkRequest req = buildRequest(buildUrl(QStringLiteral("/transfer/result")));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QNetworkReply *reply = m_Nam->post(req, json);
    HostHttp::limitReply(reply, DownloadLimits::kMaxReplyBytes);
    connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);
}

void FileTransferClient::reportProgress(const QString &token,
                                        const QString &direction,
                                        quint64 bytesDone,
                                        quint64 totalBytes)
{
    // 進度也透過 /transfer/result 通知（kind=progress），server side 進度查
    // 詢一律用 /transfer/progress endpoint（query token），所以這裡不一定要發
    // 但為了讓 server log 有 5% 步進紀錄、且 web UI 可以即時追，發出去。
    QJsonObject obj;
    obj["kind"] = QStringLiteral("progress");
    obj["token"] = token;
    obj["direction"] = direction;
    obj["bytes_done"] = static_cast<double>(bytesDone);
    obj["total_bytes"] = static_cast<double>(totalBytes);
    postResult(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

QString FileTransferClient::sanitizeFilename(const QString &raw)
{
    if (raw.isEmpty() || raw.size() > 255) return {};
    if (raw == "." || raw == "..") return {};
    static const QString forbidden = QStringLiteral("/\\:*?\"<>|");
    for (QChar ch : raw) {
        if (ch.unicode() < 0x20) return {};
        if (forbidden.contains(ch)) return {};
    }
#ifdef Q_OS_WIN
    // §REVIEW-1103：CON／NUL／COM1 等保留裝置名（含帶副檔名的形式）在 Windows 開不了檔，先擋掉
    {
        const QString stem = raw.section(QLatin1Char('.'), 0, 0).trimmed().toUpper();
        // §REVIEW-1215 R058：補上 CONIN$／CONOUT$ 與 Windows 視為數字的 ¹²³ 上標變體
        static const QStringList reserved = {
            QStringLiteral("CON"), QStringLiteral("PRN"), QStringLiteral("AUX"), QStringLiteral("NUL"),
            QStringLiteral("CONIN$"), QStringLiteral("CONOUT$"),
            QStringLiteral("COM1"), QStringLiteral("COM2"), QStringLiteral("COM3"), QStringLiteral("COM4"),
            QStringLiteral("COM5"), QStringLiteral("COM6"), QStringLiteral("COM7"), QStringLiteral("COM8"),
            QStringLiteral("COM9"), QStringLiteral("LPT1"), QStringLiteral("LPT2"), QStringLiteral("LPT3"),
            QStringLiteral("LPT4"), QStringLiteral("LPT5"), QStringLiteral("LPT6"), QStringLiteral("LPT7"),
            QStringLiteral("LPT8"), QStringLiteral("LPT9"),
            QStringLiteral("COM") + QChar(0x00B9), QStringLiteral("COM") + QChar(0x00B2),
            QStringLiteral("COM") + QChar(0x00B3), QStringLiteral("LPT") + QChar(0x00B9),
            QStringLiteral("LPT") + QChar(0x00B2), QStringLiteral("LPT") + QChar(0x00B3),
        };
        if (reserved.contains(stem)) return {};
        if (raw.endsWith(QLatin1Char('.')) || raw.endsWith(QLatin1Char(' '))) return {};
    }
#endif
    return raw;
}

QString FileTransferClient::downloadsDir()
{
    QString dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (dir.isEmpty()) {
        dir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation) + "/Downloads";
    }
    QDir().mkpath(dir);
    return dir;
}


