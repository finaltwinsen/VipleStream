#include "logdrop.h"
#include "logdrop_policy.h"
#include "logdrop_exitmark.h"  // §LOGFIX-1215 LD-042

#include "cli/commandlineparser.h"
#include "logredactor.h"
#include "logunavailable.h"  // §LOGFIX-1215 LD-042
#include "path.h"
#include "sfenv.h"
#include "version_string.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QSettings>
#include <QSysInfo>
#include <QEvent>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>
#include <vector>

#if defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <errno.h>
#include <signal.h>
#include <stdio.h>  // rename()
#include <unistd.h>
#endif

// 補送函式在匿名命名空間，要讀同意與是否正在結束，不能直接碰私有欄位。
struct LogDropSpoolOps {
    static bool allowed(LogDrop* owner);
    static bool shuttingDown(LogDrop* owner);
    static uint32_t consentGeneration(LogDrop* owner);
    static void noteSuccess(LogDrop* owner, const QString& code);
};

bool LogDropSpoolOps::allowed(LogDrop* owner)
{
    return owner != nullptr && owner->autoEnabled();
}

bool LogDropSpoolOps::shuttingDown(LogDrop* owner)
{
    return owner != nullptr && owner->m_Shutdown.load();
}

uint32_t LogDropSpoolOps::consentGeneration(LogDrop* owner)
{
    return owner != nullptr ? owner->m_ConsentGen.load(std::memory_order_acquire) : 0;
}

void LogDropSpoolOps::noteSuccess(LogDrop* owner, const QString& code)
{
    if (owner != nullptr) {
        owner->finishUpload(false, true, code, QString());
    }
}

namespace {

// §LOGDROP：網址空著就整段關掉。目前與 Android、server 同一支收件端。
const char kEndpoint[] = "https://script.google.com/macros/s/AKfycbzaTG_jii7H8485RNs9YRigKwT29F4RnA8wsLFQDGRPdiRVkt2dVMHiea56GNcJehu75w/exec";
const char kAlphabet[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
constexpr int kInstallIdLength = 8;
constexpr qint64 kTriggerGapMs = 10LL * 60LL * 1000LL;
constexpr int kDailyLimit = 8;
constexpr qint64 kLogTailBytes = 4LL * 1024LL * 1024LL;
// §LOGDROP-1127：串流結束只送最後 512 KB（crash 與手動上傳維持 4 MB）。
constexpr qint64 kSessionEndTailBytes = 512LL * 1024LL;
// §LOGDROP-1127：摘要要的解析度／編碼／要求幀率在開場，只多讀檔頭。
constexpr qint64 kSummaryHeadBytes = 256LL * 1024LL;
constexpr int kNoteLimit = 2000;

std::atomic<LogDrop*> g_Instance {nullptr};

struct UploadResult {
    bool ok = false;
    QString code;
    QString error;
};

UploadResult failure(const QString& error)
{
    UploadResult result;
    result.error = error;
    return result;
}

QString clipText(const QString& value, int max)
{
    if (value.size() <= max) {
        return value;
    }
    int end = max;
    // §LOGDROP：裁在代理對中間，收件端的 JSON 會壞掉。
    if (end > 0 && value.at(end - 1).isHighSurrogate()) {
        --end;
    }
    return value.left(end);
}

QString safeToken(const QString& value)
{
    QString out;
    for (int i = 0; i < value.size() && out.size() < 32; ++i) {
        const ushort u = value.at(i).unicode();
        if ((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '-') {
            out.append(value.at(i));
        }
    }
    return out;
}

QString localDay(qint64 nowMs)
{
    return QDateTime::fromMSecsSinceEpoch(nowMs).toString(QStringLiteral("yyyy-MM-dd"));
}

bool isInstallId(const QString& value)
{
    if (value.size() != kInstallIdLength) {
        return false;
    }
    const QString alphabet = QString::fromLatin1(kAlphabet);
    for (int i = 0; i < value.size(); ++i) {
        if (!alphabet.contains(value.at(i))) {
            return false;
        }
    }
    return true;
}

QString newInstallId()
{
    QString out;
    out.reserve(kInstallIdLength);
    const int alphabetLength = int(sizeof(kAlphabet) - 1);
    for (int i = 0; i < kInstallIdLength; ++i) {
        const int index = QRandomGenerator::system()->bounded(alphabetLength);
        out.append(QLatin1Char(kAlphabet[index]));
    }
    return out;
}

QString platformSource()
{
#if defined(Q_OS_WIN)
    return QStringLiteral("qt-windows");
#elif defined(Q_OS_ANDROID)
    return QStringLiteral("qt-android");
#elif defined(Q_OS_LINUX)
    // §LOGDROP：Frame 與一般 Linux 是同一份程式，用執行期的 os-release 分開，不要靠編譯巨集。
    if (SfEnv::isSteamFrame()) {
        return QStringLiteral("qt-steamframe");
    }
    return QStringLiteral("qt-linux");
#elif defined(Q_OS_DARWIN)
    return QStringLiteral("qt-macos");
#else
    return QStringLiteral("qt-other");
#endif
}

bool processAlive(qint64 pid)
{
    if (pid <= 0) {
        return false;
    }
#if defined(Q_OS_WIN)
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (handle == nullptr) {
        // §REVIEW-1215 R046：不修——開不了一律當死亡。重開機後舊 PID 常被系統服務拿走，一般權限開它就是拒絕存取；
        // 把拒絕存取當存活會讓那一次的當機報告送不出去、claim 檔一直不回收。本程式的各行程都是同一個使用者與權限。
        return false;
    }
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(handle, &code) && code == STILL_ACTIVE;
    CloseHandle(handle);
    return alive;
#else
    if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
    }
#ifdef Q_OS_ANDROID
    // §LOGFIX-1215 LD-042：Android 每個 app 一個 uid，我們自己的行程一定送得到訊號。EPERM 表示那個 pid 已經被
    // 別的 app 拿去用，原本的行程早就不在了；當成活著的話，過期標記會一直留著、判定永遠出不來
    return false;
#else
    return errno == EPERM;
#endif
#endif
}

QString ownMarkerName()
{
    return QStringLiteral("logdrop_running.") + QString::number(QCoreApplication::applicationPid());
}

quint32 gzipCrc32(const QByteArray& data)
{
    static const auto table = []() {
        std::array<quint32, 256> built {};
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            built[i] = c;
        }
        return built;
    }();
    quint32 c = 0xFFFFFFFFu;
    const auto* bytes = reinterpret_cast<const uchar*>(data.constData());
    for (int i = 0; i < data.size(); ++i) {
        c = table[(c ^ bytes[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

void appendLe32(QByteArray& out, quint32 value)
{
    out.append(char(value & 0xFF));
    out.append(char((value >> 8) & 0xFF));
    out.append(char((value >> 16) & 0xFF));
    out.append(char((value >> 24) & 0xFF));
}

// §LOGDROP：qCompress 是 zlib 包裝加 4 byte 長度，不是 gzip。收件端只解 gzip。
// 專案沒有 zlib.h，所以拿掉 zlib 標頭與 Adler32，補上 gzip 標頭與 CRC32。
QByteArray gzipEncode(const QByteArray& plain, bool* ok)
{
    *ok = false;
    if (plain.isEmpty()) {
        static const char kEmpty[] = {
            '\x1f', '\x8b', '\x08', '\x00', '\x00', '\x00', '\x00', '\x00', '\x00', '\xff',
            '\x03', '\x00',
            '\x00', '\x00', '\x00', '\x00',
            '\x00', '\x00', '\x00', '\x00'
        };
        *ok = true;
        return QByteArray(kEmpty, int(sizeof(kEmpty)));
    }
    const QByteArray wrapped = qCompress(plain);
    if (wrapped.size() < 10) {
        return QByteArray();
    }
    const auto* bytes = reinterpret_cast<const uchar*>(wrapped.constData());
    const quint32 declared = (quint32(bytes[0]) << 24) | (quint32(bytes[1]) << 16)
            | (quint32(bytes[2]) << 8) | quint32(bytes[3]);
    if (declared != quint32(plain.size())) {
        return QByteArray();
    }
    const uchar cmf = bytes[4];
    const uchar flg = bytes[5];
    if ((cmf & 0x0F) != 8 || (flg & 0x20) != 0) {
        return QByteArray();
    }
    if (((int(cmf) << 8) | int(flg)) % 31 != 0) {
        return QByteArray();
    }
    const int deflateLen = wrapped.size() - 4 - 2 - 4;
    if (deflateLen <= 0) {
        return QByteArray();
    }
    QByteArray gzip;
    gzip.reserve(10 + deflateLen + 8);
    gzip.append('\x1f');
    gzip.append('\x8b');
    gzip.append('\x08');
    gzip.append('\x00');
    gzip.append('\x00');
    gzip.append('\x00');
    gzip.append('\x00');
    gzip.append('\x00');
    gzip.append('\x00');
    gzip.append('\xff');
    gzip.append(wrapped.constData() + 6, deflateLen);
    appendLe32(gzip, gzipCrc32(plain));
    appendLe32(gzip, quint32(plain.size()));
    *ok = true;
    return gzip;
}

void logBad(int status, const QString& raw)
{
    QString body = raw;
    if (body.size() > 200) {
        body.truncate(200);
    }
    body.replace(QLatin1Char('\n'), QLatin1Char(' '));
    body.replace(QLatin1Char('\r'), QLatin1Char(' '));
    qWarning().nospace() << "[VIPLE-LOGDROP] bad_response http=" << status << " body=" << body;
}

UploadResult incomplete(bool hasStatus, int status, const QString& raw)
{
    if (!hasStatus || status < 200 || status >= 300) {
        if (!hasStatus || status == 0) {
            return failure(QStringLiteral("network"));
        }
        qWarning().nospace() << "[VIPLE-LOGDROP] http_" << status;
        return failure(QStringLiteral("http_") + QString::number(status));
    }
    logBad(status, raw);
    return failure(QStringLiteral("bad_response"));
}

UploadResult interpret(bool hasStatus, int status, const QString& raw)
{
    const QString body = raw.trimmed();
    if (body.isEmpty()) {
        return incomplete(hasStatus, status, raw);
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        logBad(hasStatus ? status : 0, raw);
        return failure(QStringLiteral("bad_response"));
    }
    const QJsonObject json = document.object();
    const QJsonValue okValue = json.value(QStringLiteral("ok"));
    if (!okValue.isBool()) {
        return incomplete(hasStatus, status, raw);
    }
    if (okValue.toBool()) {
        const QJsonValue codeValue = json.value(QStringLiteral("code"));
        if (codeValue.isUndefined() || codeValue.isNull()) {
            return incomplete(hasStatus, status, raw);
        }
        const QString code = clipText(codeValue.toString(), 64);
        if (code.isEmpty()) {
            return incomplete(hasStatus, status, raw);
        }
        UploadResult result;
        result.ok = true;
        result.code = code;
        return result;
    }
    const QJsonValue errorValue = json.value(QStringLiteral("error"));
    if (errorValue.isUndefined() || errorValue.isNull()) {
        return incomplete(hasStatus, status, raw);
    }
    const QString error = clipText(errorValue.toString(), 200);
    if (error.isEmpty()) {
        return incomplete(hasStatus, status, raw);
    }
    return failure(error);
}

UploadResult postBody(const QByteArray& body, LogDrop* owner, bool requireConsent, uint32_t consentGen)
{
    const QString devUrl = GlobalCommandLineParser::devLogdropUrl();
    const QString targetUrl = devUrl.isEmpty() ? QString::fromLatin1(kEndpoint) : devUrl;
    QNetworkAccessManager nam;
    // §LOGDROP：doPost 先 302。只設在 request 上時，Qt 6 的 manager 預設可能不跟。跟了之後 302／303 會改成 GET。
    nam.setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkRequest request{QUrl(targetUrl)};
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(120000);
    QNetworkReply* reply = nam.post(request, body);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    bool aborted = false;
    QString abortReason;
    const auto checkAbort = [&]() {
        if (aborted) {
            return;
        }
        if (requireConsent &&
                 (LogDropSpoolOps::consentGeneration(owner) != consentGen || !LogDropSpoolOps::allowed(owner))) {
            aborted = true;
            abortReason = QStringLiteral("consent");
        }
        if (aborted) {
            reply->abort();
        }
    };
    QTimer abortTimer;
    if (owner != nullptr && requireConsent) {
        // §REVIEW-1215 R046：封鎖在 QEventLoop 期間定期檢查同意世代，撤銷了就 abort 進行中的請求
        QObject::connect(&abortTimer, &QTimer::timeout, &loop, checkAbort);
        abortTimer.start(100);
        checkAbort();
    }
    if (!aborted) {
        loop.exec();
    }
    abortTimer.stop();
    if (aborted) {
        delete reply;
        return failure(abortReason);
    }
    const QVariant statusValue = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
    const bool hasStatus = statusValue.isValid();
    const int status = statusValue.toInt();
    const QByteArray raw = reply->readAll();
    const int networkError = int(reply->error());
    const bool transportFailed = reply->error() != QNetworkReply::NoError;
    delete reply;
    if (transportFailed && !hasStatus) {
        qWarning().nospace() << "[VIPLE-LOGDROP] network error=" << networkError;
        return failure(QStringLiteral("network"));
    }
    return interpret(hasStatus, status, QString::fromUtf8(raw));
}

// LD-005：標記檔裡記的 log 檔名只接受 VipleStream-<數字>.log，不帶路徑
bool plainLogName(const QString& name)
{
    if (!name.startsWith(QStringLiteral("VipleStream-")) || !name.endsWith(QStringLiteral(".log")) || name.size() > 64) {
        return false;
    }
    for (const QChar c : name) {
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c == QLatin1Char(':')) {
            return false;
        }
    }
    return true;
}

QString previousLogPath(const QStringList& preferred)
{
    // §LOGDROP：QDir::Time 哪個新哪個舊跟版本有關。crash 要修改時間最新、且不是這次行程的那份。
    // LD-005（2026-11-30）：VR 介面和串流子行程會同時活著，「最新的另一份」可能是還在跑的那個行程的 log。
    // 留下標記的行程有記自己的 log 檔名時，只在那幾份裡挑。
    const QString current = QFileInfo(vipleCurrentLogFilePath()).absoluteFilePath();
    const QFileInfoList files = QDir(Path::getLogDir()).entryInfoList(
            QStringList(QStringLiteral("VipleStream-*.log")),
            QDir::Files | QDir::NoSymLinks);
    bool anyPreferred = false;
    for (const QFileInfo& info : files) {
        if (preferred.contains(info.fileName()) && info.absoluteFilePath() != current) {
            anyPreferred = true;
            break;
        }
    }
    QString bestPath;
    QDateTime bestTime;
    for (const QFileInfo& info : files) {
        if (!current.isEmpty() && info.absoluteFilePath() == current) {
            continue;
        }
        if (anyPreferred && !preferred.contains(info.fileName())) {
            continue;
        }
        const QDateTime modified = info.lastModified();
        if (bestPath.isEmpty() || modified > bestTime) {
            bestPath = info.absoluteFilePath();
            bestTime = modified;
        }
    }
    return bestPath;
}

QString readTail(const QString& path, bool previous, qint64 maxBytes)
{
    // §LOGFIX-1215 LD-042：讀不到時寫明原因（固定字串，不帶路徑與系統錯誤訊息）。原本每一種都只有一行
    // 「log unavailable」，Qt 版 Android（不寫檔）與 Windows（stderr 被重導向）的報告看不出差別。
    const LogUnavailable::FileLogState state = LogUnavailable::stateFromInt(vipleLogFileState());
    auto unavailable = [previous, state](LogUnavailable::ReadFailure failure) {
        qInfo("[VIPLE-LOGDROP] %s log unavailable reason=%s", previous ? "previous" : "current",
              LogUnavailable::reasonCode(previous, state, failure));
        return QString::fromStdString(LogUnavailable::line(previous, state, failure));
    };
    if (path.isEmpty()) {
        return unavailable(LogUnavailable::ReadFailure::NoPath);
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return unavailable(file.exists() ? LogUnavailable::ReadFailure::OpenFailed
                                         : LogUnavailable::ReadFailure::Missing);
    }
    const qint64 size = file.size();
    bool truncated = false;
    if (size > maxBytes) {
        if (!file.seek(size - maxBytes)) {
            return unavailable(LogUnavailable::ReadFailure::SeekFailed);
        }
        truncated = true;
    }
    const QByteArray bytes = file.readAll();
    QString text = QString::fromUtf8(bytes);
    // §LOGDROP：切在擷取上限邊界可能切到半個字或半行，從下一個換行才是完整的一行。
    if (truncated) {
        const int newline = text.indexOf(QLatin1Char('\n'));
        if (newline >= 0 && newline + 1 < text.size()) {
            text = text.mid(newline + 1);
        }
    }
    return text;
}

QString readHead(const QString& path, qint64 maxBytes)
{
    if (path.isEmpty()) {
        return QString();
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }
    QString text = QString::fromUtf8(file.read(maxBytes));
    const int newline = text.lastIndexOf(QLatin1Char('\n'));
    if (newline >= 0 && newline + 1 < text.size()) {
        text.truncate(newline + 1);
    }
    return text;
}

// LD-005：log 內容的版本（`Current Moonlight version: X`）。檔尾最後一個優先；長 log 的檔尾看不到開頭的版本行，
// 這時退回檔頭第一個。都找不到回空字串。
QString versionAfter(const QString& text, int at)
{
    int p = at;
    if (p < text.size() && text.at(p) == QLatin1Char('"')) {
        ++p;
    }
    QString out;
    while (p < text.size() && out.size() < 32 && (text.at(p).isDigit() || text.at(p) == QLatin1Char('.'))) {
        out.append(text.at(p));
        ++p;
    }
    return out;
}

QString logContentVersion(const QString& head, const QString& tail)
{
    const QString tag = QStringLiteral("Current Moonlight version: ");
    int at = tail.lastIndexOf(tag);
    if (at >= 0) {
        const QString v = versionAfter(tail, at + tag.size());
        if (!v.isEmpty()) {
            return v;
        }
    }
    at = head.indexOf(tag);
    return at >= 0 ? versionAfter(head, at + tag.size()) : QString();
}

QString clippedToken(const QString& value, const QString& allowed, int max)
{
    QString out;
    for (int i = 0; i < value.size() && out.size() < max; ++i) {
        if (allowed.contains(value.at(i))) {
            out.append(value.at(i));
        }
    }
    return out;
}

// §LOGDROP-1127：`# summary:` 只用 log 裡固定格式的數字與代碼，不搬自由文字；欄位找不到就省略。
// head 給開場的解析度／編碼／要求幀率，body 給最近的取樣；只有 body 的 fps 樣本會計入平均，
// 兩段重疊時才不會把同一個樣本算兩次。
static void scanSummary(const QString& text, bool countSamples,
                        QString& res, QString& requestedFps, QString& codec, QString& audio, qint64& netReceived, qint64& netDropped,
                        double& fpsSum, int& fpsCount, QString& srvCap)
{
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString& line : lines) {
        if (line.contains(QLatin1String("[VIPLE-SESSION]"))) {
            const QString fpsMarker = QStringLiteral("fps=");
            int p = line.indexOf(fpsMarker);
            if (p >= 0) {
                int e = p + fpsMarker.size();
                while (e < line.size() && (line.at(e).isDigit() || line.at(e) == QLatin1Char('.'))) {
                    ++e;
                }
                requestedFps = clippedToken(line.mid(p + fpsMarker.size(), e - p - fpsMarker.size()),
                                            QStringLiteral("0123456789."), 8);
            }
            const QString codecMarker = QStringLiteral("codecs=0x");
            p = line.indexOf(codecMarker);
            if (p >= 0) {
                int e = p + codecMarker.size();
                while (e < line.size() && line.at(e).isLetterOrNumber()) {
                    ++e;
                }
                bool ok = false;
                const uint mask = line.mid(p + codecMarker.size(), e - p - codecMarker.size()).toUInt(&ok, 16);
                if (ok) {
                    // 遮罩定義與 MoonBridge.VIDEO_FORMAT_MASK_* 相同。
                    if ((mask & 0x00F00000u) != 0) {
                        codec = QStringLiteral("pyrowave");
                    }
                    else if ((mask & 0x000Fu) != 0) {
                        codec = QStringLiteral("h264");
                    }
                    else if ((mask & 0x0F00u) != 0) {
                        codec = QStringLiteral("h265");
                    }
                    else if ((mask & 0xF000u) != 0) {
                        codec = QStringLiteral("av1");
                    }
                }
            }
        }
        const QString resMarker = QStringLiteral("desktop resolution: ");
        int p = line.indexOf(resMarker);
        if (p >= 0) {
            int e = p + resMarker.size();
            int separators = 0;
            while (e < line.size()) {
                const QChar c = line.at(e);
                if (c == QLatin1Char('x')) {
                    if (separators >= 1) {
                        break;
                    }
                    ++separators;
                }
                else if (!c.isDigit()) {
                    break;
                }
                ++e;
            }
            res = clippedToken(line.mid(p + resMarker.size(), e - p - resMarker.size()),
                               QStringLiteral("0123456789x"), 16);
        }
        if (countSamples && line.contains(QLatin1String("[VIPLE-2D-PERF]"))) {
            const QString fpsMarker = QStringLiteral("fps=");
            int q = line.indexOf(fpsMarker);
            if (q >= 0) {
                int e = q + fpsMarker.size();
                while (e < line.size() && (line.at(e).isDigit() || line.at(e) == QLatin1Char('.'))) {
                    ++e;
                }
                bool ok = false;
                const double value = line.mid(q + fpsMarker.size(), e - q - fpsMarker.size()).toDouble(&ok);
                if (ok && value > 0.0) {
                    fpsSum += value;
                    ++fpsCount;
                }
            }
        }
        const QString audioMarker = QStringLiteral("server audio status ");
        p = line.indexOf(audioMarker);
        if (p >= 0) {
            p += audioMarker.size();
            if (p < line.size()) {
                const QChar status = line.at(p);
                if (status == QLatin1Char('0') || status == QLatin1Char('2')) {
                    audio = QStringLiteral("ok");
                }
                else if (status == QLatin1Char('1')) {
                    audio = QStringLiteral("stalled");
                }
                else if (status == QLatin1Char('3')) {
                    audio = QStringLiteral("none");
                }
            }
        }
        // §SRV-LIMIT（2026-12-13）：server 的擷取／編碼判定（common-c 收到 0x5511、判定變了才記的那一行）。
        // 有過非正常的判定就留最後一個非正常的（content_slow＝主機上的新畫面不足、encode_slow／host_stall＝主機慢），
        // 整場都正常才是 ok／ok_dup。匿名 log 的 SERVER_LIMITED 靠這個分開「遊戲本身慢」與「主機跟不上」。
        const QString srvCapMarker = QStringLiteral("[VIPLE-SRV-CAP] verdict=");
        p = line.indexOf(srvCapMarker);
        if (p >= 0) {
            int e = p + srvCapMarker.size();
            while (e < line.size() && (line.at(e).isLower() || line.at(e) == QLatin1Char('_'))) {
                ++e;
            }
            const QString verdict = clippedToken(line.mid(p + srvCapMarker.size(), e - p - srvCapMarker.size()),
                                                 QStringLiteral("abcdefghijklmnopqrstuvwxyz_"), 16);
            const auto isOk = [](const QString& v) {
                return v == QLatin1String("ok") || v == QLatin1String("ok_dup") || v == QLatin1String("unknown");
            };
            if (!verdict.isEmpty() && (!isOk(verdict) || srvCap.isEmpty() || isOk(srvCap))) {
                srvCap = verdict;
            }
        }
        // 丟包率（2026-11-28 更正）：原本取 log 裡最後一個 `loss=N%`，那其實是 [VIPLE-MPQUIC] 路徑行的上行（client→host）
        // 短視窗丟失比例（例：7 個裡掉 3 個＝42.9%），外部報告因此出現 loss=45.5% 但影像一格都沒掉。
        // 改成影像的實際丟幀：[VIPLE-NET10] 每 10 秒的 received／networkDropped 累加。
        if (countSamples && line.contains(QLatin1String("[VIPLE-NET10]"))) {
            const auto field = [&line](const QString& key) -> qint64 {
                const int at = line.indexOf(key);
                if (at < 0) {
                    return -1;
                }
                int e = at + key.size();
                while (e < line.size() && line.at(e).isDigit()) {
                    ++e;
                }
                bool ok = false;
                const qint64 v = line.mid(at + key.size(), e - at - key.size()).toLongLong(&ok);
                return ok ? v : -1;
            };
            const qint64 rx = field(QStringLiteral(" received="));
            const qint64 drop = field(QStringLiteral(" networkDropped="));
            if (rx >= 0 && drop >= 0) {
                netReceived += rx;
                netDropped += drop;
            }
        }
    }
}

QString summarizeLog(const QString& head, const QString& body, bool sessionEnd)
{
    QString res;
    QString requestedFps;
    QString codec;
    QString audio;
    qint64 netReceived = 0;
    qint64 netDropped = 0;
    double fpsSum = 0.0;
    int fpsCount = 0;
    QString srvCap;
    scanSummary(head, false, res, requestedFps, codec, audio, netReceived, netDropped, fpsSum, fpsCount, srvCap);
    scanSummary(body, true, res, requestedFps, codec, audio, netReceived, netDropped, fpsSum, fpsCount, srvCap);

    QStringList parts;
    if (sessionEnd) {
        // 串流結束一定有一場（client 端的 log 沒有 server 的 CLIENT CONNECTED 可以數）。
        parts.append(QStringLiteral("sessions=1"));
    }
    if (!res.isEmpty()) {
        QString value = QStringLiteral("res=") + res;
        if (!requestedFps.isEmpty()) {
            value += QLatin1Char('@') + requestedFps;
        }
        parts.append(value);
    }
    if (!codec.isEmpty()) {
        parts.append(QStringLiteral("codec=") + codec);
    }
    if (fpsCount > 0) {
        parts.append(QStringLiteral("avgFps=") + QString::number(fpsSum / fpsCount, 'f', 1));
    }
    if (netReceived + netDropped > 0) {
        parts.append(QStringLiteral("loss=")
                     + QString::number(100.0 * static_cast<double>(netDropped) / static_cast<double>(netReceived + netDropped), 'f', 2)
                     + QLatin1Char('%'));
    }
    if (!audio.isEmpty()) {
        parts.append(QStringLiteral("audio=") + audio);
    }
    if (!srvCap.isEmpty()) {
        parts.append(QStringLiteral("srvCap=") + srvCap);
    }
    return parts.join(QLatin1Char(' '));
}

// §LOGDROP-1127：當機處理常式把 `.dmp` 檔名寫進 log（只有檔名、沒有使用者路徑）。下次上傳從上一輪的
// log 抓出來，不另外存狀態檔。
QString crashDumpName(const QString& text)
{
    const QString marker = QStringLiteral("Minidump written to:");
    const int p = text.lastIndexOf(marker);
    if (p < 0) {
        return QString();
    }
    const int begin = p + marker.size();
    int end = text.indexOf(QLatin1Char('\n'), begin);
    if (end < 0) {
        end = text.size();
    }
    QString name = QFileInfo(text.mid(begin, end - begin).trimmed()).fileName();
    if (name.size() < 5 || name.size() > 64 || !name.endsWith(QLatin1String(".dmp"))) {
        return QString();
    }
    for (int i = 0; i < name.size(); ++i) {
        const QChar c = name.at(i);
        if (!c.isLetterOrNumber() && c != QLatin1Char('.') && c != QLatin1Char('_') && c != QLatin1Char('-')) {
            return QString();
        }
    }
    return name;
}

QStringList savedComputerNames()
{
    // §LOGDROP：ComputerManager 是 QML 單例，上傳執行緒拿不到。已存名稱在 QSettings 的 hosts 陣列。
    QStringList names;
    QSettings settings;
    int count = settings.beginReadArray(QStringLiteral("hostsbackup"));
    if (count == 0) {
        settings.endArray();
        count = settings.beginReadArray(QStringLiteral("hosts"));
    }
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        const QString name = settings.value(QStringLiteral("hostname")).toString();
        if (!name.isEmpty()) {
            names.append(name);
        }
    }
    settings.endArray();
    return names;
}

QStringList collectSecrets()
{
    QStringList secrets = savedComputerNames();
    const QString host = QSysInfo::machineHostName();
    if (!host.isEmpty()) {
        secrets.append(host);
    }
    const QString userName = qEnvironmentVariable("USERNAME");
    const QString user = qEnvironmentVariable("USER");
    if (!userName.isEmpty()) {
        secrets.append(userName);
    }
    if (!user.isEmpty() && user.compare(userName, Qt::CaseInsensitive) != 0) {
        secrets.append(user);
    }
    // §REVIEW-1127 qt_ui #13：設定檔目錄的名稱可能和 USERNAME 不同（改過帳號名稱、Microsoft 帳號）
    const QString homeName = QDir::home().dirName();
    if (!homeName.isEmpty() && homeName.compare(userName, Qt::CaseInsensitive) != 0 &&
            homeName.compare(user, Qt::CaseInsensitive) != 0) {
        secrets.append(homeName);
    }
    return secrets;
}

// spool 放在標記檔旁邊。Linux／Flatpak 的 log 目錄是 CacheLocation，沙箱可寫。
// Windows 的標記本來就在暫存目錄，重開機可能被清掉；不另外搬標記。
QString spoolDirPath()
{
    return QDir(Path::getLogDir()).filePath(QStringLiteral("logdrop_spool"));
}

QMutex g_SpoolMu;
std::atomic<bool> g_FlushRunning {false};

QString isoUtc(qint64 ms)
{
    return QDateTime::fromMSecsSinceEpoch(ms).toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
}

QString logLabel(const QString& value)
{
    QString out;
    for (int i = 0; i < value.size() && out.size() < 80; ++i) {
        const ushort u = value.at(i).unicode();
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_' || u == '-') {
            out.append(QChar(u));
        }
    }
    if (out.isEmpty()) {
        return QStringLiteral("-");
    }
    return out;
}

QString applyRetryLine(const QString& text, int attempts, const QString& iso)
{
    const QByteArray utf8 = text.toUtf8();
    const QByteArray isoUtf8 = iso.toUtf8();
    const std::string updated = logdrop_policy::with_retry_line(
            std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
            attempts,
            std::string_view(isoUtf8.constData(), static_cast<std::size_t>(isoUtf8.size())));
    return QString::fromUtf8(updated.data(), static_cast<int>(updated.size()));
}

struct SpoolMeta {
    QString trigger;
    QString created;
    qint64 createdMs = 0;
    QString appVersion;
    QString note;
    int attempts = 0;
    qint64 nextMs = 0;
    bool hold = false;
    QString source;
    QString device;
    QString installId;
    QString encoding = QStringLiteral("text");
    QString payload;
};

struct StoredSpool {
    bool ok = false;
    bool kept = true;
    QString stem;
    QString claimPath;
    QString readyPath;
    qint64 bytes = 0;
};

struct ListedSpool {
    logdrop_policy::parsed_name name;
    QString path;
    qint64 bytes = 0;
};

bool writeBytes(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    if (file.write(bytes) != bytes.size() || !file.flush()) {
        file.close();
        QFile::remove(path);
        return false;
    }
    // 當機迴圈可能在寫完立刻再死。QFile::flush 不一定下到磁碟。
    if (file.handle() >= 0) {
#if defined(Q_OS_WIN)
        _commit(static_cast<int>(file.handle()));
#else
        ::fsync(static_cast<int>(file.handle()));
#endif
    }
    file.close();
    return true;
}

QByteArray packRecord(const SpoolMeta& meta)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("trigger"), meta.trigger);
    obj.insert(QStringLiteral("created"), meta.created);
    obj.insert(QStringLiteral("created_ms"), static_cast<double>(meta.createdMs));
    obj.insert(QStringLiteral("app_version"), meta.appVersion);
    obj.insert(QStringLiteral("note"), meta.note);
    obj.insert(QStringLiteral("attempts"), meta.attempts);
    obj.insert(QStringLiteral("next_ms"), static_cast<double>(meta.nextMs));
    obj.insert(QStringLiteral("hold"), meta.hold);
    obj.insert(QStringLiteral("source"), meta.source);
    obj.insert(QStringLiteral("device"), meta.device);
    obj.insert(QStringLiteral("install_id"), meta.installId);
    obj.insert(QStringLiteral("encoding"), meta.encoding.isEmpty() ? QStringLiteral("text") : meta.encoding);
    obj.insert(QStringLiteral("payload"), meta.payload);
    const QByteArray json = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    if (json.isEmpty()) {
        return {};
    }
    // Qt 沒有 gzip 解壓。補送要在本文插一行，所以 spool 存遮過的文字，外層用 qCompress。
    // 送出時才 gzipEncode。檔案裡沒有未遮罩的 log。
    return qCompress(json);
}

bool unpackRecord(const QByteArray& packed, SpoolMeta& meta)
{
    QByteArray json = qUncompress(packed);
    if (json.isEmpty() && !packed.isEmpty() && packed.at(0) == '{') {
        json = packed;
    }
    if (json.isEmpty()) {
        return false;
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }
    const QJsonObject obj = doc.object();
    const QJsonValue payload = obj.value(QStringLiteral("payload"));
    if (!payload.isString()) {
        return false;
    }
    const QString encoding = obj.value(QStringLiteral("encoding")).toString();
    if (encoding != QLatin1String("text") && encoding != QLatin1String("gzip-base64")) {
        return false;
    }
    meta.trigger = obj.value(QStringLiteral("trigger")).toString();
    meta.created = obj.value(QStringLiteral("created")).toString();
    meta.createdMs = static_cast<qint64>(obj.value(QStringLiteral("created_ms")).toDouble());
    meta.appVersion = obj.value(QStringLiteral("app_version")).toString();
    meta.note = obj.value(QStringLiteral("note")).toString();
    meta.attempts = obj.value(QStringLiteral("attempts")).toInt();
    if (meta.attempts < 0) {
        meta.attempts = 0;
    }
    meta.nextMs = static_cast<qint64>(obj.value(QStringLiteral("next_ms")).toDouble());
    meta.hold = obj.value(QStringLiteral("hold")).toBool(false);
    meta.source = obj.value(QStringLiteral("source")).toString();
    meta.device = obj.value(QStringLiteral("device")).toString();
    meta.installId = obj.value(QStringLiteral("install_id")).toString();
    meta.encoding = encoding;
    meta.payload = payload.toString();
    return true;
}

std::vector<ListedSpool> listSpoolFiles()
{
    std::vector<ListedSpool> out;
    QDir dir(spoolDirPath());
    if (!dir.exists()) {
        return out;
    }
    const QStringList names = dir.entryList(QDir::Files | QDir::NoSymLinks);
    for (const QString& name : names) {
        const QByteArray raw = name.toLatin1();
        if (raw.isEmpty()) {
            continue;
        }
        auto parsed = logdrop_policy::parse_spool_filename(
                std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())));
        if (!parsed.ok) {
            continue;
        }
        ListedSpool row;
        row.path = dir.filePath(name);
        row.bytes = QFileInfo(row.path).size();
        if (row.bytes < 0) {
            row.bytes = 0;
        }
        row.name = std::move(parsed);
        out.push_back(std::move(row));
    }
    return out;
}

// 呼叫端已持有 g_SpoolMu。認領中的檔不刪，但數量與位元組算進上限。
void retainFilesUnlocked()
{
    const auto files = listSpoolFiles();
    int claimCount = 0;
    std::int64_t claimBytes = 0;
    std::vector<logdrop_policy::spool_entry> ready;
    struct Ref {
        int id;
        QString path;
    };
    std::vector<Ref> refs;
    int nextId = 1;
    for (const auto& file : files) {
        if (file.name.tmp) {
            if (!processAlive(file.name.pid) && QFile::remove(file.path)) {
                qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=tmp";
            }
            continue;
        }
        if (file.name.claim) {
            ++claimCount;
            claimBytes += file.bytes;
            continue;
        }
        logdrop_policy::spool_entry entry;
        entry.id = nextId++;
        entry.created_ms = file.name.created_ms;
        entry.bytes = file.bytes;
        entry.crash = file.name.crash;
        ready.push_back(entry);
        refs.push_back(Ref {entry.id, file.path});
    }
    const auto drops = logdrop_policy::plan_drops(
            ready,
            QDateTime::currentMSecsSinceEpoch(),
            logdrop_policy::kSpoolMaxCount - claimCount,
            logdrop_policy::kSpoolMaxBytes - claimBytes);
    for (const auto& drop : drops) {
        for (const auto& ref : refs) {
            if (ref.id != drop.id) {
                continue;
            }
            if (QFile::remove(ref.path)) {
                qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=" << drop.reason;
            }
        }
    }
}

// startup 時自己的 pid 若已出現在認領檔，是 pid 被重用，那份要收回。執行中不要收回自己正在送的。
void reclaimFilesUnlocked(bool startup)
{
    const qint64 self = QCoreApplication::applicationPid();
    for (const auto& file : listSpoolFiles()) {
        if (!file.name.claim && !file.name.tmp) {
            continue;
        }
        const bool dead = !processAlive(file.name.pid);
        const bool reused = startup && file.name.pid == self;
        if (!dead && !reused) {
            continue;
        }
        if (file.name.tmp) {
            if (QFile::remove(file.path)) {
                qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=tmp";
            }
            continue;
        }
        const QString stem = QString::fromLatin1(file.name.stem.data(), static_cast<int>(file.name.stem.size()));
        const QString ready = QFileInfo(file.path).dir().filePath(stem + QStringLiteral(".spool"));
        if (!QFile::rename(file.path, ready)) {
            // §REVIEW-1215 R046：只有同名 ready 確實存在時才捨棄 claim；其他 rename 失敗
            // （防毒暫持、權限、暫時 I/O）claim 是唯一副本，要留下來等下次重試
            if (QFile::exists(ready)) {
                if (QFile::remove(file.path)) {
                    qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=claim";
                }
            }
            else {
                qWarning() << "[VIPLE-LOGDROP] spool keep claim reason=rename";
            }
        }
    }
}

// §REVIEW-1215 R046：不修——clearHoldsUnlocked 維持「只讀、確定是 hold 才用 replaceFile 原子取代」。改成先把每一份 ready 檔改名認領再改回去，
// 防毒短暫占檔時報告會卡在自己的 claim 到下次啟動，還拿掉了 §REVIEW-1205 U104#1 的原子取代；跨行程重複送的窗口很小，沒有實機驗過不換。
// §REVIEW-1205 U104#1：把 from 改名成 to，to 已經存在就蓋掉（一步完成）。QFile::rename 遇到既有的檔會失敗，
// 所以原本的做法是「先刪 to 再改名」——改名失敗或行程剛好在中間結束，to 那一份就沒了。失敗時兩個檔都維持原樣。
bool replaceFile(const QString& from, const QString& to)
{
#if defined(Q_OS_WIN)
    return MoveFileExW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(from).utf16()),
                       reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(to).utf16()),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return ::rename(QFile::encodeName(from).constData(), QFile::encodeName(to).constData()) == 0;
#endif
}

// 呼叫端已持有 g_SpoolMu。行程啟動時把 install_limit 延後的報告放回可送（提早再試一次）。
void clearHoldsUnlocked()
{
    const qint64 pid = QCoreApplication::applicationPid();
    for (const auto& file : listSpoolFiles()) {
        if (!file.name.ok || file.name.claim || file.name.tmp) {
            continue;
        }
        QFile in(file.path);
        if (!in.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QByteArray packed = in.readAll();
        in.close();
        SpoolMeta meta;
        if (!unpackRecord(packed, meta) || !meta.hold) {
            continue;
        }
        meta.hold = false;
        meta.nextMs = 0;
        const QByteArray updated = packRecord(meta);
        const QString stem = QString::fromLatin1(file.name.stem.data(), static_cast<int>(file.name.stem.size()));
        const QString tmp = QFileInfo(file.path).dir().filePath(stem + QStringLiteral(".spool.tmp.") + QString::number(pid));
        if (updated.isEmpty() || !writeBytes(tmp, updated)) {
            QFile::remove(tmp);
            continue;
        }
        // §REVIEW-1205 U104#1：不先刪原檔（那是這筆報告唯一的一份）；直接蓋過去，失敗就留著原檔下次再試
        if (!replaceFile(tmp, file.path)) {
            QFile::remove(tmp);
            continue;
        }
        qInfo().nospace() << "[VIPLE-LOGDROP] spool released reason=hold";
    }
}

void clearSpoolFiles(const char* reason)
{
    QMutexLocker lock(&g_SpoolMu);
    int removed = 0;
    for (const auto& file : listSpoolFiles()) {
        if (QFile::remove(file.path)) {
            ++removed;
        }
    }
    if (removed > 0) {
        qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=" << reason;
    }
}

StoredSpool writeSpool(const SpoolMeta& meta, bool claimNow)
{
    QMutexLocker lock(&g_SpoolMu);
    StoredSpool stored;
    const QString dirPath = spoolDirPath();
    if (!QDir().mkpath(dirPath)) {
        qWarning("[VIPLE-LOGDROP] spool dropped reason=write");
        return stored;
    }
    QDir dir(dirPath);
    const QByteArray packed = packRecord(meta);
    if (packed.isEmpty()) {
        qWarning("[VIPLE-LOGDROP] spool dropped reason=write");
        return stored;
    }
    const qint64 pid = QCoreApplication::applicationPid();
    bool renamed = false;
    for (int attempt = 0; attempt < 2 && !renamed; ++attempt) {
        const quint32 salt = QRandomGenerator::global()->generate();
        const bool crash = meta.trigger == QLatin1String("crash");
        const std::string stem = logdrop_policy::spool_stem(meta.createdMs, salt, crash);
        stored.stem = QString::fromLatin1(stem.data(), static_cast<int>(stem.size()));
        stored.readyPath = dir.filePath(stored.stem + QStringLiteral(".spool"));
        stored.claimPath = dir.filePath(stored.stem + QStringLiteral(".spool.claim.") + QString::number(pid));
        const QString tmp = dir.filePath(stored.stem + QStringLiteral(".spool.tmp.") + QString::number(pid));
        if (!writeBytes(tmp, packed)) {
            QFile::remove(tmp);
            continue;
        }
        const QString dest = claimNow ? stored.claimPath : stored.readyPath;
        if (!QFile::rename(tmp, dest)) {
            QFile::remove(tmp);
            continue;
        }
        renamed = true;
        stored.bytes = QFileInfo(dest).size();
        if (stored.bytes <= 0) {
            stored.bytes = packed.size();
        }
    }
    if (!renamed) {
        qWarning("[VIPLE-LOGDROP] spool dropped reason=write");
        return stored;
    }
    retainFilesUnlocked();
    if (!claimNow) {
        stored.kept = QFile::exists(stored.readyPath);
    }
    stored.ok = true;
    return stored;
}

bool releaseSpool(LogDrop* owner, const StoredSpool& stored, const SpoolMeta& meta)
{
    QMutexLocker lock(&g_SpoolMu);
    if (!LogDropSpoolOps::allowed(owner)) {
        if (QFile::remove(stored.claimPath)) {
            qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=consent";
        }
        return false;
    }
    const QByteArray packed = packRecord(meta);
    const QString tmp = QFileInfo(stored.readyPath).dir().filePath(
            stored.stem + QStringLiteral(".spool.tmp.") + QString::number(QCoreApplication::applicationPid()));
    if (packed.isEmpty() || !writeBytes(tmp, packed)) {
        QFile::remove(tmp);
        return false;
    }
    if (QFile::exists(stored.readyPath)) {
        QFile::remove(stored.readyPath);
    }
    if (!QFile::rename(tmp, stored.readyPath)) {
        QFile::remove(tmp);
        return false;
    }
    QFile::remove(stored.claimPath);
    retainFilesUnlocked();
    return true;
}

void deleteStored(const StoredSpool& stored)
{
    QMutexLocker lock(&g_SpoolMu);
    QFile::remove(stored.claimPath);
    QFile::remove(stored.readyPath);
}

QByteArray postJson(const SpoolMeta& meta)
{
    QJsonObject json;
    json.insert(QStringLiteral("v"), 1);
    json.insert(QStringLiteral("source"), meta.source);
    json.insert(QStringLiteral("app_version"), meta.appVersion);
    json.insert(QStringLiteral("device"), meta.device);
    json.insert(QStringLiteral("install_id"), meta.installId);
    json.insert(QStringLiteral("trigger"), meta.trigger);
    json.insert(QStringLiteral("note"), meta.note);
    if (meta.encoding == QLatin1String("gzip-base64")) {
        // 不是這個 client 寫的。不要把註解插進 base64。
        json.insert(QStringLiteral("encoding"), QStringLiteral("gzip-base64"));
        json.insert(QStringLiteral("payload"), meta.payload);
        return QJsonDocument(json).toJson(QJsonDocument::Compact);
    }
    QString text = meta.payload;
    if (meta.attempts >= 1) {
        text = applyRetryLine(meta.payload, meta.attempts, meta.created);
    }
    const QByteArray utf8 = text.toUtf8();
    bool gzipOk = false;
    const QByteArray gzip = gzipEncode(utf8, &gzipOk);
    if (gzipOk) {
        json.insert(QStringLiteral("encoding"), QStringLiteral("gzip-base64"));
        json.insert(QStringLiteral("payload"), QString::fromLatin1(gzip.toBase64()));
    }
    else {
        qWarning("[VIPLE-LOGDROP] gzip unavailable; sending text");
        json.insert(QStringLiteral("encoding"), QStringLiteral("text"));
        json.insert(QStringLiteral("payload"), text);
    }
    return QJsonDocument(json).toJson(QJsonDocument::Compact);
}

void finishDelivery(LogDrop* owner, const StoredSpool& stored, SpoolMeta meta, const UploadResult& result)
{
    if (!stored.ok) {
        return;
    }
    if (result.ok && !result.code.isEmpty()) {
        deleteStored(stored);
        if (meta.attempts >= 1) {
            qInfo().nospace() << "[VIPLE-LOGDROP] retry ok code=" << result.code << " attempt=" << meta.attempts;
        }
        return;
    }
    const QByteArray errorUtf8 = result.error.toUtf8();
    const bool permanent = logdrop_policy::permanent_error(
            std::string_view(errorUtf8.constData(), static_cast<std::size_t>(errorUtf8.size())));
    if (permanent) {
        deleteStored(stored);
        qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=" << logLabel(result.error);
        return;
    }
    if (logdrop_policy::hold_for_backoff_cap(std::string_view(errorUtf8.constData(), static_cast<std::size_t>(errorUtf8.size())))) {
        // 這個安裝自己的額度用完：直接等到退避上限再送（nextMs），不必等行程重啟。
        meta.attempts = meta.attempts + 1;
        meta.hold = true;
        meta.nextMs = QDateTime::currentMSecsSinceEpoch() + logdrop_policy::kBackoffCapMs;
        if (!releaseSpool(owner, stored, meta)) {
            return;
        }
        qInfo().nospace() << "[VIPLE-LOGDROP] spool held reason=" << logLabel(result.error);
        return;
    }
    const int tried = meta.attempts;
    const int failures = tried + 1;
    meta.attempts = failures;
    meta.hold = false;
    const qint64 waitMs = logdrop_policy::backoff_ms(failures);
    meta.nextMs = QDateTime::currentMSecsSinceEpoch() + waitMs;
    if (!releaseSpool(owner, stored, meta)) {
        return;
    }
    if (tried == 0) {
        qInfo().nospace() << "[VIPLE-LOGDROP] spooled code=- trigger=" << logLabel(meta.trigger)
                          << " bytes=" << stored.bytes << " reason=" << logLabel(result.error);
    }
    else {
        qWarning().nospace() << "[VIPLE-LOGDROP] retry failed attempt=" << tried
                             << " next=" << (waitMs / 1000) << "s reason=" << logLabel(result.error);
    }
}

bool pauseForRetry(LogDrop* owner)
{
    int waited = 0;
    const int gap = static_cast<int>(logdrop_policy::kRetryGapMs);
    while (waited < gap) {
        if (LogDropSpoolOps::shuttingDown(owner)) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        waited += 200;
    }
    return !LogDropSpoolOps::shuttingDown(owner);
}

struct SpoolJob {
    StoredSpool stored;
    SpoolMeta meta;
};

void releaseJobs(LogDrop* owner, const std::vector<SpoolJob>& jobs, std::size_t from)
{
    for (std::size_t i = from; i < jobs.size(); ++i) {
        releaseSpool(owner, jobs[i].stored, jobs[i].meta);
    }
}

void flushSpool(LogDrop* owner)
{
    if (kEndpoint[0] == '\0' || owner == nullptr) {
        return;
    }
    const uint32_t consentGen = LogDropSpoolOps::consentGeneration(owner);
    if (!LogDropSpoolOps::allowed(owner)) {
        clearSpoolFiles("consent");
        return;
    }
    {
        QMutexLocker lock(&g_SpoolMu);
        reclaimFilesUnlocked(false);
        retainFilesUnlocked();
    }

    std::vector<SpoolJob> jobs;
    {
        QMutexLocker lock(&g_SpoolMu);
        auto listed = listSpoolFiles();
        std::sort(listed.begin(), listed.end(), [](const ListedSpool& a, const ListedSpool& b) {
            if (a.name.created_ms != b.name.created_ms) {
                return a.name.created_ms < b.name.created_ms;
            }
            return a.path < b.path;
        });
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const qint64 pid = QCoreApplication::applicationPid();
        for (const auto& file : listed) {
            if (jobs.size() >= static_cast<std::size_t>(logdrop_policy::kRetryBatch)) {
                break;
            }
            if (!file.name.ok || file.name.claim || file.name.tmp) {
                continue;
            }
            QFile in(file.path);
            if (!in.open(QIODevice::ReadOnly)) {
                continue;
            }
            const QByteArray packed = in.readAll();
            in.close();
            SpoolMeta meta;
            if (!unpackRecord(packed, meta)) {
                if (QFile::remove(file.path)) {
                    qInfo().nospace() << "[VIPLE-LOGDROP] spool dropped reason=corrupt";
                }
                continue;
            }
            // hold 只是「等到退避上限」：nextMs 到了就照常送，不跳過到行程重啟。
            if (meta.nextMs > now) {
                continue;
            }
            const QString stem = QString::fromLatin1(file.name.stem.data(), static_cast<int>(file.name.stem.size()));
            const QString claimPath = QFileInfo(file.path).dir().filePath(
                    stem + QStringLiteral(".spool.claim.") + QString::number(pid));
            if (!QFile::rename(file.path, claimPath)) {
                continue;
            }
            SpoolJob job;
            job.stored.ok = true;
            job.stored.stem = stem;
            job.stored.readyPath = file.path;
            job.stored.claimPath = claimPath;
            job.stored.bytes = file.bytes;
            job.meta = std::move(meta);
            jobs.push_back(std::move(job));
        }
    }

    for (std::size_t i = 0; i < jobs.size(); ++i) {
        if (LogDropSpoolOps::shuttingDown(owner)) {
            releaseJobs(owner, jobs, i);
            return;
        }
        if (i > 0 && !pauseForRetry(owner)) {
            releaseJobs(owner, jobs, i);
            return;
        }
        if (!LogDropSpoolOps::allowed(owner) || LogDropSpoolOps::consentGeneration(owner) != consentGen) {
            releaseJobs(owner, jobs, i);
            if (!LogDropSpoolOps::allowed(owner)) {
                clearSpoolFiles("consent");
            }
            return;
        }
        const UploadResult result = postBody(postJson(jobs[i].meta), owner, true, consentGen);
        finishDelivery(owner, jobs[i].stored, jobs[i].meta, result);
        if (result.ok && !result.code.isEmpty()) {
            LogDropSpoolOps::noteSuccess(owner, result.code);
        }
    }
}

std::vector<std::int64_t> loadCrashStamps(QSettings& settings)
{
    std::vector<std::int64_t> out;
    const QVariantList raw = settings.value(QStringLiteral("crashBurst")).toList();
    out.reserve(static_cast<std::size_t>(raw.size()));
    for (const QVariant& item : raw) {
        out.push_back(item.toLongLong());
    }
    return out;
}

void saveCrashStamps(QSettings& settings, const std::vector<std::int64_t>& stamps)
{
    QVariantList raw;
    for (const auto stamp : stamps) {
        raw.append(static_cast<qlonglong>(stamp));
    }
    settings.setValue(QStringLiteral("crashBurst"), raw);
}

// §STREAM-ID：32 字元集（不含 0／O／1／I）。只從 [VIPLE-STREAM-ID] 的 id= 抽 12 字。
bool streamIdChar(QChar c)
{
    const ushort u = c.unicode();
    if (u >= '2' && u <= '9') {
        return true;
    }
    return u >= 'A' && u <= 'Z' && u != 'I' && u != 'O';
}

bool streamIdAt(const QString& text, int at)
{
    if (at < 0 || at + 12 > text.size()) {
        return false;
    }
    for (int k = 0; k < 12; ++k) {
        if (!streamIdChar(text.at(at + k))) {
            return false;
        }
    }
    return at + 12 == text.size() || !streamIdChar(text.at(at + 12));
}

// 遮完之後才掃 [VIPLE-STREAM-ID]。本文才算數；已有的 `# streams:` 換掉。沒有就不加這一行。
QString withStreamsLine(const QString& text)
{
    if (text.isEmpty()) {
        return text;
    }
    const bool trailingNl = text.at(text.size() - 1) == QLatin1Char('\n');
    QStringList rows;
    for (int i = 0; i < text.size();) {
        const int eol = text.indexOf(QLatin1Char('\n'), i);
        const int end = eol < 0 ? text.size() : eol;
        QString raw = text.mid(i, end - i);
        if (raw.endsWith(QLatin1Char('\r'))) {
            raw.chop(1);
        }
        rows.append(raw);
        if (eol < 0) {
            break;
        }
        i = eol + 1;
        if (i == text.size()) {
            break;
        }
    }

    QStringList ids;
    for (const QString& row : rows) {
        if (!row.contains(QStringLiteral("[VIPLE-STREAM-ID]"))) {
            continue;
        }
        int p = 0;
        while (p < row.size()) {
            const int at = row.indexOf(QStringLiteral("id="), p);
            if (at < 0) {
                break;
            }
            if (streamIdAt(row, at + 3) && ids.size() < 32) {
                const QString id = row.mid(at + 3, 12);
                if (!ids.contains(id)) {
                    ids.append(id);
                }
            }
            p = at + 3;
        }
    }

    QStringList kept;
    int headerEnd = 0;
    bool inHeader = true;
    bool dropped = false;
    for (const QString& row : rows) {
        if (inHeader && row.startsWith(QStringLiteral("# streams:"))) {
            dropped = true;
            continue;
        }
        if (inHeader && (row.startsWith(QStringLiteral("# summary:")) ||
                         row.startsWith(QStringLiteral("# exit:")) ||
                         row.startsWith(QStringLiteral("# content-version:")) ||
                         row.startsWith(QStringLiteral("# retry:")))) {
            kept.append(row);
            headerEnd = kept.size();
            continue;
        }
        inHeader = false;
        kept.append(row);
    }
    if (ids.isEmpty() && !dropped) {
        return text;
    }
    if (!ids.isEmpty()) {
        kept.insert(headerEnd, QStringLiteral("# streams: ") + ids.join(QLatin1Char(',')));
    }
    QString out;
    for (int n = 0; n < kept.size(); ++n) {
        if (n != 0) {
            out += QLatin1Char('\n');
        }
        out += kept.at(n);
    }
    if (trailingNl) {
        out += QLatin1Char('\n');
    }
    return out;
}

} // namespace

class LogDrop::UploadThread : public QThread
{
public:
    UploadThread(LogDrop* owner, QString trigger, QString note, QString source, QString version,
                 QString device, QString installId, QStringList secrets, int delayMs, bool previous, bool manual,
                 bool spoolOnly)
        : m_Owner(owner),
          m_Trigger(std::move(trigger)),
          m_Note(std::move(note)),
          m_Source(std::move(source)),
          m_Version(std::move(version)),
          m_Device(std::move(device)),
          m_InstallId(std::move(installId)),
          m_Secrets(std::move(secrets)),
          m_DelayMs(delayMs),
          m_Previous(previous),
          m_Manual(manual),
          m_SpoolOnly(spoolOnly)
    {
    }

    void run() override
    {
        // §REVIEW-1215 R046：同意狀態世代號；撤銷或重新切換後，這條工作不得再建立 claim 或送出
        const uint32_t consentGen = LogDropSpoolOps::consentGeneration(m_Owner);
        const auto consentStillValid = [this, consentGen]() {
            return LogDropSpoolOps::consentGeneration(m_Owner) == consentGen && m_Owner->autoEnabled();
        };
        if (m_DelayMs > 0) {
            const int steps = m_DelayMs / 100;
            for (int i = 0; i < steps; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (!m_Manual && !consentStillValid()) {
                qInfo().nospace() << "[VIPLE-LOGDROP] auto trigger=" << safeToken(m_Trigger) << " skipped disabled";
                return;
            }
        }

        // §LOGDROP：先把已入列的行寫進檔，再讀。crash 要的是上一個行程的檔，不是這次的。
        vipleFlushLogFile();
        QStringList staleLogs;
        {
            QMutexLocker lock(&m_Owner->m_Mu);
            staleLogs = m_Owner->m_StaleLogs;
        }
        const QString path = m_Previous ? previousLogPath(staleLogs) : vipleCurrentLogFilePath();
        // §LOGDROP-1127：串流結束只送最後 512 KB；crash 與手動上傳維持原本的 4 MB。
        // §LOGFIX-1215 LD-042：背景中被系統收掉的那一場沒送到 session-end，量照 session-end 的 512 KB，不照 crash 的 4 MB
        const qint64 tailBytes = (m_Trigger == QLatin1String("session-end")
                                  || m_Trigger == QLatin1String(LogDropExitMark::kKilledInBackgroundTrigger))
                ? kSessionEndTailBytes : kLogTailBytes;
        const QString text = readTail(path, m_Previous, tailBytes);
        const bool crash = m_Trigger == QLatin1String("crash");
        QString crashHash;
        if (crash && m_Previous) {
            // LD-005：同一份上一輪 log 不重複送（標記刪不掉時，每次啟動都會再觸發一次）
            crashHash = QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha1).toHex());
            QSettings settings;
            if (settings.value(QStringLiteral("crashSentHashes")).toStringList().contains(crashHash)) {
                qInfo().nospace() << "[VIPLE-LOGDROP] auto trigger=crash skipped duplicate";
                return;
            }
        }
        QString prefix;
        const QString head = readHead(path, kSummaryHeadBytes);
        const QString summary = summarizeLog(head, text, m_Trigger == QLatin1String("session-end"));
        if (!summary.isEmpty()) {
            prefix += QStringLiteral("# summary: ") + summary + QLatin1Char('\n');
        }
        if (crash) {
            // §LOGDROP-1127：crash 觸發只代表「上次沒正常結束」。上一輪 log 有 Minidump 行才是例外，
            // 否則寫 unclean-exit，才不會把停服務誤標成當掉。
            const QString dump = crashDumpName(text);
            prefix += dump.isEmpty()
                    ? QStringLiteral("# exit: unclean-exit\n")
                    : QStringLiteral("# exit: exception dump=") + dump + QLatin1Char('\n');
        }
        else if (m_Trigger == QLatin1String(LogDropExitMark::kKilledInBackgroundTrigger)) {
            // §LOGFIX-1215 LD-042：Android 在背景、串流還開著時被系統收掉。不是程式當掉，exit 寫成分得出來的值
            prefix += QStringLiteral("# exit: killed-in-background\n");
        }
        {
            // LD-005：上傳欄位 app_version 是現在的版本；crash 送的是上一個行程的 log，可能是更新前的舊版。
            // 檔尾很長時看不到開頭的版本行，這裡從檔頭補標內容版本。
            const QString contentVersion = logContentVersion(head, text);
            if (!contentVersion.isEmpty()) {
                prefix += QStringLiteral("# content-version: ") + contentVersion + QLatin1Char('\n');
            }
        }
        // §STREAM-ID：編號從遮完的本文抽出。遮罩會跳過 [VIPLE-STREAM-ID] 與 `# streams:` 裡的編號。
        const QString redacted = withStreamsLine(LogRedactor::redact(prefix + text, m_Secrets));
        // §VIPLE-REPORT-ABUSE：問題回報的手動上傳沿用既有雜湊去重。同一份（遮罩後）內容
        // 已送過就不再打收件端，直接把當時的代碼帶回 issue。大小上限沿用 logdrop 的
        // 4 MB 尾端擷取（session-end 512 KB），只讀本程式自己的 log 檔。
        QString manualHash;
        if (m_Manual) {
            manualHash = QString::fromLatin1(QCryptographicHash::hash(redacted.toUtf8(), QCryptographicHash::Sha1).toHex());
            QSettings settings;
            const QStringList seen = settings.value(QStringLiteral("reportUploadHashes")).toStringList();
            for (const QString& entry : seen) {
                const int bar = entry.indexOf(QLatin1Char('|'));
                if (bar <= 0 || entry.left(bar) != manualHash) {
                    continue;
                }
                const QString priorCode = entry.mid(bar + 1);
                qInfo().nospace() << "[VIPLE-REPORT] upload skipped duplicate";
                m_Owner->finishUpload(true, true, priorCode.isEmpty() ? m_Owner->lastCode() : priorCode, QString());
                return;
            }
        }
        if (!m_Manual && !consentStillValid()) {
            qInfo().nospace() << "[VIPLE-LOGDROP] auto trigger=" << safeToken(m_Trigger) << " skipped disabled";
            return;
        }
        // §REVIEW-1215 R046：crashSentHashes 原本在 writeSpool 前就寫入，spool 寫入失敗會把未送出的報告永久去重；
        // 改成 claim／ready 確實持久化後才記，只留最近 8 筆
        const auto recordCrashHash = [&]() {
            if (crashHash.isEmpty()) {
                return;
            }
            QSettings settings;
            QStringList sent = settings.value(QStringLiteral("crashSentHashes")).toStringList();
            sent.removeAll(crashHash);
            sent.append(crashHash);
            while (sent.size() > 8) {
                sent.removeFirst();
            }
            settings.setValue(QStringLiteral("crashSentHashes"), sent);
        };

        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        SpoolMeta meta;
        meta.trigger = m_Trigger;
        meta.createdMs = nowMs;
        meta.created = isoUtc(nowMs);
        meta.nextMs = nowMs;
        meta.appVersion = m_Version;
        // note 維持只裁不遮，跟這次送出的欄位同一份。
        meta.note = clipText(m_Note, kNoteLimit);
        meta.source = m_Source;
        meta.device = m_Device;
        meta.installId = m_InstallId;
        meta.encoding = QStringLiteral("text");
        meta.payload = redacted;

        if (m_SpoolOnly) {
            const StoredSpool stored = writeSpool(meta, false);
            if (stored.ok && !m_Manual && !consentStillValid()) {
                deleteStored(stored);
                qInfo().nospace() << "[VIPLE-LOGDROP] auto trigger=" << safeToken(m_Trigger) << " skipped disabled";
                return;
            }
            if (stored.ok && stored.kept) {
                recordCrashHash();
                qInfo().nospace() << "[VIPLE-LOGDROP] spooled code=- trigger=" << logLabel(m_Trigger)
                                  << " bytes=" << stored.bytes << " reason=crash_burst";
            }
            return;
        }

        // 先把遮完的本文存成認領檔再送。失敗留在 spool，不重新讀 log。
        const StoredSpool stored = writeSpool(meta, true);
        if (stored.ok && !m_Manual && !consentStillValid()) {
            deleteStored(stored);
            qInfo().nospace() << "[VIPLE-LOGDROP] auto trigger=" << safeToken(m_Trigger) << " skipped disabled";
            return;
        }
        if (stored.ok) {
            recordCrashHash();
        }
        const UploadResult result = postBody(postJson(meta), m_Owner, !m_Manual, consentGen);
        if (result.ok) {
            // spool 寫入失敗但這次 POST 成功也要記下去重，避免下次啟動重送同一份
            recordCrashHash();
            qInfo().nospace() << "[VIPLE-LOGDROP] trigger=" << safeToken(m_Trigger) << " ok code=" << result.code;
        }
        else {
            qWarning().nospace() << "[VIPLE-LOGDROP] trigger=" << safeToken(m_Trigger) << " error=" << result.error;
        }
        if (result.ok && !manualHash.isEmpty()) {
            QSettings settings;
            QStringList seen = settings.value(QStringLiteral("reportUploadHashes")).toStringList();
            seen.erase(std::remove_if(seen.begin(), seen.end(), [&](const QString& entry) {
                return entry.startsWith(manualHash + QLatin1Char('|'));
            }), seen.end());
            seen.append(manualHash + QLatin1Char('|') + result.code);
            while (seen.size() > 8) {
                seen.removeFirst();
            }
            settings.setValue(QStringLiteral("reportUploadHashes"), seen);
            settings.sync();
        }
        finishDelivery(m_Owner, stored, meta, result);
        m_Owner->finishUpload(m_Manual, result.ok, result.code, result.error);
    }

private:
    LogDrop* m_Owner;
    QString m_Trigger;
    QString m_Note;
    QString m_Source;
    QString m_Version;
    QString m_Device;
    QString m_InstallId;
    QStringList m_Secrets;
    int m_DelayMs = 0;
    bool m_Previous = false;
    bool m_Manual = false;
    bool m_SpoolOnly = false;
};

LogDrop* LogDrop::instance()
{
    if (LogDrop* existing = g_Instance.load(std::memory_order_acquire)) {
        return existing;
    }
    if (QCoreApplication::instance() == nullptr
            || QThread::currentThread() != QCoreApplication::instance()->thread()) {
        return nullptr;
    }
    auto* created = new LogDrop();
    g_Instance.store(created, std::memory_order_release);
    return created;
}

LogDrop::LogDrop()
{
    loadState();
}

void LogDrop::loadState()
{
    QSettings settings;
    settings.beginGroup(QStringLiteral("logdrop"));
    const QString consent = settings.value(QStringLiteral("consent")).toString();
    if (consent == QLatin1String("yes") || consent == QLatin1String("no")) {
        m_Consent = consent;
    }
    const QString existing = settings.value(QStringLiteral("installId")).toString();
    if (isInstallId(existing)) {
        m_InstallId = existing;
    }
    else {
        m_InstallId = newInstallId();
        settings.setValue(QStringLiteral("installId"), m_InstallId);
        settings.sync();
        qInfo().nospace() << "[VIPLE-LOGDROP] created install id " << m_InstallId;
    }
    m_LastCode = settings.value(QStringLiteral("lastCode")).toString();
    m_LastTime = settings.value(QStringLiteral("lastTime")).toLongLong();
    settings.endGroup();
}

QString LogDrop::consent() const
{
    QMutexLocker lock(&m_Mu);
    return m_Consent;
}

QString LogDrop::installId() const
{
    return m_InstallId;
}

QString LogDrop::lastCode() const
{
    QMutexLocker lock(&m_Mu);
    return m_LastCode;
}

qint64 LogDrop::lastTime() const
{
    QMutexLocker lock(&m_Mu);
    return m_LastTime;
}

void LogDrop::setConsent(bool allow)
{
    const QString value = allow ? QStringLiteral("yes") : QStringLiteral("no");
    {
        QMutexLocker lock(&m_Mu);
        // §LOGDROP：只改記憶體的話，行程被殺掉會再問一次。
        m_Consent = value;
        // §REVIEW-1215 R046：每次同意切換都遞增世代號，已通過檢查的工作不得再建立 claim 或送出
        m_ConsentGen.fetch_add(1, std::memory_order_acq_rel);
        QSettings settings;
        settings.beginGroup(QStringLiteral("logdrop"));
        settings.setValue(QStringLiteral("consent"), value);
        settings.sync();
        settings.endGroup();
    }
    emit consentChanged();
    if (!allow) {
        // 鎖已經放開。清 spool 會再拿另一把鎖，持著 m_Mu 等它會跟補送互卡。
        clearSpool("consent");
    }
}

bool LogDrop::autoEnabled() const
{
    if (kEndpoint[0] == '\0') {
        return false;
    }
    QMutexLocker lock(&m_Mu);
    // §REVIEW-1215 R046：不修——跨行程的同意狀態：m_Consent 是各行程啟動時讀入記憶體，其他活著的行程撤銷同意
    // 不會即時反映（要重新設計成共享狀態）；單一行程內的撤銷則由上面的世代號與 postBody watchdog 收斂
    return m_Consent == QLatin1String("yes");
}

QString LogDrop::reserve(const QString& trigger)
{
    QMutexLocker lock(&m_Mu);
    QSettings settings;
    settings.beginGroup(QStringLiteral("logdrop"));
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (trigger == QLatin1String("crash")) {
        // 時戳寫在設定裡：當掉會重開行程，記憶體次數沒有用。兩個行程同時寫可能少算，最多多一次即時送出。
        // crash 不寫 trigger 間隔，也不加 dayCount。
        const auto stamps = loadCrashStamps(settings);
        const int already = logdrop_policy::crashes_in_window(stamps, now);
        const auto decision = logdrop_policy::admit_auto("crash", now, 0, 0, 0, 1, already);
        saveCrashStamps(settings, logdrop_policy::note_crash(stamps, now));
        settings.sync();
        settings.endGroup();
        if (decision.action == logdrop_policy::dispatch::defer) {
            return QStringLiteral("defer");
        }
        return QString();
    }
    const QString token = safeToken(trigger);
    const QString key = token.isEmpty() ? QStringLiteral("_") : token;
    settings.beginGroup(QStringLiteral("trigger"));
    const qint64 last = settings.value(key).toLongLong();
    settings.endGroup();
    const QString day = localDay(now);
    const int count = settings.value(QStringLiteral("day")).toString() == day
            ? settings.value(QStringLiteral("dayCount")).toInt()
            : 0;
    const QByteArray triggerUtf8 = trigger.toUtf8();
    const auto decision = logdrop_policy::admit_auto(
            std::string_view(triggerUtf8.constData(), static_cast<std::size_t>(triggerUtf8.size())),
            now,
            last,
            kTriggerGapMs,
            count,
            kDailyLimit,
            0);
    if (decision.action != logdrop_policy::dispatch::send_now) {
        settings.endGroup();
        return QString::fromLatin1(decision.reason);
    }
    // §LOGDROP：網路失敗若把次數退回，背景會一直重送。決定送出時就扣。一般報告才扣，crash 不佔這份額度。
    settings.beginGroup(QStringLiteral("trigger"));
    settings.setValue(key, now);
    settings.endGroup();
    settings.setValue(QStringLiteral("day"), day);
    settings.setValue(QStringLiteral("dayCount"), count + 1);
    settings.sync();
    settings.endGroup();
    return QString();
}

void LogDrop::startWorker(const QString& trigger, const QString& note, int delayMs, bool previous, bool manual, bool spoolOnly)
{
    const QString source = platformSource();
    const QString version = clipText(QString::fromLatin1(VERSION_STR), 64);
    // §LOGDROP-1127：補上 OS build（Windows 是 10.0.x、Linux 是核心版號）。GPU 與驅動在 client 端拿不到，省略。
    QString device = QSysInfo::prettyProductName() + QStringLiteral(" / ") + QSysInfo::currentCpuArchitecture();
    const QString kernel = QSysInfo::kernelVersion();
    if (!kernel.isEmpty()) {
        device += QStringLiteral(" / kernel ") + kernel;
    }
    device = clipText(device, 200);
    QString install;
    QStringList secrets;
    {
        QMutexLocker lock(&m_Mu);
        install = m_InstallId;
        secrets = collectSecrets();
    }
    auto* thread = new UploadThread(this, trigger, note, source, version, device, install, secrets, delayMs, previous, manual, spoolOnly);
    {
        QMutexLocker lock(&m_ThreadMu);
        m_Threads.append(thread);
    }
    thread->start();
}

void LogDrop::finishUpload(bool manual, bool ok, const QString& code, const QString& error)
{
    if (ok) {
        QMutexLocker lock(&m_Mu);
        m_LastCode = code;
        m_LastTime = QDateTime::currentMSecsSinceEpoch();
        QSettings settings;
        settings.beginGroup(QStringLiteral("logdrop"));
        settings.setValue(QStringLiteral("lastCode"), m_LastCode);
        settings.setValue(QStringLiteral("lastTime"), m_LastTime);
        settings.sync();
        settings.endGroup();
    }
    if (manual) {
        m_ManualBusy.store(0);
        emit uploadFinished(ok, ok ? code : QString(), ok ? QString() : error);
    }
    if (ok) {
        emit lastResultChanged();
    }
}

void LogDrop::uploadNow(const QString& note)
{
    if (m_ManualBusy.load()) {
        emit uploadFinished(false, QString(), QStringLiteral("busy"));
        return;
    }
    if (kEndpoint[0] == '\0') {
        emit uploadFinished(false, QString(), QStringLiteral("disabled"));
        return;
    }
    m_ManualBusy.store(1);
    startWorker(QStringLiteral("manual"), note, 0, false, true, false);
}

void LogDrop::beginAuto(QString trigger)
{
    if (m_Shutdown.load()) {
        return;
    }
    if (trigger == QLatin1String("session-end")
            && m_Background == static_cast<int>(LogDropExitMark::Background::Stream)) {
        // §LOGFIX-1215 LD-042：在背景時串流自己結束了（連線中斷等）：之後被系統收掉就是一般的背景關閉
        m_Background = static_cast<int>(LogDropExitMark::Background::Idle);
        if (m_MarkerWritten) {
            writeOwnMarker();
        }
        qInfo("[VIPLE-LOGDROP] exit marker bg=idle (stream ended in background)");
    }
    if (!autoEnabled()) {
        return;
    }
    const QString block = reserve(trigger);
    if (block == QLatin1String("defer")) {
        // 第 4 次起只寫進 spool，不在這條路徑 POST，也不要立刻補送。
        startWorker(trigger, QString(), 0, true, false, true);
        return;
    }
    if (!block.isEmpty()) {
        // §LOGDROP：同一個狀況短時間結束兩次、或當天已經送滿，都不要再打收件端。
        qInfo().nospace() << "[VIPLE-LOGDROP] auto trigger=" << safeToken(trigger) << " skipped " << block;
        if (trigger == QLatin1String("session-end")) {
            flushAsync();
        }
        return;
    }
    // §LOGFIX-1215 LD-042：killed-in-background 也讀上一輪的 log；它走一般報告的間隔與每日上限（reserve），不算當機次數
    const QByteArray triggerBytes = trigger.toUtf8();
    const bool previous = LogDropExitMark::readsPreviousLog(
            std::string_view(triggerBytes.constData(), static_cast<std::size_t>(triggerBytes.size())));
    const int delayMs = trigger == QLatin1String("session-end") ? 3000 : 0;
    startWorker(trigger, QString(), delayMs, previous, false, false);
    if (trigger == QLatin1String("session-end")) {
        flushAsync();
    }
}

void LogDrop::autoUpload(const QString& trigger)
{
    LogDrop* self = g_Instance.load(std::memory_order_acquire);
    if (self == nullptr) {
        qWarning("[VIPLE-LOGDROP] auto upload skipped: not ready");
        return;
    }
    if (QThread::currentThread() == self->thread()) {
        self->beginAuto(trigger);
        return;
    }
    QMetaObject::invokeMethod(self, "beginAuto", Qt::QueuedConnection, Q_ARG(QString, trigger));
}

int LogDrop::consumeStaleMarkers()
{
    // §LOGDROP：VR 介面和串流子行程會同時活著。單一檔名會被對方當成當掉，或在對方還活著時被刪掉。
    QDir dir(Path::getLogDir());
    const QStringList names = dir.entryList(
            QStringList() << QStringLiteral("logdrop_running") << QStringLiteral("logdrop_running.*"),
            QDir::Files | QDir::NoSymLinks);
    const qint64 selfPid = QCoreApplication::applicationPid();
    const QString prefix = QStringLiteral("logdrop_running.");
    // §LOGFIX-1215 LD-042：每個過期標記依內容分成當機／背景中串流被收掉／背景正常關閉（logdrop_exitmark.h）。
    // 當機與背景收掉的 log 檔名分開記，最後只留判定結果那一類的。
    LogDropExitMark::PreviousExit verdict = LogDropExitMark::PreviousExit::Clean;
    QStringList crashLogs;
    QStringList killedLogs;
    int staleCount = 0;
    int idleCount = 0;
    int consumeSeq = 0;
    const QString consumePrefix = QStringLiteral("logdrop_consume.") + QString::number(selfPid) + QLatin1Char('.');
    for (const QString& name : names) {
        bool stale = false;
        if (name == QLatin1String("logdrop_running")) {
            stale = true;
        }
        else if (name.startsWith(prefix)) {
            bool ok = false;
            const qint64 pid = name.mid(prefix.size()).toLongLong(&ok);
            if (!ok || pid <= 0) {
                stale = true;
            }
            // §REVIEW-1215 R046：不修——同 PID 的標記照舊略過（上一個已死行程剛好同 PID 時偵測不到那次當機）；
            // Flatpak 兩個沙盒同 PID 時，當成過期會把還活著的行程判成當機、送出假的當機報告
            else if (pid != selfPid) {
                stale = !processAlive(pid);
            }
        }
        if (!stale) {
            continue;
        }
        // §REVIEW-1215 R046：列舉與判斷之間別行程可能正常移除 marker；用原子 rename 認領到本行程
        // 專屬的暫存名，rename 失敗代表已被移除／被搶先認領，就跳過不誤判為 crash
        const QString sourcePath = dir.filePath(name);
        const QString claimedName = consumePrefix + QString::number(consumeSeq++) + QLatin1Char('.') +
                QString::number(QDateTime::currentMSecsSinceEpoch(), 16);
        const QString claimedPath = dir.filePath(claimedName);
        if (!QFile::rename(sourcePath, claimedPath)) {
            continue;
        }
        ++staleCount;
        {
            // LD-005：新的標記記了那個行程自己的 log 檔名（log=VipleStream-<秒>.log）；舊的只有 "1"
            // 讀不到或是空的（改寫到一半行程就沒了）＝沒有 bg=，照當機處理
            LogDropExitMark::Marker parsed;
            QFile marker(claimedPath);
            if (marker.open(QIODevice::ReadOnly)) {
                const QByteArray body = marker.read(256);
                parsed = LogDropExitMark::parse(std::string_view(body.constData(), static_cast<std::size_t>(body.size())));
            }
            const LogDropExitMark::PreviousExit one = LogDropExitMark::classify(parsed.background);
            verdict = LogDropExitMark::worse(verdict, one);
            const QString logName = QString::fromStdString(parsed.logName).trimmed();
            if (one == LogDropExitMark::PreviousExit::Clean) {
                ++idleCount;
            }
            else if (plainLogName(logName)) {
                (one == LogDropExitMark::PreviousExit::Crash ? crashLogs : killedLogs).append(logName);
            }
        }
        if (!QFile::remove(claimedPath)) {
            qWarning("[VIPLE-LOGDROP] could not remove running marker");
        }
    }
    const QStringList staleLogs = verdict == LogDropExitMark::PreviousExit::Crash ? crashLogs
                                : verdict == LogDropExitMark::PreviousExit::KilledInBackground ? killedLogs
                                : QStringList();
    if (staleCount > 0) {
        qInfo().nospace() << "[VIPLE-LOGDROP] stale markers=" << staleCount << " background-idle=" << idleCount
                          << " with log name=" << staleLogs.size();
    }
    QMutexLocker lock(&m_Mu);
    m_StaleLogs = staleLogs;
    return static_cast<int>(verdict);
}

void LogDrop::writeOwnMarker() const
{
    QFile file(QDir(Path::getLogDir()).filePath(ownMarkerName()));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning("[VIPLE-LOGDROP] could not write running marker");
        return;
    }
    // LD-005：記下這個行程的 log 檔名。下次啟動判定沒正常結束時，送的就是這一份，不是同時在跑的另一個行程的。
    // §LOGFIX-1215 LD-042：在背景時多一行 bg=（只有 Android 會進背景狀態，其他平台內容和原本一樣）
    const QString logName = QFileInfo(vipleCurrentLogFilePath()).fileName();
    const std::string body = LogDropExitMark::compose(
            plainLogName(logName) ? logName.toStdString() : std::string(),
            static_cast<LogDropExitMark::Background>(m_Background));
    file.write(body.data(), static_cast<qint64>(body.size()));
}

void LogDrop::removeOwnMarker() const
{
    const QString path = QDir(Path::getLogDir()).filePath(ownMarkerName());
    if (QFile::exists(path) && !QFile::remove(path)) {
        qWarning("[VIPLE-LOGDROP] could not remove running marker");
    }
}

void LogDrop::waitForUploads()
{
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        QList<QThread*> alive;
        QList<QThread*> done;
        {
            QMutexLocker lock(&m_ThreadMu);
            for (QThread* thread : m_Threads) {
                if (thread->isFinished()) {
                    done.append(thread);
                }
                else {
                    alive.append(thread);
                }
            }
            for (QThread* thread : done) {
                m_Threads.removeAll(thread);
            }
        }
        for (QThread* thread : done) {
            delete thread;
        }
        if (alive.isEmpty()) {
            return;
        }
        // 視窗已經關了，使用者看不到這個行程；網路不通時不要掛在背景兩分鐘。
        if (timer.elapsed() > 20000) {
            qWarning("[VIPLE-LOGDROP] upload still running at exit");
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// §REVIEW-1215 R046：不修——上次異常結束的補送維持 30 秒單次計時。把待送狀態寫進 QSettings 的做法沒有終止條件
//（沒同意、撤銷同意、log 檔已輪替都不會清），之後會把不相干的 log 當成當機報告送出；log 上傳是對外契約，寧可漏送一次。
void LogDrop::prepareForRun()
{
    LogDrop* self = instance();
    if (self == nullptr) {
        return;
    }
    const LogDropExitMark::PreviousExit previousExit =
            static_cast<LogDropExitMark::PreviousExit>(self->consumeStaleMarkers());
    self->writeOwnMarker();
    self->m_MarkerWritten = true;
    // 上次正常結束也要補送。網址是空的就不動 spool。
    self->ensureRetryTimers();
    if (previousExit == LogDropExitMark::PreviousExit::Clean) {
        return;
    }
    // §LOGFIX-1215 LD-042：背景中串流還開著就被系統收掉，另用一個 trigger，不和真的當機混在一起
    const bool killed = previousExit == LogDropExitMark::PreviousExit::KilledInBackground;
    if (killed) {
        qInfo("[VIPLE-LOGDROP] previous exit: killed in background while streaming; uploading in 30s");
    }
    else {
        qInfo("[VIPLE-LOGDROP] previous exit was unclean; uploading in 30s");
    }
    QTimer::singleShot(30000, self, [self, killed]() {
        if (self->m_Shutdown.load()) {
            return;
        }
        self->beginAuto(killed ? QString::fromLatin1(LogDropExitMark::kKilledInBackgroundTrigger)
                               : QStringLiteral("crash"));
    });
}

void LogDrop::noteAppForeground(bool foreground, bool streaming)
{
    LogDrop* self = g_Instance.load(std::memory_order_acquire);
    if (self == nullptr || self->m_Shutdown.load()) {
        return;
    }
    const LogDropExitMark::Background next = foreground ? LogDropExitMark::Background::None
            : streaming ? LogDropExitMark::Background::Stream
            : LogDropExitMark::Background::Idle;
    if (static_cast<int>(next) == self->m_Background) {
        return;
    }
    self->m_Background = static_cast<int>(next);
    // 先留一行再刷檔：被收掉之後，這行就是上一輪 log 的最後一行
    qInfo("[VIPLE-LOGDROP] exit marker bg=%s",
          next == LogDropExitMark::Background::None ? "none"
          : next == LogDropExitMark::Background::Stream ? "stream" : "idle");
    if (self->m_MarkerWritten) {
        self->writeOwnMarker();
    }
    if (!foreground) {
        vipleFlushLogFile();
    }
}

// §REVIEW-1215 R046：不修——執行中標記維持「先移除、再等上傳」。移到等待之後的話，視窗關掉後等上傳的那段時間
//（斷網時最長 20 秒）被結束就會多一份假的當機報告。
void LogDrop::markCleanExit()
{
    LogDrop* self = g_Instance.load(std::memory_order_acquire);
    if (self == nullptr) {
        return;
    }
    // §LOGDROP：串流清理執行緒用 queued 呼叫排進來的 session-end，排在 quit() 前面也可能還沒被處理，
    // 事件迴圈就結束了（命令列串流結束就直接離開）。先把這些呼叫送掉，再關門等它送完。
    // 關視窗結束時，事件迴圈可能比串流清理（全域執行緒池上的 DeferredSessionCleanupTask）先結束，
    // 清理到最後才會呼叫 autoUpload。先等清理跑完（有上限），再把排進來的呼叫送掉。
    QThreadPool::globalInstance()->waitForDone(15000);
    QCoreApplication::sendPostedEvents(self, QEvent::MetaCall);
    self->m_Shutdown.store(true);
    self->m_MarkerWritten = false;
    self->removeOwnMarker();
    // 只等這次剛觸發的上傳。補送執行緒不在 m_Threads，離開時不為了它卡住。
    self->waitForUploads();
}

class LogDrop::FlushThread : public QThread
{
public:
    explicit FlushThread(LogDrop* owner)
        : m_Owner(owner)
    {
    }

    void run() override
    {
        if (g_FlushRunning.exchange(true)) {
            return;
        }
        struct Reset {
            ~Reset()
            {
                g_FlushRunning.store(false);
            }
        } reset;
        try {
            flushSpool(m_Owner);
        } catch (...) {
            qWarning("[VIPLE-LOGDROP] retry failed attempt=0 next=0s reason=internal");
        }
    }

private:
    LogDrop* m_Owner;
};

void LogDrop::clearSpool(const char* reason)
{
    clearSpoolFiles(reason);
}

// §REVIEW-1215 R046：不修——補送執行緒維持不放進 m_Threads、關閉時不等它（原設計）。納入等待會讓斷網時關閉多卡 20 秒，
// 被中止的那一筆還會多算一次失敗、退避越排越後面。
void LogDrop::flushAsync()
{
    if (m_Shutdown.load() || kEndpoint[0] == '\0') {
        return;
    }
    if (g_FlushRunning.load()) {
        return;
    }
    // 不放進 m_Threads，waitForUploads 就不會等它。物件生在 GUI 執行緒，結束後 deleteLater。
    auto* thread = new FlushThread(this);
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void LogDrop::ensureRetryTimers()
{
    if (kEndpoint[0] == '\0') {
        return;
    }
    if (!autoEnabled()) {
        clearSpool("consent");
    }
    else {
        QMutexLocker lock(&g_SpoolMu);
        reclaimFilesUnlocked(true);
        clearHoldsUnlocked();
    }
    if (m_RetryArmed) {
        return;
    }
    m_RetryArmed = true;
    const int startupMs = static_cast<int>(logdrop_policy::kRetryStartupDelayMs);
    QTimer::singleShot(startupMs, this, [this]() {
        if (m_Shutdown.load()) {
            return;
        }
        flushAsync();
        auto* timer = new QTimer(this);
        timer->setInterval(static_cast<int>(logdrop_policy::kRetryPeriodMs));
        QObject::connect(timer, &QTimer::timeout, this, [this]() {
            if (!m_Shutdown.load()) {
                flushAsync();
            }
        });
        timer->start();
    });
}
