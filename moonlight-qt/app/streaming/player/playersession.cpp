// VipleStream 2.0 §VR-PLAYER — 見 playersession.h。

#include "playersession.h"
#include "certscope.h"  // §VR-PLAYER-PIN

#include "backend/hostwake.h"  // §HOST-ASLEEP
#include "backend/identitymanager.h"
#include "backend/medialibrary.h"
#include "backend/webresolver.h"
#include "streaming/xr/xrcontext.h"
#include "streaming/xr/xrvideo.h"

#include <Limelight.h>
#include <SDL.h>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSslCertificate>
#include <QStandardPaths>
#include <QStringList>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
}

namespace player {

namespace {

// 螢幕大小的三個預設：距離（公尺）與水平張角（度）。中＝坐在電影院中間
struct ScreenPreset {
    const char* label;
    float distanceM;
    float fovDeg;
};
const ScreenPreset kScreens[] = {{"Screen S", 2.0f, 50.0f}, {"Screen M", 3.0f, 70.0f}, {"Screen L", 4.0f, 95.0f}};

// 控制列：播放中這麼久沒有互動就收起
constexpr uint64_t kPanelAutoHideNs = 5000000000ull;
// 控制列重畫的間隔（時間在走）
constexpr uint64_t kPanelRedrawNs = 250000000ull;
// 內容沒變也最多隔這麼久重送一次：上傳連續失敗太多次時 XR 那邊會放棄那一張，要有人再給它
constexpr uint64_t kPanelResendNs = 5000000000ull;
// 搖桿：推過這個值才算；按住時每隔多久再觸發一次
constexpr float kStickOn = 0.7f;
constexpr uint64_t kStickSeekRepeatNs = 500000000ull;
constexpr uint64_t kStickVolRepeatNs = 250000000ull;
constexpr int kDepthMax = 10;
constexpr float kDepthDistStep = 1.15f;   // 平面螢幕：每格距離乘以這個（張角不變，看起來一樣大、只是比較遠）
constexpr float kDepthEyeStepDeg = 0.1f;  // 180°／360°：每格每一眼往外轉幾度（10 格＝兩眼共 2°，背景要稍微往外張，再多會不舒服）
// 沒有聲音的片：落後超過這麼多就把時鐘對齊到目前這一張（網路卡住之後不要一路丟幀追上去）
constexpr double kVideoOnlyRebaseSec = 0.25;

// 格式按鈕依序切換的清單
const char* const kFormatCycle[] = {"flat", "flat-sbs", "flat-tb", "180-sbs", "180-mono", "360-mono", "360-tb", "360-sbs", "360eac-mono",
                                    "fisheye-sbs", "fisheye-mono"};

QString formatLabel(const playerfmt::Format& f)
{
    QString s;
    switch (f.projection) {
    case playerfmt::Projection::Flat: s = QStringLiteral("2D"); break;
    case playerfmt::Projection::Equirect180: s = QStringLiteral("180°"); break;
    case playerfmt::Projection::Equirect360: s = QStringLiteral("360°"); break;
    case playerfmt::Projection::Eac360: s = QStringLiteral("360° EAC"); break;
    case playerfmt::Projection::Fisheye: s = QStringLiteral("Fisheye %1°").arg(f.fisheyeFov()); break;
    }
    if (f.stereo == playerfmt::Stereo::LeftRight) {
        s = f.projection == playerfmt::Projection::Flat ? QStringLiteral("3D SBS") : s + QStringLiteral(" SBS");
    }
    else if (f.stereo == playerfmt::Stereo::TopBottom) {
        s = f.projection == playerfmt::Projection::Flat ? QStringLiteral("3D TB") : s + QStringLiteral(" TB");
    }
    return s;
}

// 依片源幀率選顯示更新率：每張佔整數格最順。25／50 fps 要 100 Hz（頭盔沒有就由 runtime 選最接近的）
float preferredHzFor(double fps)
{
    if (fps > 0.0 && (std::fabs(fps - 25.0) < 0.1 || std::fabs(fps - 50.0) < 0.1)) {
        return 100.0f;
    }
    return 120.0f;
}

QString historyKey(const QString& source)
{
    return QStringLiteral("player/history/") +
           QString::fromLatin1(QCryptographicHash::hash(source.toUtf8(), QCryptographicHash::Sha1).toHex().left(16));
}

// §VR-PLAYER-DETECT：「同一個資料夾」的設定鍵。本機檔＝所在資料夾；host 的分享檔＝主機＋分享資料夾＋子資料夾；網址＝主機＋路徑的上一層。
// 網站的影片（YouTube 等）沒有資料夾，回空字串
QString folderKey(const QString& source)
{
    QString folder;
    const QUrl u(source);
    if (u.path() == QLatin1String("/viple/media/file")) {
        const QUrlQuery q(u);
        const QString path = q.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
        const int slash = path.lastIndexOf(QLatin1Char('/'));
        folder = u.host() + QLatin1Char('|') + q.queryItemValue(QStringLiteral("root")) + QLatin1Char('|') +
                 (slash >= 0 ? path.left(slash) : QString());
    }
    else if (u.isLocalFile() || !source.contains(QLatin1String("://"))) {
        folder = QFileInfo(u.isLocalFile() ? u.toLocalFile() : source).absolutePath();
    }
    else if (!WebResolver::needsResolve(source)) {
        const QString path = u.path();
        folder = u.host() + path.left(std::max(0, static_cast<int>(path.lastIndexOf(QLatin1Char('/')))));
    }
    if (folder.isEmpty()) {
        return QString();
    }
    return QStringLiteral("player/folders/") +
           QString::fromLatin1(QCryptographicHash::hash(folder.toUtf8(), QCryptographicHash::Sha1).toHex().left(16)) + QStringLiteral("/format");
}

// §VR-PLAYER-PIN：certscope.h 不依賴 Qt，判斷要用的幾項先抄出來
playercert::HostCert hostCertOf(const QSslCertificate& cert)
{
    playercert::HostCert c;
    c.pem = cert.toPem().toStdString();
    const QStringList commonNames = cert.subjectInfo(QSslCertificate::CommonName);
    for (const QString& cn : commonNames) {
        c.commonNames.push_back(cn.toStdString());
    }
    const auto altNames = cert.subjectAlternativeNames();
    for (auto it = altNames.begin(); it != altNames.end(); ++it) {
        if (it.key() == QSsl::DnsEntry) {
            c.dnsNames.push_back(it.value().toStdString());
        }
        else {
            c.otherAltNames = true;
        }
    }
    c.selfSigned = cert.isSelfSigned();
    return c;
}

}  // namespace

PlayerSession::PlayerSession(const Config& config, QObject* parent) : QObject(parent), m_Config(config) {}

PlayerSession::~PlayerSession()
{
    requestStop();
    if (m_Thread.joinable()) {
        m_Thread.join();
    }
    if (m_SubThread.joinable()) {
        m_SubThread.join();
    }
}

void PlayerSession::start()
{
    m_Thread = std::thread([this] { threadMain(); });
}

void PlayerSession::requestStop()
{
    m_Stop.store(true, std::memory_order_release);
    // §REVIEW-1215 R056：叫停正在跑的 yt-dlp 解析（resolve() 週期檢查這個旗標），避免關閉卡在 45 秒逾時
    WebResolver::setResolveCancel(true);
    // §MEDIA-QUALITY：換來源時兩個都在用（另一個可能正在背景開檔），兩個都要中斷
    m_MediaSlots[0].abort();
    m_MediaSlots[1].abort();
}

void PlayerSession::threadMain()
{
    QString error;
    const int rc = run(&error);
    QMetaObject::invokeMethod(this, [this, rc, error]() { emit finished(rc, error); }, Qt::QueuedConnection);
}

void PlayerSession::post(Cmd c, double v)
{
    std::lock_guard<std::mutex> lk(m_CmdMutex);
    m_Cmds.push_back({c, v});
}

int PlayerSession::run(QString* error)
{
    m_StartNs = steadyNowNs();
    // §REVIEW-1215 R056：新的一場先清掉上一場／介面留下的解析取消旗標（先清再查 m_Stop，才不會蓋掉 requestStop 的取消）
    WebResolver::setResolveCancel(false);
    if (m_Stop.load(std::memory_order_acquire)) {
        return 0;
    }

    // ── 1. 開影片（先開：要照幀率選顯示更新率）──
    MediaOptions mo;
    mo.url = m_Config.source.toStdString();
    mo.audioUrl = m_Config.audioSource.toStdString();
    mo.hwDecode = m_Config.hwDecode;
    mo.volume = m_Config.volume;
    mo.userAgent = m_Config.userAgent.toStdString();
    mo.httpHeaders = m_Config.httpHeaders.toStdString();
    // §VR-PLAYER（V3）：host 分享的影片要用配對憑證連（server 只讓配對過的 client 進來）。FFmpeg 的 TLS 只吃檔案，
    // 寫到 app 自己的快取資料夾（只有自己能讀），結束時刪掉
    QString tlsCert, tlsKey;
    // §REVIEW-1118B：只看字串的話，網頁把影片來源指到 https://任意主機/viple/media/file 就能讓我們對它出示配對憑證。
    // 改成只認媒體庫記下的已配對電腦端點（主機與埠都要對上、路徑要完全相同）。
    const bool looksLikeHostShare = m_Config.source.contains(QLatin1String("/viple/media/file")) && m_Config.source.startsWith(QLatin1String("https://"));
    const bool certAllowed = looksLikeHostShare && MediaLibrary::isCertEndpoint(QUrl(m_Config.source));
    if (looksLikeHostShare && !certAllowed) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PLAYER] source looks like a host share but its host is not a known paired PC; not presenting the client certificate");
    }
    // §VR-PLAYER-PIN：反過來，我們也要確定連到的是那一台。拿配對時存下來的主機憑證去驗（原本完全不驗，同一個網路上的人可以
    // 冒充主機，看到檔案路徑、塞任意內容給解碼器）。同一個端點可能對到不只一張，照順序試
    QStringList pinFiles;
    bool pinClockOff = false;
    playercert::PinPlan pinPlan;
    if (certAllowed) {
        const QList<QSslCertificate> hostCerts = MediaLibrary::hostCertificates(QUrl(m_Config.source));
        if (hostCerts.isEmpty()) {
            // 記得這個端點、卻一張憑證都沒有：電腦已經從清單刪掉。分不出對方是誰，就不連
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-PIN] no saved certificate for this PC; not connecting to it");
            *error = QStringLiteral("this PC is no longer in the computer list; add it again to play its videos");
            return 3;
        }
        std::vector<playercert::HostCert> certs;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (const QSslCertificate& cert : hostCerts) {
            certs.push_back(hostCertOf(cert));
            pinClockOff = pinClockOff || now < cert.effectiveDate() || now > cert.expiryDate();
        }
        pinPlan = playercert::planPins(certs, playercert::isGnuTlsBackend(avformat_configuration()));
        if (pinPlan.pins.empty()) {
            // 使用者自己換過主機憑證、而且是 FFmpeg 驗不了的那種。照原本的方式播（串流本身不受影響，那邊是自己比對憑證）
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-PIN] the PC is NOT verified for this video: %s", pinPlan.reason.c_str());
        }
        if (pinClockOff) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLAYER-PIN] this device's clock is outside the validity period of the PC's certificate");
        }
    }
    if (certAllowed) {
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        QDir().mkpath(dir);
        tlsCert = dir + QStringLiteral("/player-client-cert.pem");
        tlsKey = dir + QStringLiteral("/player-client-key.pem");
        auto writePrivate = [](const QString& path, const QByteArray& data) {
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                return false;
            }
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            return f.write(data) == data.size();
        };
        if (!writePrivate(tlsCert, IdentityManager::get()->getCertificate()) || !writePrivate(tlsKey, IdentityManager::get()->getPrivateKey())) {
            QFile::remove(tlsCert);
            QFile::remove(tlsKey);
            *error = QStringLiteral("could not prepare the client certificate");
            return 3;
        }
        mo.tlsCertFile = tlsCert.toStdString();
        mo.tlsKeyFile = tlsKey.toStdString();
        for (const playercert::Pin& pin : pinPlan.pins) {
            const QString path = dir + QStringLiteral("/player-host-cert-%1.pem").arg(pinFiles.size());
            if (!writePrivate(path, QByteArray::fromStdString(pin.pem))) {
                // 寫不出來就不要退回不驗；把已經寫的收掉
                for (const QString& f : pinFiles + QStringList {path, tlsCert, tlsKey}) {
                    QFile::remove(f);
                }
                *error = QStringLiteral("could not prepare the PC's certificate");
                return 3;
            }
            pinFiles.append(path);
            mo.tlsPins.push_back({path.toStdString(), pin.verifyHost});
        }
        mo.wakeHost = HostWake::senderFor(QUrl(m_Config.source));  // §HOST-ASLEEP
    }
    struct TlsCleanup {
        QString cert, key;
        QStringList pins;
        ~TlsCleanup()
        {
            if (!cert.isEmpty()) {
                QFile::remove(cert);
                QFile::remove(key);
            }
            for (const QString& pin : pins) {
                QFile::remove(pin);
            }
        }
    } tlsCleanup{tlsCert, tlsKey, pinFiles};
    // 從上次停下的地方繼續（沒指定起點、而且上次沒播完）
    QSettings settings;
    const QString hkey = historyKey(m_Config.source);
    if (m_Config.startSec <= 0.0) {
        const double last = settings.value(hkey + QStringLiteral("/position"), 0.0).toDouble();
        const double dur = settings.value(hkey + QStringLiteral("/duration"), 0.0).toDouble();
        if (last > 10.0 && (dur <= 0.0 || last < dur - 15.0)) {
            mo.startSec = last;
        }
    }
    else {
        mo.startSec = m_Config.startSec;
    }
    // §VR-PLAYER（V4）：YouTube 等網站的頁面網址先經 yt-dlp 換成影像／音訊網址（頭盔裡這段時間還沒有畫面）
    QString webTitle;
    QString webProjection;
    const bool web = WebResolver::needsResolve(m_Config.source);
    // YouTube 偶爾給出一開就 403 的影像網址（同一支片重新解析一次就好）：網站來源開失敗時重新解析、再開一次
    for (int attempt = 0;; attempt++) {
        // §REVIEW-1215 R056：requestStop() 之後不要再重試解析或開新連線
        if (m_Stop.load(std::memory_order_acquire)) {
            m_Media->close();
            return 0;
        }
        if (web) {
            const uint64_t r0 = steadyNowNs();
            const WebResolver::Result wr = WebResolver::resolve(m_Config.source, 45000);
            if (m_Stop.load(std::memory_order_acquire)) {
                // §REVIEW-1215 R056：解析被 requestStop() 取消／期間收到結束要求，直接正常結束
                m_Media->close();
                return 0;
            }
            if (!wr.ok) {
                *error = wr.error;
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] web resolve failed: %s", qPrintable(wr.error));
                return 3;
            }
            mo.url = wr.videoUrl.toStdString();
            mo.audioUrl = wr.audioUrl.toStdString();
            if (!wr.userAgent.isEmpty()) {
                mo.userAgent = wr.userAgent.toStdString();
            }
            if (!wr.headers.isEmpty()) {
                mo.httpHeaders = wr.headers.toStdString();
            }
            webTitle = wr.title;
            webProjection = wr.projection;
            m_WebVideo.clear();
            for (const WebResolver::VideoChoice& c : wr.videoChoices) {
                m_WebVideo.append({c.label, c.url});
            }
            m_WebVideoIdx = wr.videoChoice;
            m_WebSubs.clear();
            for (const WebResolver::SubtitleTrack& t : wr.subtitles) {
                m_WebSubs.append({t.lang, t.name, t.url, t.automatic});
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] web choices: %d qualities (now %s), %d subtitle tracks",
                        static_cast<int>(m_WebVideo.size()),
                        m_WebVideoIdx >= 0 ? qPrintable(m_WebVideo[m_WebVideoIdx].label) : "fixed",
                        static_cast<int>(m_WebSubs.size()));
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] web resolved in %llu ms: %s%s%s projection=%s",
                        static_cast<unsigned long long>((steadyNowNs() - r0) / 1000000ull), wr.audioUrl.isEmpty() ? "single stream" : "video+audio",
                        wr.isLive ? " (live)" : "", wr.title.isEmpty() ? "" : " - title known",
                        wr.projection.isEmpty() ? "none" : qPrintable(wr.projection));
        }
        std::string err;
        if (m_Media->open(mo, &err)) {
            break;
        }
        m_Media->close();
        if (m_Stop.load(std::memory_order_acquire)) {
            // §REVIEW-1215 R056：open() 是被 abort() 打斷的；close() 會把 m_Abort 清掉，要在重試前就看 m_Stop，不能再跑一輪解析
            return 0;
        }
        if (web && attempt == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] open failed (%s): resolving the page again", err.c_str());
            continue;
        }
        *error = QString::fromStdString(err);
        if (pinClockOff && !mo.tlsPins.empty()) {
            // §VR-PLAYER-PIN：時鐘不對時憑證一定驗不過，光說「連不上」使用者找不到原因
            *error += QStringLiteral(" - check the date and time on this device and on the PC");
        }
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] open failed: %s", err.c_str());
        return 3;
    }
    if (m_Stop.load(std::memory_order_acquire)) {
        // §REVIEW-1215 R056：開檔期間收到結束要求，不繼續準備播放與 XR
        m_Media->close();
        return 0;
    }
    // XR 還要一兩秒才起來：先停住，起來之後才開始播（不然開頭那幾秒的幀全都晚了、聲音先跑）
    m_Media->setPaused(true);
    const MediaInfo& info = m_Media->info();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] opened in %llu ms: %s start=%.1f s",
                static_cast<unsigned long long>((steadyNowNs() - m_StartNs) / 1000000ull), m_Media->describe().c_str(),
                mo.startSec);
    // §MEDIA-QUALITY：畫質選項（影片模式選片頁的「畫質」，player/quality：auto／original）。主機分享的檔才有轉檔
    {
        const bool original = settings.value(QStringLiteral("player/quality"), QStringLiteral("auto")).toString() == QLatin1String("original");
        m_Quality.reset(original ? playerquality::Mode::Original : playerquality::Mode::Auto, false);
        m_BaseOpts = mo;
        if (m_Media->pinUsed() >= 0 && static_cast<size_t>(m_Media->pinUsed()) < m_BaseOpts.tlsPins.size()) {
            // §VR-PLAYER-PIN：之後的連線（轉檔串流、換回原檔）只用剛才驗過的那一組
            m_BaseOpts.tlsPins = {m_BaseOpts.tlsPins[static_cast<size_t>(m_Media->pinUsed())]};
        }
        m_HostShare = certAllowed && !web;
        m_OrigWidth = info.width;
        m_OrigHeight = info.height;
        m_OrigFps = info.fps;
        m_DurationSec = info.durationSec;
        if (m_HostShare && !original && info.durationSec > 0.0) {
            fetchTranscodeCaps();
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] mode=%s host-share=%d transcode=%s queue=%.0f s",
                    original ? "original" : "auto", m_HostShare ? 1 : 0, m_TranscodeCodec.empty() ? "no" : m_TranscodeCodec.c_str(),
                    playerquality::kQueueGoalSec);
    }

    // 遠近：這支片上次調的
    m_Depth = std::clamp(settings.value(hkey + QStringLiteral("/depth"), 0).toInt(), -kDepthMax, kDepthMax);

    // 畫面格式（§VR-PLAYER-DETECT，2026-12-01 起）：使用者指定 > 上次在這支片手動選的 > 自動判斷
    // （中繼資料、檔名、同一個資料夾手動選過的、畫面內容加權，formatdetect.h）
    m_FolderKey = folderKey(m_Config.source);
    QString fmtText = m_Config.format;
    bool remembered = false;
    if (fmtText.isEmpty() || fmtText == QLatin1String("auto")) {
        fmtText = settings.value(hkey + QStringLiteral("/format"), QStringLiteral("auto")).toString();
        remembered = fmtText != QLatin1String("auto");
    }
    // 檔名標記：本機檔用檔名、網址用路徑；網站的影片（V4）用片名（YouTube 的 DASH 串流不一定帶 360° 中繼資料，
    // 片名裡常有「360°」「VR180」）
    // （片名裡的 / 與 . 換成空白：判斷規則會把它們當成路徑與副檔名）
    // host 的分享檔案（V3）：真正的檔名在網址的 path 參數裡
    const QUrl srcUrl(m_Config.source);
    const QString sharedName = srcUrl.path() == QLatin1String("/viple/media/file")
                                   ? QFileInfo(QUrlQuery(srcUrl).queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded)).fileName()
                                   : QString();
    const QString fileName = !webTitle.isEmpty() ? QString(webTitle).replace(QLatin1Char('/'), QLatin1Char(' ')).replace(QLatin1Char('.'), QLatin1Char(' '))
                             : !sharedName.isEmpty() ? sharedName
                             : QUrl(m_Config.source).isLocalFile() || !m_Config.source.contains(QLatin1String("://"))
                                 ? QFileInfo(m_Config.source).fileName()
                                 : QUrl(m_Config.source).path();
    if (playerfmt::parse(fmtText.toStdString(), &m_Format)) {
        m_FormatSource = remembered ? playerfmt::Source::Remembered : playerfmt::Source::User;
    }
    else {
        m_DetectInputs = playerdetect::Inputs();
        m_DetectInputs.hints = info.hints;
        m_DetectInputs.fileName = fileName.toStdString();
        m_DetectInputs.folderFormat = m_FolderKey.isEmpty() ? std::string() : settings.value(m_FolderKey).toString().toStdString();
        m_DetectInputs.frameAspect = info.frameAspect;
        const playerdetect::Decision d = playerdetect::decide(m_DetectInputs);
        m_Format = d.format;
        m_FormatSource = d.source;
        m_DetectConf = d.confidence;
        m_FormatOrder.clear();
        for (const playerdetect::Candidate& c : d.ranked) {
            m_FormatOrder.push_back(playerfmt::name(c.format));
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-DETECT] before picture analysis: %s conf=%.2f (%s)%s",
                    playerfmt::name(d.format).c_str(), d.confidence, d.why.c_str(),
                    m_DetectInputs.folderFormat.empty() ? "" : " folder-pref");
        if (info.hints.multiView) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-DETECT] MV-HEVC spatial video: the decoder gives the left view only, showing it in 2D");
        }
        // 畫面分析：設定可關（影片模式選片頁的「從畫面判斷格式」，player/autoDetect）；中繼資料已經把投影與立體都說清楚的不必分析
        const bool metaSure = d.source == playerfmt::Source::Metadata && d.confidence >= 0.97;
        m_DetectPending = settings.value(QStringLiteral("player/autoDetect"), true).toBool() && !metaSure;
    }
    // 網站說了投影（YouTube 的 projectionType，經 yt-dlp）：以它為準。2026-11-02 使用者回報三支 YouTube 360° 片都判錯：
    // 那幾支其實是等距柱狀（equi），舊規則「YouTube 的 360° 一律當 EAC」把它們都轉成了 EAC
    //   - equi*：等距柱狀，不轉 EAC；容器沒說投影（判成平面）時補成 360°；equi_threed_top_bottom＝上下立體
    //   - mesh：網格投影，YouTube 的 360° 是等角立方體（EAC），容器裡的標記 FFmpeg 不認得（mp4 是 ytmp、webm 是 mesh）
    //   - 沒說：照舊（YouTube 的 360° 當 EAC）
    const QString host = QUrl(m_Config.source).host().toLower();
    const bool youtube = host.endsWith(QLatin1String("youtube.com")) || host == QLatin1String("youtu.be");
    if (!webProjection.isEmpty()) {
        m_DetectPending = false;  // 網站說了投影，以它為準（下面），不分析畫面
    }
    if (m_FormatSource != playerfmt::Source::User && m_FormatSource != playerfmt::Source::Remembered) {
        if (webProjection.startsWith(QLatin1String("equi"))) {
            if (m_Format.projection == playerfmt::Projection::Flat || m_Format.projection == playerfmt::Projection::Eac360) {
                m_Format.projection = playerfmt::Projection::Equirect360;
                m_FormatSource = playerfmt::Source::Metadata;
            }
            if (webProjection.contains(QLatin1String("top_bottom"))) {
                m_Format.stereo = playerfmt::Stereo::TopBottom;
                m_FormatSource = playerfmt::Source::Metadata;
            }
        }
        else if (m_Format.projection == playerfmt::Projection::Equirect360 &&
                 (webProjection == QLatin1String("mesh") || (webProjection.isEmpty() && youtube))) {
            m_Format.projection = playerfmt::Projection::Eac360;
        }
        else if (m_Format.projection == playerfmt::Projection::Flat && webProjection == QLatin1String("mesh")) {
            m_Format.projection = playerfmt::Projection::Eac360;
            m_FormatSource = playerfmt::Source::Metadata;
        }
    }
    keepFormatInOrder();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] format %s (from %s)", playerfmt::name(m_Format).c_str(),
                playerfmt::sourceName(m_FormatSource));
    // §VR-PLAYER-DETECT：另一條執行緒解幾張分散的畫面（軟體解碼、不碰播放用的硬體解碼器），做完由 pollDetect() 收
    struct ProbeStop {
        PlayerSession* s;
        ~ProbeStop() { s->stopProbe(); }
    } probeStop{this};
    if (m_Stop.load(std::memory_order_acquire)) {
        // §REVIEW-1215 R056：結束要求已到，不再起畫面分析執行緒與 XR
        m_Media->close();
        return 0;
    }
    if (m_DetectPending) {
        MediaOptions po = mo;
        po.enableAudio = false;
        po.audioUrl.clear();
        po.startSec = 0.0;
        m_ProbeWaitNs = steadyNowNs();
        m_ProbeThread = std::thread([this, po, waitFrom = m_ProbeWaitNs]() {
            player::MediaPipeline probe;
            {
                std::unique_lock<std::mutex> lk(m_ProbeMutex);
                // 等 pollDetect() 放行。還在帶起 XR（還沒開始播）時沒有人呼叫它，自己看存了多少：這段時間本來就夠判斷完，
                // 第一張影像出來就是對的格式
                while (!m_ProbeCv.wait_for(lk, std::chrono::milliseconds(50), [this] { return m_ProbeGo || m_ProbeCancel; })) {
                    if (!m_Playing.load() && m_Media->queuedVideoSec() >= playerbuffer::kSpareSec) {
                        m_ProbeGo = true;
                    }
                }
                if (m_ProbeCancel) {
                    return;
                }
                m_ProbeMedia = &probe;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-DETECT] picture analysis starts after %.1f s",
                        static_cast<double>(steadyNowNs() - waitFrom) / 1e9);
            playerprobe::Params pp;
            playerprobe::Result r;
            std::string err;
            const bool ok = probe.probeStillsFrom(po, pp, &r, &err);
            {
                std::lock_guard<std::mutex> lk(m_ProbeMutex);
                m_ProbeMedia = nullptr;
            }
            probe.close();
            std::lock_guard<std::mutex> lk(m_ProbeMutex);
            m_ProbeResult = std::move(r);
            m_ProbeOk = ok;
            m_ProbeErr = err;
            m_ProbeDone = true;
        });
    }
    m_PanelState.title = !m_Config.title.isEmpty() ? m_Config.title
                         : !webTitle.isEmpty()     ? webTitle
                         : !info.title.empty()     ? QString::fromStdString(info.title)
                                                   : QFileInfo(fileName).completeBaseName();
    m_PanelState.durationSec = info.durationSec;
    m_PanelState.seekable = info.seekable;

    // ── 2. XR ──
    // §REVIEW-1215 R056：requestStop() 之後不建立 XR（bringUp 最多要等 15 秒）
    if (m_Stop.load(std::memory_order_acquire)) {
        m_Media->close();
        return 0;
    }
    const int preset = std::clamp(m_Config.screenPreset, 0, 2);
    if (m_Config.sharedXr != nullptr) {
        // §VR-SHELL：VR 介面的 session。螢幕先留著介面（載入中），第一張影像要交出去時才換（showVideo）
        m_Xr = m_Config.sharedXr;
        m_OwnXr = false;
        if (!m_Xr->isRunning() || m_Xr->video() == nullptr) {
            *error = QStringLiteral("XR video path unavailable");
            m_Xr = nullptr;
            m_Media->close();
            return 2;
        }
        m_Xr->setPreferredRefreshHz(preferredHzFor(info.fps));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] using the VR interface's XR session");
    }
    else if (!m_Config.noXr) {
        XrContext::Options xo;
        xo.player = true;
        xo.quadDistanceM = kScreens[preset].distanceM;
        xo.quadFovDeg = kScreens[preset].fovDeg;
        xo.preferredRefreshHz = preferredHzFor(info.fps);
        xo.testPointer = m_Config.testPointer;
        xo.dumpFramePath = m_Config.dumpFramePath;
        // 手把（使用者 2026-10-19 的配戴回饋：控制列收起來後手把完全沒反應）：扳機（沒指在控制列上）＝開關控制列、
        // A＝播放／暫停、B＝離開回選片頁、握把＝置中；搖桿左右＝後退／前進 10 秒、上下＝音量（onStick）
        xo.inputSink.playerButton = [this](XrInputSink::PlayerButton b) { inputButton(static_cast<int>(b)); };
        xo.inputSink.menu = [this]() { inputMenu(); };
        xo.inputSink.stick = [this](float x, float y) { inputStick(x, y); };
        xo.inputSink.panel = [this](float u, float v) { inputPanel(u, v); };
        xo.inputSink.panelClick = [this](float u, float v) { inputPanelClick(u, v); };
        if (!m_Config.xrRuntimeJson.isEmpty()) {
            qputenv("XR_RUNTIME_JSON", QFile::encodeName(m_Config.xrRuntimeJson));
        }
        m_Xr = new XrContext(xo);
        QString xerr;
        const bool up = m_Xr->bringUp(15000, &xerr);
        // §REVIEW-1215 R056：bringUp 期間收到結束要求就馬上收尾，不進播放迴圈
        if (m_Stop.load(std::memory_order_acquire)) {
            if (up) {
                m_Xr->shutdown();
            }
            // §REVIEW-1215 R072／§XR-OWNER：放生的 frame thread 或影像 render thread 回來還會碰它，寧可洩漏不刪（比照 XrShell）
            xrexit::OwnerInput ownerIn;
            ownerIn.ownsContext = true;
            ownerIn.bringUpSucceeded = up;
            ownerIn.shutdownDone = true;
            ownerIn.threadDetached = m_Xr->frameThreadDetached();
            const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
            if (ownerPlan.deleteContext) {
                delete m_Xr;
            }
            else if (ownerPlan.keepLeaked) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-WATCHDOG] keeping the XR context alive: a thread was detached");
            }
            m_Xr = nullptr;
            m_Media->close();
            return 0;
        }
        if (!up) {
            *error = QStringLiteral("XR: ") + xerr;
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] XR bring-up failed: %s", qPrintable(xerr));
            // §XR-OWNER：bringUp() 失敗前影像 render thread 可能已起跑並在收尾時被放生；那時不可 delete。
            xrexit::OwnerInput ownerIn;
            ownerIn.ownsContext = true;
            ownerIn.bringUpSucceeded = false;
            ownerIn.shutdownDone = true;
            ownerIn.threadDetached = m_Xr->frameThreadDetached();
            const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
            if (ownerPlan.deleteContext) {
                delete m_Xr;
            }
            else if (ownerPlan.keepLeaked) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-XR-WATCHDOG] keeping the failed XR context alive: a thread was detached during bring-up");
            }
            m_Xr = nullptr;
            m_Media->close();
            return 2;
        }
        if (m_Xr->video() == nullptr) {
            *error = QStringLiteral("XR video path unavailable");
            m_Xr->shutdown();
            xrexit::OwnerInput ownerIn;
            ownerIn.ownsContext = true;
            ownerIn.bringUpSucceeded = true;
            ownerIn.shutdownDone = true;
            ownerIn.threadDetached = m_Xr->frameThreadDetached();
            const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
            if (ownerPlan.deleteContext) {
                delete m_Xr;
            }
            else if (ownerPlan.keepLeaked) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-WATCHDOG] keeping the XR context alive: a thread was detached");
            }
            m_Xr = nullptr;
            m_Media->close();
            return 2;
        }
    }
    applyFormat();
    applyScreen();  // 套用這支片記住的遠近（也設好控制列上的標籤）
    m_Media->setPaused(false);
    m_Quality.restart(static_cast<double>(steadyNowNs() - m_StartNs) / 1e9);  // §MEDIA-QUALITY：緩衝從空的開始
    m_PanelShownNs = steadyNowNs();
    m_LastInteractNs.store(m_PanelShownNs);
    // 字幕：上次在 VR 裡選過某個語言，這支片有就直接開（同 YouTube 記住字幕語言）
    {
        const QString subLang = settings.value(QStringLiteral("player/subtitleLang")).toString();
        for (int i = 0; !subLang.isEmpty() && i < m_WebSubs.size(); i++) {
            if (m_WebSubs[i].lang == subLang) {
                selectSubtitle(i);
                break;
            }
        }
    }
    updateLabels();
    updatePanel(true);

    // ── 3. 呈現迴圈 ──
    m_Playing.store(true);
    playersync::Lock lock;
    int lastSerial = -1;
    bool previewPending = false;
    int rc = 0;
    // §REVIEW-1215 R056：換畫質途中（pipeline 已關）收到結束要求時，收尾沿用關閉前的位置，不可把續播位置存成 0
    double closedAtPos = -1.0;
    m_WinStartNs = steadyNowNs();
    // --no-xr：假的 120 Hz 格點（挑影像在顯示前 27 ms）
    playersync::Grid fake;
    fake.periodNs = 8333333;
    fake.wakeNs = steadyNowNs();
    fake.displayNs = fake.wakeNs + 27000000;
    while (!m_Stop.load(std::memory_order_acquire)) {
        const uint64_t now = steadyNowNs();
        const double elapsed = static_cast<double>(now - m_StartNs) / 1e9;
        if (!m_Config.testScript.isEmpty()) {
            runTestScript(elapsed);
        }
        if (m_Config.durationSec > 0 && elapsed > m_Config.durationSec) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] dev: --duration %d s reached", m_Config.durationSec);
            break;
        }
        handleCommands();
        pollDetect();  // §VR-PLAYER-DETECT
        m_Media->pumpBuffering();  // §VR-PLAYER-BUF
        if (m_Stop.load()) {
            break;
        }
        // §MEDIA-QUALITY：自動降畫質／升回原檔、轉檔中的跳轉、原始畫質的提示
        if (pumpQuality()) {
            if (m_QualityFatalPos >= 0.0) {
                closedAtPos = m_QualityFatalPos;  // 重開到一半收到結束要求、或開不回來：續播位置用關之前的
            }
            if (!m_QualityFatal.isEmpty()) {
                *error = m_QualityFatal;
                rc = 3;
                break;
            }
            if (m_QualityFatalPos >= 0.0) {
                break;
            }
            lock.reset();
            lastSerial = -1;
            m_LastSlotAbs = INT64_MIN;
            applyFormat();
            updatePanel(true);
            continue;
        }
        if (m_ReopenTo >= 0) {
            // 換畫質：只換影像那一條（聲音同一條網址），從目前位置接著播。重開這段（約 1 秒）頭盔裡停在最後一張
            const int to = m_ReopenTo;
            m_ReopenTo = -1;
            const double pos = m_Media->position();
            const bool wasPaused = m_Media->paused();
            const std::string oldUrl = mo.url;
            mo.volume = m_Media->volume();
            // §REVIEW-1215 R056：改讀 atomic 的 usesV4l2m2m()，不要在解碼執行緒可能退軟解的同時讀 m_Info.decoder
            if (mo.hwDecode && !m_Media->usesV4l2m2m()) {
                // 這一場已經從硬體解碼退回軟體了（同一條串流硬體解不了）：重開時直接用軟體，不要再錯 30 張
                mo.hwDecode = false;
            }
            mo.startSec = pos;
            m_PanelState.buffering = true;
            updatePanel(true);
            const uint64_t r0 = steadyNowNs();
            m_Media->close();
            if (m_Stop.load(std::memory_order_acquire)) {
                // §REVIEW-1215 R056：換畫質重開時收到結束要求，不再開新連線（close() 已把 m_Abort 清掉）
                closedAtPos = pos;
                break;
            }
            mo.url = m_WebVideo[to].url.toStdString();
            std::string err;
            bool ok = m_Media->open(mo, &err);
            if (ok) {
                m_WebVideoIdx = to;
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] quality %s failed (%s): back to %s",
                            qPrintable(m_WebVideo[to].label), err.c_str(), qPrintable(m_WebVideo[m_WebVideoIdx].label));
                m_Media->close();
                if (m_Stop.load(std::memory_order_acquire)) {
                    // §REVIEW-1215 R056：第一次重開失敗期間收到結束要求，不再退回舊畫質重試
                    closedAtPos = pos;
                    break;
                }
                mo.url = oldUrl;
                ok = m_Media->open(mo, &err);
            }
            if (!ok) {
                *error = QString::fromStdString(err);
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] reopen failed: %s", err.c_str());
                rc = 3;
                break;
            }
            m_Media->setPaused(wasPaused);
            lock.reset();
            lastSerial = -1;
            m_LastSlotAbs = INT64_MIN;
            applyFormat();  // 長寬比可能不一樣（也只有螢幕已經是影像時才動 XR）
            updateLabels();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] quality -> %s at %.1f s in %llu ms: %s",
                        qPrintable(m_WebVideo[m_WebVideoIdx].label), pos,
                        static_cast<unsigned long long>((steadyNowNs() - r0) / 1000000ull), m_Media->describe().c_str());
            updatePanel(true);
            continue;
        }
        updateSubtitle();
        if (m_Xr != nullptr && (!m_Xr->isRunning() || m_Xr->isLost())) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] XR session ended (%s)", m_Xr->isLost() ? "lost" : "exit");
            rc = m_Xr->isLost() ? 4 : 0;
            break;
        }
        // 轉檔串流斷掉不在這裡結束：換來源時主機會主動關掉舊的那條，等新的備妥就交接；沒有在換的話下一圈 pumpQuality() 會換回原檔，
        // 真的開不回來才由 m_QualityFatal 結束
        const std::string fatal = m_Active.kbps > 0 ? std::string() : m_Media->fatalError();
        if (!fatal.empty()) {
            *error = m_Media->connectionLost() ? tr("The connection was lost.") : QString::fromStdString(fatal);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] %s", fatal.c_str());
            rc = 3;
            break;
        }
        const bool xcodeCut = m_Active.kbps > 0 && (m_Standby != nullptr || (m_DurationSec > 0.0 && m_Media->position() < m_DurationSec - 2.0));
        if (!m_Ended && !xcodeCut && m_Media->finished()) {  // xcodeCut：主機把轉檔串流關掉，不是播到片尾
            m_Ended = true;
            m_PanelState.ended = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] reached the end (%.1f s)", m_Media->position());
            if (m_Xr == nullptr) {
                break;
            }
            m_PanelVisible = true;  // 播完：顯示控制列（可以倒回去看或離開）
            m_PanelShownNs = now;
        }
        if (now - m_WinStartNs >= 10000000000ull) {
            logWindow(now, false);
        }
        updatePanel(false);

        // 顯示格點
        playersync::Grid g;
        if (m_Xr != nullptr) {
            const XrContext::DisplayTiming dt = m_Xr->displayTiming();
            g.wakeNs = dt.wakeNs;
            g.displayNs = dt.displayNs;
            g.periodNs = dt.periodNs;
        }
        else {
            while (fake.wakeNs + fake.periodNs <= now) {
                fake.wakeNs += fake.periodNs;
                fake.displayNs += fake.periodNs;
            }
            g = fake;
        }
        if (!g.valid()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        double pts = 0.0, npts = 0.0;
        int serial = 0;
        bool haveNext = false;
        if (!m_Media->peekVideo(&pts, &serial, &haveNext, &npts)) {
            // §REVIEW-1103：播完（沒有新影格會來）時睡久一點；seek 會 notify 立刻醒來。
            m_Media->waitVideo(m_Media->finished() ? 20 : 4);
            continue;
        }
        if (serial != lastSerial) {
            lastSerial = serial;
            lock.reset();
            m_LastSlotAbs = INT64_MIN;
            previewPending = true;
        }
        if (m_Media->paused() || (previewPending && m_Media->bufferStatus().holding)) {
            // 暫停中 seek，或跳轉之後第一張還沒顯示就停下來存：把新位置的第一張顯示出來，之後停住
            if (previewPending) {
                previewPending = false;
                AVFrame* f = m_Media->takeVideo();
                if (m_Xr != nullptr && f != nullptr) {
                    showVideo();
                    m_Xr->video()->submit(f);
                }
                av_frame_free(&f);
                m_Previews++;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        uint64_t td = 0, ntd = 0;
        if (!m_Media->mediaToSteady(pts, &td)) {
            // 時鐘還沒開始（開頭、seek 之後等聲音）或斷音緩衝中
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (haveNext && !m_Media->mediaToSteady(npts, &ntd)) {
            haveNext = false;
        }
        if (!m_Media->info().hasAudio && td + static_cast<uint64_t>(kVideoOnlyRebaseSec * 1e9) < now) {
            // 沒有聲音的片落後太多（網路卡住過）：時鐘對齊到這一張，不要一路丟幀
            m_Media->rebaseVideoClock(pts, now + 3 * g.periodNs + g.aheadNs());
            lock.reset();
            continue;
        }
        uint64_t waitUntil = 0;
        const playersync::Action a =
            playersync::decide(g, td, haveNext, ntd, now, &waitUntil, playersync::kRenderBudgetNs, &lock, pts, npts);
        if (a == playersync::Action::Wait) {
            const uint64_t w = waitUntil > now ? waitUntil - now : 0;
            std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<uint64_t>(w, 4000000ull)));
            continue;
        }
        if (a == playersync::Action::Drop) {
            m_Media->dropVideo();
            m_Dropped++;
            continue;
        }
        const playersync::Plan p = playersync::plan(g, td, now, playersync::kRenderBudgetNs, &lock, pts);
        AVFrame* f = m_Media->takeVideo();
        if (f == nullptr) {
            continue;
        }
        if (m_Xr != nullptr) {
            showVideo();
            m_Xr->video()->submit(f);
        }
        av_frame_free(&f);
        previewPending = false;
        if (m_Traced < m_Config.traceFrames) {
            // dev：這一張的影片時間、該被看見的時刻（相對現在）、排到的格（相對最近一次醒來的格點）、
            // td 和那一格差多少、醒來的時刻（相對上一張的醒來時刻）
            static uint64_t s_LastWake = 0;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLAYER] trace pts=%.4f td-now=%.2f ms slot=%lld td-slot=%.2f ms wake+%.3f ms lead=%.2f ms%s",
                        pts, static_cast<double>(static_cast<int64_t>(td - now)) / 1e6, static_cast<long long>(p.slot),
                        static_cast<double>(static_cast<int64_t>(td - p.slotDisplayNs)) / 1e6,
                        s_LastWake != 0 ? static_cast<double>(static_cast<int64_t>(g.wakeNs - s_LastWake)) / 1e6 : 0.0,
                        static_cast<double>(static_cast<int64_t>(p.latchNs - now)) / 1e6, p.late ? " LATE" : "");
            s_LastWake = g.wakeNs;
            m_Traced++;
        }
        lock.update(p.slotDisplayNs, pts);
        m_Submitted++;
        if (p.late) {
            m_Late++;
        }
        m_LeadMinMs = std::min(m_LeadMinMs, static_cast<float>(static_cast<double>(static_cast<int64_t>(p.latchNs - now)) / 1e6));
        // 相鄰兩張相差幾格（節拍是否均勻）。直接用兩張的格點時刻相減再除以週期：格點本身帶著醒來時刻的微小抖動，
        // 拿絕對時間除以週期再取整數，相位剛好在半格附近時會在相鄰兩格之間翻（2026-10-19 頭盔：60 fps 實際全是 2 格，
        // 舊算法卻印出 1／3 交錯）
        const int64_t slotNs = static_cast<int64_t>(p.slotDisplayNs);
        if (m_LastSlotAbs != INT64_MIN) {
            const int64_t d = static_cast<int64_t>(std::floor(static_cast<double>(slotNs - m_LastSlotAbs) / static_cast<double>(g.periodNs) + 0.5));
            m_SlotHist[d <= 0 ? 0 : (d >= 7 ? 7 : d)]++;
        }
        m_LastSlotAbs = slotNs;
    }

    // ── 4. 收尾 ──
    cancelSwitch("stop");  // §MEDIA-QUALITY：還在背景開的來源收掉
    logWindow(steadyNowNs(), true);
    const double pos = closedAtPos >= 0.0 ? closedAtPos : m_Media->position();
    settings.setValue(hkey + QStringLiteral("/source"), m_Config.source);
    settings.setValue(hkey + QStringLiteral("/title"), m_PanelState.title);
    settings.setValue(hkey + QStringLiteral("/position"), m_Ended ? 0.0 : pos);
    settings.setValue(hkey + QStringLiteral("/duration"), info.durationSec);
    settings.setValue(hkey + QStringLiteral("/lastPlayed"), QDateTime::currentSecsSinceEpoch());
    if (m_FormatSource == playerfmt::Source::User || m_FormatSource == playerfmt::Source::Remembered) {
        settings.setValue(hkey + QStringLiteral("/format"), QString::fromStdString(playerfmt::name(m_Format)));
    }
    // §VR-PLAYER-DETECT：這一場手動換過格式＝同一個資料夾的其他片也偏向這個格式（判斷時加分，不是直接套用）
    if (m_FormatTouched && !m_FolderKey.isEmpty()) {
        settings.setValue(m_FolderKey, QString::fromStdString(playerfmt::name(m_Format)));
    }
    if (m_Depth != 0) {
        settings.setValue(hkey + QStringLiteral("/depth"), m_Depth);
    }
    else {
        settings.remove(hkey + QStringLiteral("/depth"));
    }
    settings.sync();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] stopped at %.1f s (rc=%d)", pos, rc);
    // §REVIEW-1215 R056：不修——XrVideo 可能還拿著最後一張 DRM_PRIME 幀，解碼器先釋放後它的緩衝區回呼是否安全要看
    // FFmpeg v4l2m2m 的緩衝區生命週期；調整收尾順序沒有頭盔實測。
    m_Media->close();
    if (m_SubThread.joinable()) {
        m_SubThread.join();
    }
    if (m_Xr != nullptr && m_OwnXr) {
        m_Xr->shutdown();
        xrexit::OwnerInput ownerIn;
        ownerIn.ownsContext = true;
        ownerIn.bringUpSucceeded = true;
        ownerIn.shutdownDone = true;
        ownerIn.threadDetached = m_Xr->frameThreadDetached();
        const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
        if (ownerPlan.deleteContext) {
            delete m_Xr;
        }
        else if (ownerPlan.keepLeaked) {
            // §REVIEW-1215 R072／§XR-OWNER：放生的 thread 回來還會碰它，不刪；行程離開時由 main() 跳過一般收尾。
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-WATCHDOG] keeping the XR context alive: a thread was detached");
        }
    }
    else if (m_Xr != nullptr) {
        // §VR-SHELL：session 還給 VR 介面：收控制列、格式回平面、不再要求片子的更新率，螢幕換回介面
        m_Xr->setPlayerPanel(QImage(), false);
        m_Xr->setPlayerSubtitle(QImage());
        m_Xr->setPlayerLayout(0, 0, 0.0f);
        m_Xr->setPlayerEyeOffset(0.0f);
        m_Xr->setPreferredRefreshHz(0.0f);
        m_Xr->setShellActive(true);
    }
    m_Xr = nullptr;
    return rc;
}

void PlayerSession::showVideo()
{
    if (m_VideoShown) {
        return;
    }
    m_VideoShown = true;
    if (!m_OwnXr) {
        // 螢幕的擺法（遠近、大小、180°／360°）到這時才換：之前換的話，介面還在顯示、螢幕先被放大
        // （2026-11-02 使用者回報：點了 VR 影片，畫面先放大一下、再過一秒才進播放器，中間容易誤觸）
        applyFormat();
        applyScreen();
        m_Xr->setShellActive(false);
    }
}

bool PlayerSession::xrLayoutLive() const
{
    // 自己的 session：一開始就是影片；VR 介面的 session：第一張影像交出去（showVideo）之後才是
    return m_Xr != nullptr && (m_OwnXr || m_VideoShown);
}

void PlayerSession::inputButton(int button)
{
    // 手把（使用者 2026-10-19 的配戴回饋：控制列收起來後手把完全沒反應）：扳機（沒指在控制列上）＝開關控制列、
    // A＝播放／暫停、B＝離開回選片頁、握把＝置中；搖桿左右＝後退／前進 10 秒、上下＝音量（onStick）
    m_LastInteractNs.store(steadyNowNs(), std::memory_order_relaxed);
    switch (static_cast<XrInputSink::PlayerButton>(button)) {
    case XrInputSink::PlayerButton::Trigger:
        post(Cmd::TogglePanel);
        break;
    case XrInputSink::PlayerButton::A:
        post(Cmd::TogglePause);
        break;
    case XrInputSink::PlayerButton::B:
        post(Cmd::Exit);
        break;
    case XrInputSink::PlayerButton::Grip:
        post(Cmd::Recenter);
        break;
    }
}

void PlayerSession::inputMenu()
{
    post(Cmd::TogglePanel);
}

void PlayerSession::inputStick(float x, float y)
{
    onStick(x, y);
}

void PlayerSession::inputPanel(float u, float v)
{
    float frac = -1.0f;
    const int a = u < 0.0f ? PlayerPanel::None : PlayerPanel::hitTest(u, v, &frac);
    m_Hover.store(a == PlayerPanel::Timeline ? PlayerPanel::None : a, std::memory_order_relaxed);
    m_HoverTimeline.store(a == PlayerPanel::Timeline ? frac : -1.0f, std::memory_order_relaxed);
    if (u >= 0.0f) {
        m_LastInteractNs.store(steadyNowNs(), std::memory_order_relaxed);
    }
}

void PlayerSession::inputPanelClick(float u, float v)
{
    onPanelClick(u, v);
}

void PlayerSession::applyFormat()
{
    if (xrLayoutLive()) {
        // §VR-PLAYER-DETECT：魚眼的投影代碼帶視角（1000＋度數，playerfmt::layoutCode）
        m_Xr->setPlayerLayout(playerfmt::layoutCode(m_Format), static_cast<int>(m_Format.stereo), m_Media->info().frameAspect);
    }
    m_PanelState.formatLabel = formatLabel(m_Format);
}

void PlayerSession::stopProbe()
{
    {
        std::lock_guard<std::mutex> lk(m_ProbeMutex);
        m_ProbeCancel = true;
        if (m_ProbeMedia != nullptr) {
            m_ProbeMedia->abort();
        }
    }
    m_ProbeCv.notify_all();
    if (m_ProbeThread.joinable()) {
        m_ProbeThread.join();
    }
}

void PlayerSession::pollDetect()
{
    if (!m_DetectPending) {
        return;
    }
    if (m_ProbeWaitNs != 0) {
        // §VR-PLAYER-BUF：播放存夠了才開始抓
        const double waited = static_cast<double>(steadyNowNs() - m_ProbeWaitNs) / 1e9;
        {
            std::lock_guard<std::mutex> lk(m_ProbeMutex);
            m_ProbeGo = m_ProbeGo || playerbuffer::linkToSpare(m_Media->bufferStatus(), waited);
            if (!m_ProbeGo) {
                return;
            }
        }
        m_ProbeCv.notify_all();
        m_ProbeWaitNs = 0;
        m_Media->setLinkShared(true);
        return;
    }
    playerprobe::Result r;
    bool ok = false;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(m_ProbeMutex);
        if (!m_ProbeDone) {
            return;
        }
        r = std::move(m_ProbeResult);
        ok = m_ProbeOk;
        err = m_ProbeErr;
    }
    m_DetectPending = false;
    m_Media->setLinkShared(false);
    if (m_ProbeThread.joinable()) {
        m_ProbeThread.join();
    }
    if (!ok) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-DETECT] picture analysis unavailable: %s", err.c_str());
        return;
    }
    playerdetect::Inputs in = m_DetectInputs;
    in.content = playerdetect::analyze(r.images);
    if (r.frameHints.haveStereo && !in.hints.haveStereo) {
        in.hints.haveStereo = true;  // H.264／HEVC 的 frame packing SEI（解碼才看得到）
        in.hints.stereo = r.frameHints.stereo;
        in.hints.fromSei = true;
    }
    const playerdetect::Decision d = playerdetect::decide(in);
    const playerdetect::Content& c = in.content;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-PLAYER-DETECT] %s; picture: aspect=%.2f LR=%.2f TB=%.2f corner=%.2f/%.2f/%.2f pole=%.2f/%.2f/%.2f "
                "wrap=%.1f/%.1f/%.1f -> %s conf=%.2f (%s)",
                r.note.c_str(), static_cast<double>(c.aspect), static_cast<double>(c.simLR), static_cast<double>(c.simTB),
                static_cast<double>(c.eye[0].cornerDark), static_cast<double>(c.eye[1].cornerDark), static_cast<double>(c.eye[2].cornerDark),
                static_cast<double>(c.eye[0].poleRatio), static_cast<double>(c.eye[1].poleRatio), static_cast<double>(c.eye[2].poleRatio),
                static_cast<double>(c.eye[0].wrapRatio), static_cast<double>(c.eye[1].wrapRatio), static_cast<double>(c.eye[2].wrapRatio),
                playerfmt::name(d.format).c_str(), d.confidence, d.why.c_str());
    if (m_FormatTouched || m_FormatSource == playerfmt::Source::User || m_FormatSource == playerfmt::Source::Remembered) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-DETECT] not applied: the format was chosen by hand");
        return;
    }
    m_FormatOrder.clear();
    for (const playerdetect::Candidate& cand : d.ranked) {
        m_FormatOrder.push_back(playerfmt::name(cand.format));
    }
    const bool changed = d.format != m_Format;
    if (changed && (d.confidence >= playerdetect::kConfidentAt || d.confidence > m_DetectConf ||
                    m_FormatSource == playerfmt::Source::Default)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-DETECT] format %s -> %s", playerfmt::name(m_Format).c_str(),
                    playerfmt::name(d.format).c_str());
        m_Format = d.format;
        m_FormatSource = d.source;
        m_DetectConf = d.confidence;
        applyFormat();
    }
    else if (!changed) {
        m_DetectConf = std::max(m_DetectConf, d.confidence);
    }
    keepFormatInOrder();
    // 提示：換了格式，或沒有把握（不論換了沒有）。控制列的格式鈕下一個就是第二可能的。一般的平面片判成平面、沒有換的話不提示
    // （大部分的片子都是這種，每次都跳「不確定」很煩）
    const bool plainFlat = m_Format.projection == playerfmt::Projection::Flat && m_Format.stereo == playerfmt::Stereo::Mono;
    if (m_Xr != nullptr && (changed || (d.confidence < playerdetect::kConfidentAt && !plainFlat))) {
        const QString label = formatLabel(m_Format);
        // 格式鈕的下一個（keepFormatInOrder 之後 m_FormatOrder[0] 是目前格式）
        playerfmt::Format nextFmt;
        const QString next = m_FormatOrder.size() > 1 && playerfmt::parse(m_FormatOrder[1], &nextFmt) ? formatLabel(nextFmt)
                             : d.ranked.size() > 1 ? formatLabel(d.ranked[1].format) : QString();
        m_Xr->showToast(d.confidence >= playerdetect::kConfidentAt
                            ? tr("Picture format: %1 (detected)").arg(label)
                            : tr("Picture format: %1? Not sure - the Format button switches to %2").arg(label, next),
                        5000);
    }
    updatePanel(true);
}

void PlayerSession::keepFormatInOrder()
{
    // §REVIEW-1203：目前套用的格式（webProjection 改過、或分析結果沒把握而沿用的）排到第 0 名，格式鈕繞一圈還回得來
    if (m_FormatOrder.empty()) {
        return;
    }
    const std::string cur = playerfmt::name(m_Format);
    const auto it = std::find(m_FormatOrder.begin(), m_FormatOrder.end(), cur);
    if (it == m_FormatOrder.begin()) {
        return;
    }
    if (it != m_FormatOrder.end()) {
        m_FormatOrder.erase(it);
    }
    m_FormatOrder.insert(m_FormatOrder.begin(), cur);
}

void PlayerSession::applyScreen()
{
    const int i = std::clamp(m_Config.screenPreset, 0, 2);
    const float dist = kScreens[i].distanceM * std::pow(kDepthDistStep, static_cast<float>(m_Depth));
    const float eyeOffDeg = kDepthEyeStepDeg * static_cast<float>(m_Depth);
    if (xrLayoutLive()) {
        m_Xr->setPlayerScreen(dist, kScreens[i].fovDeg);
        m_Xr->setPlayerEyeOffset(eyeOffDeg * 3.14159265f / 180.0f);
    }
    m_PanelState.screenLabel = QString::fromLatin1(kScreens[i].label);
    if (m_Depth != 0) {
        m_PanelState.screenLabel += QStringLiteral(" %1%2").arg(m_Depth > 0 ? QStringLiteral("+") : QString()).arg(m_Depth);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] screen %s depth %+d (%.2f m, %.0f deg, eye %+.1f deg)", kScreens[i].label,
                m_Depth, static_cast<double>(dist), static_cast<double>(kScreens[i].fovDeg), static_cast<double>(eyeOffDeg));
}

void PlayerSession::handleCommands()
{
    std::deque<Command> cmds;
    {
        std::lock_guard<std::mutex> lk(m_CmdMutex);
        cmds.swap(m_Cmds);
    }
    for (const Command& c : cmds) {
        const uint64_t now = steadyNowNs();
        switch (c.cmd) {
        case Cmd::TogglePause:
            m_Media->setPaused(!m_Media->paused());
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] %s at %.1f s", m_Media->paused() ? "pause" : "play",
                        m_Media->position());
            break;
        case Cmd::Seek:
        case Cmd::SeekRel:
        case Cmd::SeekFrac: {
            double target;
            if (c.cmd == Cmd::Seek) {
                target = c.value;
            }
            else if (c.cmd == Cmd::SeekRel) {
                target = m_Media->position() + c.value;
            }
            else {
                // §REVIEW-1215 R056：時間軸的比例在播放器執行緒才用目前片長換算（XR 執行緒不能讀 m_Media->info()）
                const double dur = m_Media->info().durationSec;
                if (dur <= 0.0) {
                    break;
                }
                target = c.value * dur;
            }
            // §MEDIA-QUALITY：轉檔的串流不能跳轉，從新位置重開一條（呈現迴圈做）；換來源到一半就先取消
            cancelSwitch("seek");
            if (m_Active.kbps > 0) {
                m_SeekReopenTo = std::max(0.0, m_DurationSec > 0.0 ? std::min(target, m_DurationSec - 0.5) : target);
            }
            else {
                m_Media->seek(target);
                m_Quality.restart(static_cast<double>(now - m_StartNs) / 1e9);
            }
            m_Ended = false;
            m_PanelState.ended = false;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] seek to %.1f s", std::max(0.0, target));
            break;
        }
        case Cmd::Volume:
        case Cmd::VolumeRel: {
            const float v = c.cmd == Cmd::Volume ? static_cast<float>(c.value) : m_Media->volume() + static_cast<float>(c.value);
            m_Media->setVolume(std::round(std::clamp(v, 0.0f, 2.0f) * 20.0f) / 20.0f);
            break;
        }
        case Cmd::Format: {
            // value < 0：照清單換下一個；否則是 kFormatCycle 的索引
            // §VR-PLAYER-DETECT：自動判斷過的片子，換下一個時先照判斷的名次（第二可能、第三可能…）走一輪
            int idx = 0;
            const std::string cur = playerfmt::name(m_Format);
            const int n = static_cast<int>(sizeof(kFormatCycle) / sizeof(kFormatCycle[0]));
            std::string nextName;
            if (c.value < 0.0 && m_FormatOrder.size() > 1) {
                // §REVIEW-1203：判斷的前 6 名之後接固定清單裡還沒出現的格式，整輪都按得到（只在前 6 名裡循環時，
                // 不在前 6 名的格式——例如 webProjection 套用的 360eac-mono——一按就回不去）。目前格式不在清單裡時從第 0 名開始。
                std::vector<std::string> cycle;
                auto addOnce = [&cycle](const std::string& s) {
                    if (std::find(cycle.begin(), cycle.end(), s) == cycle.end()) {
                        cycle.push_back(s);
                    }
                };
                const size_t top = std::min<size_t>(m_FormatOrder.size(), 6);
                for (size_t i = 0; i < top; i++) {
                    addOnce(m_FormatOrder[i]);
                }
                for (const char* f : kFormatCycle) {
                    addOnce(f);
                }
                const auto it = std::find(cycle.begin(), cycle.end(), cur);
                nextName = it == cycle.end() ? cycle.front() : cycle[(static_cast<size_t>(it - cycle.begin()) + 1) % cycle.size()];
            }
            if (c.value < 0.0) {
                for (int i = 0; i < n; i++) {
                    if (cur == kFormatCycle[i]) {
                        idx = (i + 1) % n;
                    }
                }
            }
            else {
                idx = std::clamp(static_cast<int>(c.value), 0, n - 1);
            }
            if (nextName.empty() || !playerfmt::parse(nextName, &m_Format)) {
                playerfmt::parse(kFormatCycle[idx], &m_Format);
            }
            m_FormatTouched = true;
            m_FormatSource = playerfmt::Source::User;
            applyFormat();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] format -> %s (user)", playerfmt::name(m_Format).c_str());
            break;
        }
        case Cmd::Quality: {
            // value < 0：換下一個（由高到低、到底回最高）；否則是清單的索引
            const int n = static_cast<int>(m_WebVideo.size());
            if (n > 1 && m_WebVideoIdx >= 0) {
                const int to = c.value < 0.0 ? (m_WebVideoIdx + 1) % n : std::clamp(static_cast<int>(c.value), 0, n - 1);
                if (to != m_WebVideoIdx) {
                    m_ReopenTo = to;
                }
            }
            break;
        }
        case Cmd::Xcode:
            m_ForceXcodeKbps = std::max(static_cast<int>(c.value), 0);
            break;
        case Cmd::Subtitle: {
            // value < 0：換下一個（關 → 第一軌 → … → 最後一軌 → 關）；否則是清單的索引（超出＝關）
            const int n = static_cast<int>(m_WebSubs.size());
            if (n > 0) {
                const int to = c.value < 0.0 ? (m_SubIdx + 1 >= n ? -1 : m_SubIdx + 1)
                                             : (static_cast<int>(c.value) < n ? static_cast<int>(c.value) : -1);
                selectSubtitle(to);
                QSettings().setValue(QStringLiteral("player/subtitleLang"), to >= 0 ? m_WebSubs[to].lang : QString());
                updateLabels();
            }
            break;
        }
        case Cmd::DepthRel: {
            const int d = std::clamp(m_Depth + static_cast<int>(c.value), -kDepthMax, kDepthMax);
            if (d != m_Depth) {
                m_Depth = d;
                applyScreen();
            }
            m_PanelVisible = true;  // 控制列上的「Screen」顯示目前的格數
            break;
        }
        case Cmd::Screen:
            m_Config.screenPreset = c.value < 0.0 ? (m_Config.screenPreset + 1) % 3 : std::clamp(static_cast<int>(c.value), 0, 2);
            applyScreen();
            break;
        case Cmd::Recenter:
            if (m_Xr != nullptr) {
                m_Xr->requestRecenter();
            }
            break;
        case Cmd::Exit:
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] exit requested");
            m_Stop.store(true);
            break;
        case Cmd::TogglePanel:
            m_PanelVisible = !m_PanelVisible;
            break;
        case Cmd::ShowPanel:
            m_PanelVisible = true;
            break;
        }
        if (c.cmd != Cmd::TogglePanel || m_PanelVisible) {
            m_PanelShownNs = now;
            m_LastInteractNs.store(now, std::memory_order_relaxed);
        }
        updatePanel(true);
    }
}

void PlayerSession::onPanelClick(float u, float v)
{
    float frac = 0.0f;
    const int a = PlayerPanel::hitTest(u, v, &frac);
    switch (a) {
    case PlayerPanel::Timeline:
        // §REVIEW-1215 R056：XR frame thread 不直接讀 m_Media->info()（開檔／換畫質會改寫）；只把比例交給播放器執行緒換算
        post(Cmd::SeekFrac, frac);
        break;
    case PlayerPanel::Back30: post(Cmd::SeekRel, -30.0); break;
    case PlayerPanel::Back10: post(Cmd::SeekRel, -10.0); break;
    case PlayerPanel::PlayPause: post(Cmd::TogglePause); break;
    case PlayerPanel::Fwd10: post(Cmd::SeekRel, 10.0); break;
    case PlayerPanel::Fwd30: post(Cmd::SeekRel, 30.0); break;
    case PlayerPanel::VolDown: post(Cmd::VolumeRel, -0.1); break;
    case PlayerPanel::VolUp: post(Cmd::VolumeRel, 0.1); break;
    case PlayerPanel::Format: post(Cmd::Format, -1.0); break;
    case PlayerPanel::Screen: post(Cmd::Screen, -1.0); break;
    case PlayerPanel::Quality: post(Cmd::Quality, -1.0); break;
    case PlayerPanel::Subtitles: post(Cmd::Subtitle, -1.0); break;
    case PlayerPanel::Recenter: post(Cmd::Recenter); break;
    case PlayerPanel::Exit: post(Cmd::Exit); break;
    default: post(Cmd::ShowPanel); break;
    }
}

void PlayerSession::updateLabels()
{
    m_PanelState.qualityLabel = m_WebVideo.size() > 1 && m_WebVideoIdx >= 0 ? m_WebVideo[m_WebVideoIdx].label : QString();
    m_PanelState.subtitleLabel = m_WebSubs.isEmpty() ? QString() : (m_SubIdx < 0 ? QStringLiteral("Off") : m_WebSubs[m_SubIdx].lang);
}

void PlayerSession::selectSubtitle(int idx)
{
    // 播放器執行緒。前一次下載（有逾時）還沒完就等它，結果用代號丟掉
    // §REVIEW-1215 SV-R056：不修——這個 join 只有 requestStop() 的 m_Stop 能中斷；上一條字幕還在下載時再換一次字幕軌，
    // 播放器執行緒最多等 rw_timeout 的 10 秒（伺服器慢慢送時更久）。要修得給每次下載自己的取消旗標，旗標要存在
    // PlayerSession 的成員裡（或改 fetchCues 的簽章），那是 playersession.h，不在這一組的檔案範圍內；用檔案層級的靜態變數
    // 代替會讓兩個 PlayerSession 互相取消，不做
    if (m_SubThread.joinable()) {
        m_SubThread.join();
    }
    m_SubIdx = idx;
    int gen = 0;
    {
        std::lock_guard<std::mutex> lk(m_SubMutex);
        m_Cues.clear();
        gen = ++m_SubGen;
    }
    if (idx < 0 || idx >= m_WebSubs.size()) {
        m_SubIdx = -1;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] subtitles off");
        return;
    }
    const SubTrack t = m_WebSubs[idx];
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] subtitles -> %s (%s%s)", qPrintable(t.lang), qPrintable(t.name),
                t.automatic ? ", auto" : "");
    m_SubThread = std::thread([this, url = t.url, lang = t.lang, gen]() {
        const uint64_t t0 = steadyNowNs();
        // §REVIEW-1215 R056：字幕下載可以跟著 requestStop() 的 m_Stop 一起取消
        std::vector<Cue> cues = fetchCues(url, &m_Stop);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] subtitles %s: %d cues in %llu ms", qPrintable(lang),
                    static_cast<int>(cues.size()), static_cast<unsigned long long>((steadyNowNs() - t0) / 1000000ull));
        std::lock_guard<std::mutex> lk(m_SubMutex);
        if (gen == m_SubGen) {
            m_Cues = std::move(cues);
            m_CuesGen = gen;
        }
    });
}

std::vector<PlayerSession::Cue> PlayerSession::fetchCues(const QString& url, const std::atomic<bool>* cancel)
{
    // YouTube 的 json3：{"events":[{"tStartMs":…,"dDurationMs":…,"segs":[{"utf8":"…"},…]},…]}。自動字幕的事件會重疊
    // （兩行滾動），顯示時把同時有效的接起來，效果同 YouTube。用 FFmpeg 的 avio 下載（播放器本來就靠它連 https，不必另起事件迴圈）
    std::vector<Cue> cues;
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rw_timeout", "10000000", 0);
    AVIOContext* io = nullptr;
    // §REVIEW-1215 R056：requestStop() 設定 m_Stop 時用 interrupt 回呼中斷字幕下載，避免收尾 join 卡最多 10 秒
    AVIOInterruptCB interrupt = {};
    interrupt.callback = [](void* opaque) { return static_cast<const std::atomic<bool>*>(opaque)->load(std::memory_order_acquire) ? 1 : 0; };
    interrupt.opaque = const_cast<std::atomic<bool>*>(cancel);
    const int r = avio_open2(&io, url.toUtf8().constData(), AVIO_FLAG_READ, cancel != nullptr ? &interrupt : nullptr, &opts);
    av_dict_free(&opts);
    if (r < 0 || io == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] subtitle download failed (%d)", r);
        return cues;
    }
    QByteArray data;
    char buf[16384];
    for (;;) {
        if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
            break;
        }
        const int n = avio_read(io, reinterpret_cast<unsigned char*>(buf), sizeof(buf));
        if (n <= 0 || data.size() > 32 * 1024 * 1024) {
            break;
        }
        data.append(buf, n);
    }
    avio_closep(&io);
    const QJsonArray events = QJsonDocument::fromJson(data).object().value(QStringLiteral("events")).toArray();
    for (const QJsonValue& ev : events) {
        const QJsonObject e = ev.toObject();
        const QJsonArray segs = e.value(QStringLiteral("segs")).toArray();
        QString text;
        for (const QJsonValue& s : segs) {
            text += s.toObject().value(QStringLiteral("utf8")).toString();
        }
        text = text.trimmed();
        if (text.isEmpty()) {
            continue;
        }
        Cue c;
        c.startSec = e.value(QStringLiteral("tStartMs")).toDouble() / 1000.0;
        // §REVIEW-1103：缺 dDurationMs 的事件原本長度 0、永遠不顯示；先標成 -1，排序後補到下一段起點（最多 3 s）
        c.endSec = e.contains(QStringLiteral("dDurationMs"))
                       ? c.startSec + e.value(QStringLiteral("dDurationMs")).toDouble() / 1000.0
                       : -1.0;
        c.text = text;
        cues.push_back(c);
    }
    std::sort(cues.begin(), cues.end(), [](const Cue& a, const Cue& b) { return a.startSec < b.startSec; });
    for (size_t i = 0; i < cues.size(); ++i) {
        if (cues[i].endSec < 0.0) {
            double end = cues[i].startSec + 3.0;
            if (i + 1 < cues.size() && cues[i + 1].startSec > cues[i].startSec) {
                end = std::min(end, cues[i + 1].startSec);
            }
            cues[i].endSec = end;
        }
    }
    return cues;
}

void PlayerSession::updateSubtitle()
{
    // 播放器執行緒，每 100 ms 看一次：文字變了才重畫、交給 XR
    const uint64_t now = steadyNowNs();
    if (now - m_SubCheckedNs < 100000000ull) {
        return;
    }
    m_SubCheckedNs = now;
    if (m_Xr != nullptr && m_Media->bufferStatus().notice) {
        showBufferNotice(m_Media->bufferStatus(), now);
        return;
    }
    if (m_Xr != nullptr && showWaitNotice()) {
        return;  // §MEDIA-QUALITY：原始畫質、使用者暫停在等：存了多少
    }
    m_NoticeText.clear();
    m_NoticeLogged = false;
    QString text;
    if (m_SubIdx >= 0 && m_Xr != nullptr) {
        const double t = m_Media->position();
        std::lock_guard<std::mutex> lk(m_SubMutex);
        if (m_CuesGen == m_SubGen) {
            // 同時有效的最多取最後兩段（自動字幕是兩行滾動）
            QStringList active;
            for (const Cue& c : m_Cues) {
                if (c.startSec > t) {
                    break;
                }
                if (t < c.endSec) {
                    active << c.text;
                }
            }
            while (active.size() > 2) {
                active.removeFirst();
            }
            text = active.join(QLatin1Char('\n'));
        }
    }
    if (text == m_SubShown) {
        return;
    }
    m_SubShown = text;
    const QImage img = text.isEmpty() ? QImage() : PlayerPanel::renderSubtitle(text, XrContext::kSubW, XrContext::kSubH);
    if (!img.isNull() && !m_SubDumped && !m_Config.dumpPanelPath.isEmpty()) {
        // dev（--dump-panel）：第一張字幕也存一張，看字型與版面
        m_SubDumped = true;
        img.save(m_Config.dumpPanelPath + QStringLiteral(".sub.png"));
    }
    if (m_Xr != nullptr) {
        m_Xr->setPlayerSubtitle(img);
    }
}

void PlayerSession::showBufferNotice(const playerbuffer::Status& b, uint64_t nowNs)
{
    if (m_NoticeText.isEmpty() || nowNs - m_NoticeNs >= 1000000000ull) {
        // 數字一秒換一次，一直跳看不清楚
        m_NoticeNs = nowNs;
        m_NoticeText = b.slow ? tr("Connection too slow: this video needs about %1 Mbps, receiving %2 Mbps")
                                    .arg(b.needMbps, 0, 'f', 1)
                                    .arg(b.rxMbps, 0, 'f', 1)
                              : QString();
        if (b.slow && !m_NoticeLogged) {
            m_NoticeLogged = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-BUF] on screen: connection too slow, need=%.1f rx=%.1f Mbps%s",
                        b.needMbps, b.rxMbps, b.holding ? "" : " (waiting for the first picture)");
        }
    }
    const QString label = b.progress >= 0.0 ? bufferLabel(b) : QString();
    const QString key = m_NoticeText + QLatin1Char('\n') + label;
    if (key == m_SubShown) {
        return;
    }
    m_SubShown = key;
    m_Xr->setPlayerSubtitle(PlayerPanel::renderNotice(m_NoticeText, label, b.progress, XrContext::kSubW, XrContext::kSubH));
}

QString PlayerSession::bufferLabel(const playerbuffer::Status& b)
{
    return tr("Buffering %1%").arg(std::clamp(static_cast<int>(b.progress * 100.0), 0, 99));
}

void PlayerSession::onStick(float x, float y)
{
    // XR frame thread：只判斷方向與重複，指令交給播放器執行緒
    const uint64_t now = steadyNowNs();
    const int xd = x > kStickOn ? 1 : (x < -kStickOn ? -1 : 0);
    const int yd = y > kStickOn ? 1 : (y < -kStickOn ? -1 : 0);
    if (xd != 0 && (xd != m_StickXDir || now - m_StickXNs >= kStickSeekRepeatNs)) {
        m_StickXNs = now;
        post(Cmd::SeekRel, xd * 10.0);
    }
    m_StickXDir = xd;
    // 上下＝遠近（使用者 2026-10-19：有些片太近；音量留在控制列的按鈕）。往上推＝推遠
    if (yd != 0 && (yd != m_StickYDir || now - m_StickYNs >= kStickVolRepeatNs)) {
        m_StickYNs = now;
        post(Cmd::DepthRel, yd);
    }
    m_StickYDir = yd;
}

void PlayerSession::updatePanel(bool force)
{
    const uint64_t now = steadyNowNs();
    const uint64_t lastInteract = m_LastInteractNs.load(std::memory_order_relaxed);
    if (m_PanelVisible && !m_Media->paused() && !m_Ended && now - std::max(lastInteract, m_PanelShownNs) > kPanelAutoHideNs) {
        m_PanelVisible = false;
        force = true;
    }
    if (m_Media->paused() && !m_PanelVisible) {
        m_PanelVisible = true;
        force = true;
    }
    const int hover = m_Hover.load(std::memory_order_relaxed);
    const float hoverTl = m_HoverTimeline.load(std::memory_order_relaxed);
    if (hover != m_PanelState.hover || std::fabs(hoverTl - m_PanelState.hoverTimeline) > 0.002f) {
        force = true;
    }
    if (!force && (!m_PanelVisible || now - m_PanelDrawnNs < kPanelRedrawNs)) {
        return;
    }
    m_PanelDrawnNs = now;
    m_PanelState.positionSec = m_Media->position();
    m_PanelState.paused = m_Media->paused();
    m_PanelState.volume = m_Media->volume();
    uint64_t dummy = 0;
    m_PanelState.buffering = !m_PanelState.paused && !m_Ended && !m_Media->mediaToSteady(m_PanelState.positionSec, &dummy);
    m_PanelState.bufferText = m_Media->bufferStatus().progress >= 0.0 ? bufferLabel(m_Media->bufferStatus()) : QString();
    m_PanelState.hover = hover;
    m_PanelState.hoverTimeline = hoverTl;
    // §REVIEW-1224 P7-7：暫停或播完時時間不走，每 250 ms 畫出來的是同一張（1024×192，畫完還要轉格式、上傳）。
    // 畫出來會一樣就不畫；force（使用者操作、指到別的按鈕、顯示／收起）照舊一定畫
    if (!force && m_PanelSentNs != 0 && now - m_PanelSentNs < kPanelResendNs && PlayerPanel::sameLook(m_PanelState, m_PanelDrawn)) {
        return;
    }
    m_PanelDrawn = m_PanelState;
    m_PanelSentNs = m_PanelVisible ? now : 0;  // 收起時沒有交出影像：下一次一定要畫
    const QImage img = m_PanelVisible ? PlayerPanel::render(m_PanelState) : QImage();
    m_PanelDraws += m_PanelVisible ? 1 : 0;
    if (!img.isNull() && !m_PanelDumped && !m_Config.dumpPanelPath.isEmpty()) {
        m_PanelDumped = true;
        const bool ok = img.save(m_Config.dumpPanelPath, "PNG");
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] dev panel dump -> %s (%s)", qPrintable(m_Config.dumpPanelPath),
                    ok ? "ok" : "FAILED");
    }
    if (m_Xr != nullptr) {
        m_Xr->setPlayerPanel(img, m_PanelVisible);
    }
}

void PlayerSession::logWindow(uint64_t nowNs, bool final)
{
    const MediaPipeline::Stats s = m_Media->takeStats();
    const double winSec = static_cast<double>(nowNs - m_WinStartNs) / 1e9;
    XrContext::DisplayTiming dt;
    if (m_Xr != nullptr) {
        dt = m_Xr->displayTiming();
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-PLAYER] %s pos=%.1f/%.1f %s submitted=%u (%.2f fps) dropped=%u late=%u preview=%u "
                "slots(0,1..6,7+)=%u,%u,%u,%u,%u,%u,%u,%u leadMin=%.1f ms | decoded=%u decErr=%u decMax=%u us seekDrop=%u | "
                "clkErr=%.1f ms underrun=%u buffered=%.1f s fq=%d rx=%.1f Mbps | hz=%.2f%s | need=%.1f Mbps holds=%u (%.1f s) | panel=%u",
                final ? "final" : "10s", m_Media->position(), m_Media->info().durationSec,
                m_Media->paused() ? "paused" : (m_Ended ? "ended" : "playing"), m_Submitted,
                winSec > 0.0 ? m_Submitted / winSec : 0.0, m_Dropped, m_Late, m_Previews, m_SlotHist[0], m_SlotHist[1],
                m_SlotHist[2], m_SlotHist[3], m_SlotHist[4], m_SlotHist[5], m_SlotHist[6], m_SlotHist[7],
                m_LeadMinMs < 1e8f ? static_cast<double>(m_LeadMinMs) : 0.0, s.decoded, s.decodeErrors, s.decodeUsMax,
                s.seekDropped, static_cast<double>(s.clockErrMaxMs), s.audioUnderruns, s.bufferedSec, s.frameQueue,
                winSec > 0.0 ? static_cast<double>(s.demuxBytes) * 8.0 / winSec / 1e6 : 0.0,
                dt.periodNs > 0 ? 1e9 / static_cast<double>(dt.periodNs) : 0.0, dt.periodNs > 0 && !dt.exact ? " (approx)" : "",
                s.needMbps, s.holds, s.holdSec, m_PanelDraws);
    m_WinStartNs = nowNs;
    m_Submitted = m_Dropped = m_Late = m_Previews = 0;
    m_PanelDraws = 0;
    std::fill(std::begin(m_SlotHist), std::end(m_SlotHist), 0u);
    m_LeadMinMs = 1e9f;
}

void PlayerSession::runTestScript(double elapsedSec)
{
    // "秒:指令[=值],…"：pause、play、seek=<秒>、seekrel=<秒>、vol=<0..2>、fmt=<名稱>、screen=<0..2>、panel、
    // depthrel=<格數>（遠近）、click=<u>:<v>（點控制列）、recenter、exit、quality[=<索引>]（換畫質）、sub[=<索引>]（換字幕，
    // 超出＝關）。照時間順序執行，每個只執行一次
    const QStringList steps = m_Config.testScript.split(QLatin1Char(','), Qt::SkipEmptyParts);
    while (m_TestStep < steps.size()) {
        const QString step = steps.at(m_TestStep).trimmed();
        const int colon = step.indexOf(QLatin1Char(':'));
        if (colon <= 0) {
            m_TestStep++;
            continue;
        }
        if (step.left(colon).toDouble() > elapsedSec) {
            return;
        }
        m_TestStep++;
        const QString cmd = step.mid(colon + 1);
        const QString name = cmd.section(QLatin1Char('='), 0, 0);
        const QString val = cmd.section(QLatin1Char('='), 1);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] dev test: %s", qPrintable(cmd));
        if (name == QLatin1String("pause") || name == QLatin1String("play")) {
            if (m_Media->paused() != (name == QLatin1String("pause"))) {
                post(Cmd::TogglePause);
            }
        }
        else if (name == QLatin1String("seek")) {
            post(Cmd::Seek, val.toDouble());
        }
        else if (name == QLatin1String("seekrel")) {
            post(Cmd::SeekRel, val.toDouble());
        }
        else if (name == QLatin1String("vol")) {
            post(Cmd::Volume, val.toDouble());
        }
        else if (name == QLatin1String("fmt")) {
            for (int i = 0; i < static_cast<int>(sizeof(kFormatCycle) / sizeof(kFormatCycle[0])); i++) {
                if (val == QLatin1String(kFormatCycle[i])) {
                    post(Cmd::Format, i);
                }
            }
        }
        else if (name == QLatin1String("screen")) {
            post(Cmd::Screen, val.toDouble());
        }
        else if (name == QLatin1String("quality")) {
            post(Cmd::Quality, val.isEmpty() ? -1.0 : val.toDouble());
        }
        else if (name == QLatin1String("sub")) {
            post(Cmd::Subtitle, val.isEmpty() ? -1.0 : val.toDouble());
        }
        else if (name == QLatin1String("xcode")) {  // (dev) 不等連線變慢，直接改播主機轉檔（kbps）或換回原檔（0）
            post(Cmd::Xcode, val.toDouble());
        }
        else if (name == QLatin1String("panel")) {
            post(Cmd::TogglePanel);
        }
        else if (name == QLatin1String("depthrel")) {
            post(Cmd::DepthRel, val.toDouble());
        }
        else if (name == QLatin1String("click")) {
            onPanelClick(val.section(QLatin1Char(':'), 0, 0).toFloat(), val.section(QLatin1Char(':'), 1, 1).toFloat());
        }
        else if (name == QLatin1String("recenter")) {
            post(Cmd::Recenter);
        }
        else if (name == QLatin1String("exit")) {
            post(Cmd::Exit);
        }
    }
}

// ── §MEDIA-QUALITY：自動降畫質（2026-12-18，見 playerquality.h）──

namespace {

constexpr double kStandbyReadySec = 2.0;               // 新來源存到這麼多秒才接（或它已經讀完、佇列滿了）
// 換來源時舊的多讀過交接點這麼多才放掉線路。原本 1 秒：開場線路慢時，45 Mbps 的原檔在 8 Mbps 的線路上光這 1 秒就要 5～6 秒，
// 新的一條分不到頻寬、量到的速度也偏低，還沒開播就又降一次
constexpr double kReadPastSec = 0.2;
constexpr uint64_t kStandbyTimeoutNs = 25000000000ull;  // 這麼久還沒準備好就放棄這一次（主機轉不動）
constexpr double kUpLeadSec = 10.0;                    // 升回原檔：交接點在目前位置之後這麼多秒（轉檔的緩衝有 60 秒以上）
constexpr uint64_t kQualityTickNs = 250000000ull;
constexpr int kQualityToastMs = 5000;
constexpr int kAdviceToastMs = 10000;

const char* sourceName(int kbps)
{
    // 兩格輪流用：同一行 log 可以印兩個來源
    static thread_local char bufs[2][32];
    static thread_local int turn = 0;
    if (kbps <= 0) {
        return "original";
    }
    char* buf = bufs[turn ^= 1];
    std::snprintf(buf, sizeof(bufs[0]), "%d kbps", kbps);
    return buf;
}

// 轉檔端點回這些＝這台主機這一場都不能轉（404：舊主機或檔案不在分享內；5xx：轉檔器不能用）；409＝正忙，等一下再試
bool transcodeGone(int avErr)
{
    return avErr == AVERROR_HTTP_NOT_FOUND || avErr == AVERROR_HTTP_SERVER_ERROR || avErr == AVERROR_HTTP_FORBIDDEN ||
           avErr == AVERROR_HTTP_UNAUTHORIZED || avErr == AVERROR_HTTP_BAD_REQUEST;
}

}  // namespace

void PlayerSession::fetchTranscodeCaps()
{
    // 主機能轉什麼寫在 /viple/media/roots 的 <Transcode>（逗號分隔）；沒有這個元素＝舊主機或沒附轉檔器，只有原始畫質。
    // §MEDIA-QUALITY：進入這台主機的分享清單時已經同步抓過同一個 /roots（MediaLibrary::hostBrowse）並記下這個端點的能力，
    // 這裡沿用那一次，不必在開播前再同步問一次；換主機時端點不同，不會拿到別台的答案，沒有記錄才自己問。
    QUrl u(m_Config.source);
    u.setPath(QStringLiteral("/viple/media/roots"));
    u.setQuery(QString());
    std::string offered;
    bool reused = false;
    const uint64_t t0 = steadyNowNs();
    QString cached;
    if (MediaLibrary::cachedHostTranscode(QUrl(m_Config.source), &cached)) {
        offered = cached.toStdString();
        reused = true;
    }
    else {
        std::string body;
        int avErr = 0;
        if (!fetchHostText(m_BaseOpts, u.toString(QUrl::FullyEncoded).toStdString(), m_BaseOpts.tlsPins.empty() ? -1 : 0, 256 * 1024,
                           &m_Stop, &body, &avErr)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] cannot ask the PC what it can transcode (%d): original quality only",
                        avErr);
            return;
        }
        offered = transcodecaps::parseOffered(body);
    }
    m_TranscodeCodec = playerquality::pickCodec(offered);
    m_Quality.setTranscodeOk(!m_TranscodeCodec.empty());
    if (reused) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] the PC transcodes '%s' -> using %s (reused the answer from browsing, 0 ms)",
                    offered.c_str(), m_TranscodeCodec.empty() ? "none" : m_TranscodeCodec.c_str());
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] the PC transcodes '%s' -> using %s (asked in %llu ms)",
                    offered.c_str(), m_TranscodeCodec.empty() ? "none" : m_TranscodeCodec.c_str(),
                    static_cast<unsigned long long>((steadyNowNs() - t0) / 1000000ull));
    }
}

std::string PlayerSession::transcodeUrl(const SourceChoice& c, double startSec) const
{
    // 同 /viple/media/file 的 root 與 path（照原樣帶過去），加上起點、碼率、輸出高度、格式
    QUrl u(m_Config.source);
    const QString query = u.query(QUrl::FullyEncoded) + QStringLiteral("&start=%1&kbps=%2&height=%3&codec=%4")
                                                          .arg(QString::number(std::max(startSec, 0.0), 'f', 3))
                                                          .arg(c.kbps)
                                                          .arg(c.height)
                                                          .arg(QString::fromStdString(c.codec));
    u.setPath(QStringLiteral("/viple/media/stream"));
    u.setQuery(query, QUrl::StrictMode);
    return u.toString(QUrl::FullyEncoded).toStdString();
}

MediaOptions PlayerSession::optionsFor(const SourceChoice& c, double startSec, bool startPaused) const
{
    MediaOptions o = m_BaseOpts;
    o.startSec = startSec;
    o.startPaused = startPaused;
    o.volume = m_Media->volume();
    if (c.kbps > 0) {
        o.url = transcodeUrl(c, startSec);
        o.audioUrl.clear();
        o.liveStream = true;
        o.durationHintSec = m_DurationSec;
    }
    return o;
}

void PlayerSession::startSwitch(const SourceChoice& to, double atSec)
{
    m_Standby = m_Media == &m_MediaSlots[0] ? &m_MediaSlots[1] : &m_MediaSlots[0];
    m_Next = to;
    m_SwitchAtSec = atSec;
    m_SwitchForBreak = false;
    m_SwitchIsUp = false;
    m_SwitchStartNs = steadyNowNs();
    // 舊的讀到交接點之後一點就停，線路讓給新的（它在交接點之前的都已經讀好了）
    // 轉檔換轉檔時主機會停掉舊的，舊的連線留著只會佔線路
    m_Media->setReadUntil(atSec + kReadPastSec, to.kbps > 0 && m_Active.kbps > 0);
    m_StandbyState.store(1, std::memory_order_release);
    const MediaOptions o = optionsFor(to, atSec, true);
    MediaPipeline* sb = m_Standby;
    m_StandbyThread = std::thread([this, sb, o]() {
        std::string err;
        const bool ok = sb->open(o, &err);
        m_StandbyErr = err;
        m_StandbyAvErr = sb->openAvError();
        m_StandbyState.store(ok ? 2 : 3, std::memory_order_release);
    });
}

void PlayerSession::cancelSwitch(const char* why)
{
    if (m_Standby == nullptr) {
        return;
    }
    m_Standby->abort();
    if (m_StandbyThread.joinable()) {
        m_StandbyThread.join();
    }
    m_Standby->close();
    m_Standby = nullptr;
    m_StandbyState.store(0, std::memory_order_release);
    m_Media->setReadUntil(playerbuffer::kUnknown);
    m_OldReplaced = m_OldReplaced || (!m_SwitchForBreak && m_Next.kbps > 0 && m_Active.kbps > 0);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] switch to %s cancelled (%s)", sourceName(m_Next.kbps), why);
}

void PlayerSession::finishStandby(bool ok)
{
    if (m_StandbyThread.joinable()) {
        m_StandbyThread.join();
    }
    const uint64_t nowNs = steadyNowNs();
    const double nowSec = static_cast<double>(nowNs - m_StartNs) / 1e9;
    if (!ok) {
        const int e = m_StandbyAvErr;
        m_Standby->abort();
        m_Standby->close();
        m_Standby = nullptr;
        m_StandbyState.store(0, std::memory_order_release);
        m_Media->setReadUntil(playerbuffer::kUnknown);
        m_OldReplaced = m_OldReplaced || (!m_SwitchForBreak && m_Next.kbps > 0 && m_Active.kbps > 0);
        if (m_Next.kbps > 0 && transcodeGone(e)) {
            m_Quality.setTranscodeOk(false);
        }
        else {
            m_Quality.switchFailed(nowSec);
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] switch to %s failed after %llu ms (%s, %d)%s", sourceName(m_Next.kbps),
                    static_cast<unsigned long long>((nowNs - m_SwitchStartNs) / 1000000ull), m_StandbyErr.c_str(), e,
                    m_Quality.transcodeOk() ? ": trying again later" : ": the PC cannot transcode, original quality from now on");
        return;
    }
    // 交接：舊的播到交接點了，新的已經存好一段。關舊的、放開新的（它開好時就停著，第一張影像與聲音都在交接點）
    MediaPipeline* old = m_Media;
    const bool paused = old->paused();
    const float vol = old->volume();
    const double pos = old->position();
    old->close();
    m_Media = m_Standby;
    m_Standby = nullptr;
    m_Ended = false;
    m_PanelState.ended = false;
    m_StandbyState.store(0, std::memory_order_release);
    m_Media->setVolume(vol);
    m_Media->setPaused(paused);
    const int beforeKbps = m_Active.kbps;
    const bool changed = m_Next.kbps != beforeKbps;
    m_Active = m_Next;
    if (m_SwitchForBreak) {
        // 同 reopenAt：不是畫質的決定，不算升回原檔。真的壞掉（不是長時間暫停）才退避一陣子
        m_Quality.forced(nowSec, m_Active.kbps);
        if (!m_IdlePause.longPaused() && !m_OldReplaced) {
            m_Quality.switchFailed(nowSec);
        }
    }
    else {
        m_Quality.switched(nowSec, m_Active.kbps);
    }
    m_SwitchForBreak = false;
    m_OldReplaced = false;
    m_BreakSeen = false;
    m_BreakTryNs = 0;
    m_IdlePause.reset(nowSec);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] switched to %s%s at %.2f s (handover point %.2f s, ready in %llu ms): %s",
                sourceName(m_Active.kbps), m_Active.kbps > 0 ? (" " + m_Active.codec + " h=" + std::to_string(m_Active.height)).c_str() : "",
                pos, m_SwitchAtSec, static_cast<unsigned long long>((nowNs - m_SwitchStartNs) / 1000000ull), m_Media->describe().c_str());
    if (changed) {
        showQualityToast(m_Active, beforeKbps);
    }
}

bool PlayerSession::reopenAt(const SourceChoice& c, double atSec, QString* error)
{
    // 不能無縫的情況（轉檔中跳轉、轉檔串流斷了）：關掉重開，同 Web 換畫質的做法
    const bool paused = m_Media->paused();
    const float vol = m_Media->volume();
    MediaOptions o = optionsFor(c, atSec, paused);
    m_PanelState.buffering = true;
    updatePanel(true);
    const uint64_t t0 = steadyNowNs();
    m_Media->close();
    if (m_Stop.load(std::memory_order_acquire)) {
        m_QualityFatalPos = atSec;
        return false;
    }
    SourceChoice got = c;
    std::string err;
    bool ok = m_Media->open(o, &err);
    if (!ok && c.kbps > 0) {
        const int e = m_Media->openAvError();
        m_Media->close();
        if (m_Stop.load(std::memory_order_acquire)) {
            m_QualityFatalPos = atSec;
            return false;
        }
        if (transcodeGone(e)) {
            m_Quality.setTranscodeOk(false);
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] reopening %s failed (%s, %d): back to the original",
                    sourceName(c.kbps), err.c_str(), e);
        got = SourceChoice();
        o = optionsFor(got, atSec, paused);
        ok = m_Media->open(o, &err);
    }
    if (!ok) {
        m_Media->close();
        m_QualityFatalPos = atSec;
        if (!m_Stop.load(std::memory_order_acquire)) {
            *error = QString::fromStdString(err);
        }
        return false;
    }
    m_Media->setVolume(vol);
    const double nowSec = static_cast<double>(steadyNowNs() - m_StartNs) / 1e9;
    m_Quality.forced(nowSec, got.kbps);
    m_IdlePause.reset(nowSec);
    m_SwitchForBreak = false;
    m_OldReplaced = false;
    m_BreakSeen = false;
    m_BreakTryNs = 0;
    const int beforeKbps = m_Active.kbps;
    const bool changed = got.kbps != beforeKbps;
    m_Active = got;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] reopened %s at %.1f s in %llu ms: %s", sourceName(got.kbps), atSec,
                static_cast<unsigned long long>((steadyNowNs() - t0) / 1000000ull), m_Media->describe().c_str());
    if (changed) {
        showQualityToast(got, beforeKbps);
    }
    return true;
}

bool PlayerSession::pumpQuality()
{
    const uint64_t nowNs = steadyNowNs();
    const double nowSec = static_cast<double>(nowNs - m_StartNs) / 1e9;
    m_IdlePause.sample(m_Media->paused(), nowSec);

    // 1. 轉檔中跳轉：從新位置重開一條
    if (m_SeekReopenTo >= 0.0) {
        const double to = m_SeekReopenTo;
        m_SeekReopenTo = -1.0;
        QString err;
        if (!reopenAt(m_Active, to, &err)) {
            m_QualityFatal = err;
        }
        return true;
    }
    // 2. 正在播的轉檔串流斷了、或還沒到片尾就結束了（主機把它關掉）：從目前位置換回原檔，之後退避；
    //    長時間暫停後才斷的（§MEDIA-PAUSE-REOPEN）用原來的畫質接回，不算轉檔失敗
    //    連線斷了但存好的還能播時不馬上重開，先播完再接（§MEDIA-BREAK-SEAMLESS）
    if (m_Active.kbps > 0 && m_Standby == nullptr) {
        const double pos = m_Media->position();
        const bool broken = !m_Media->fatalError().empty();
        const bool early = m_Media->finished() && m_DurationSec > 0.0 && pos < m_DurationSec - 2.0;
        if (broken || early) {
            const bool idle = m_IdlePause.longPaused() || m_OldReplaced;  // 不是線路或轉檔壞掉：用原來的畫質接回
            // §MEDIA-BREAK-SEAMLESS：存好的還能播就先播，快播完才在背景接一條新的
            const double ahead = m_Media->qualityInputs().storedSec;
            const double sinceTry = m_BreakTryNs == 0 ? -1.0 : static_cast<double>(nowNs - m_BreakTryNs) / 1e9;
            const playerquality::BreakStep step = broken ? playerquality::onBreak(m_Media->connectionLost(), m_Media->paused(), ahead, sinceTry)
                                                         : playerquality::BreakStep::Reopen;
            if (step != playerquality::BreakStep::Reopen) {
                if (!m_BreakSeen) {
                    m_BreakSeen = true;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-MEDIA-QUALITY] the transcoded stream broke at %.1f s (%s%s): playing the %.1f s already here first", pos,
                                m_Media->fatalError().c_str(),
                                m_OldReplaced ? ", given up while trying another quality" : idle ? ", closed during a long pause" : "", ahead);
                }
                if (step == playerquality::BreakStep::Switch) {
                    double at = pos + ahead - 1.0;
                    if (m_DurationSec > 0.0) {
                        at = std::max(pos, std::min(at, m_DurationSec - 1.0));
                    }
                    m_BreakTryNs = nowNs;
                    startSwitch(idle && m_Quality.transcodeOk() ? m_Active : SourceChoice(), at);
                    m_SwitchForBreak = true;
                }
                return false;
            }
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] the transcoded stream %s at %.1f s (%s): %s",
                        broken ? "broke" : "ended early", pos, broken ? m_Media->fatalError().c_str() : "eof",
                        idle ? "closed during a long pause, opening the same quality again" : "back to the original");
            QString err;
            if (!reopenAt(idle ? m_Active : SourceChoice(), pos, &err)) {
                m_QualityFatal = err;
                return true;
            }
            if (!idle) {
                m_Quality.switchFailed(nowSec);
            }
            return true;
        }
    }
    // 3. 換來源進行中：新的準備好、舊的也播到交接點了才換
    if (m_Standby != nullptr) {
        const int st = m_StandbyState.load(std::memory_order_acquire);
        if (st == 3) {
            finishStandby(false);
            return false;
        }
        if (st == 2) {
            m_Standby->pumpBuffering();
            const MediaPipeline::QualityInputs sq = m_Standby->qualityInputs();
            const bool ready = m_Standby->firstFrameReady() && (sq.aheadSec >= kStandbyReadySec || sq.queueFull);
            const MediaPipeline::QualityInputs oq = m_Media->qualityInputs();
            const bool oldAtPoint = m_Media->position() >= m_SwitchAtSec - 0.03 || m_Media->finished() ||
                                    (!m_Media->fatalError().empty() && !m_Media->connectionLost()) ||  // 只是斷線的話，存好的播完再接
                                    (oq.storedSec < 0.1 && oq.queueFull);
            // §MEDIA-UP-PROOF：升回原檔，但新的載入得比影片需要的慢 → 不換，手上存的照播（舊的還播得下去才這麼做）
            const double need = sq.needMbps > 0.0 ? sq.needMbps : m_OrigNeedMbps;
            if (oldAtPoint && m_SwitchIsUp && !m_Media->finished() && m_Media->fatalError().empty() && oq.storedSec > playerquality::kLowBufferSec &&
                playerquality::upTooSlow(sq.freshMbps, sq.freshSec, sq.freshBytes, sq.queueFull, need)) {
                m_Quality.upRejected(sq.freshMbps);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-MEDIA-QUALITY] up rejected at %.1f s: %s loaded at %.1f Mbps over %.1f s, needs %.1f; keeping %s with %.1f s "
                            "stored, next try after %.0f s",
                            m_Media->position(), sourceName(m_Next.kbps), sq.freshMbps, sq.freshSec, need, sourceName(m_Active.kbps), oq.storedSec, m_Quality.upHoldSec());
                cancelSwitch("the connection is still too slow");
                return false;
            }
            if (ready && oldAtPoint) {
                finishStandby(true);
                return true;
            }
        }
        if (nowNs - m_SwitchStartNs > kStandbyTimeoutNs) {
            m_Standby->abort();
            if (m_StandbyThread.joinable()) {
                m_StandbyThread.join();
            }
            m_StandbyErr = "not ready in time";
            m_StandbyAvErr = 0;
            finishStandby(false);
        }
        return false;
    }

    // 4. 決定（每 250 ms）
    if (nowNs - m_QualityTickNs < kQualityTickNs || m_Ended) {
        return false;
    }
    m_QualityTickNs = nowNs;
    const MediaPipeline::QualityInputs q = m_Media->qualityInputs();
    const double pos = m_Media->position();
    if (m_Active.kbps == 0 && q.needMbps > 0.0) {
        m_OrigNeedMbps = q.needMbps;
    }
    pumpAdvice(nowSec, q, pos);
    if (!m_HostShare) {
        return false;
    }
    if (m_ForceXcodeKbps >= 0) {  // (dev) test-script xcode=<kbps>
        SourceChoice to;
        if (m_ForceXcodeKbps > 0 && !m_TranscodeCodec.empty()) {
            to.kbps = m_ForceXcodeKbps;
            to.codec = m_TranscodeCodec;
            to.height = playerquality::heightFor(to.kbps, m_OrigWidth, m_OrigHeight, m_OrigFps, m_TranscodeCodec);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] dev: test script asked for %s%s", sourceName(to.kbps),
                    m_ForceXcodeKbps > 0 && m_TranscodeCodec.empty() ? " (the PC cannot transcode)" : "");
        m_ForceXcodeKbps = -1;
        if (to.kbps != m_Active.kbps) {
            // 緩衝滿（約 120 秒）時不可把交接點設在緩衝尾端，否則會超過 kStandbyTimeoutNs；真正的降畫質只在緩衝不到 10 秒時觸發，不受影響
            startSwitch(to, pos + std::min(kUpLeadSec, std::max(q.aheadSec - 1.0, 0.0)));
        }
        return false;
    }
    playerquality::Sample s;
    s.nowSec = nowSec;
    s.paused = m_Media->paused();
    s.holding = q.holding;
    s.bufferSec = q.aheadSec;
    s.queueFull = q.queueFull;
    s.rxMbps = q.rxMbps;
    s.recentMbps = q.recentMbps;
    s.freshMbps = q.freshMbps;
    s.freshSec = q.freshSec;
    s.freshBytes = q.freshBytes;
    s.originalMbps = m_OrigNeedMbps;
    s.remainSec = m_DurationSec > 0.0 ? std::max(m_DurationSec - pos, 0.01) : 0.0;
    const playerquality::Decision dd = m_Quality.step(s);
    if (dd.action == playerquality::Action::Stay) {
        return false;
    }
    SourceChoice to;
    double at = pos;
    if (dd.action == playerquality::Action::Down) {
        to.kbps = dd.kbps;
        to.codec = m_TranscodeCodec;
        to.height = playerquality::heightFor(dd.kbps, m_OrigWidth, m_OrigHeight, m_OrigFps, m_TranscodeCodec);
        at = pos + std::max(q.aheadSec - 1.0, 0.0);  // 舊的已經存好的播完再接（不丟內容）
    }
    else {
        if (dd.kbps > 0) {
            to.kbps = dd.kbps;
            to.codec = m_TranscodeCodec;
            to.height = playerquality::heightFor(dd.kbps, m_OrigWidth, m_OrigHeight, m_OrigFps, m_TranscodeCodec);
        }
        at = pos + std::min(kUpLeadSec, std::max(q.aheadSec - 2.0, 0.0));
    }
    if (m_DurationSec > 0.0) {
        at = std::max(pos, std::min(at, m_DurationSec - 1.0));
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-MEDIA-QUALITY] %s: buffer=%.1f s rx=%.1f Mbps (last 3 s: %.1f) avg=%.1f Mbps (%.1f s) need=%.1f Mbps original=%.1f Mbps -> %s "
                "h=%d at %.1f s (%s)",
                dd.action == playerquality::Action::Down ? "down" : "up", q.aheadSec, q.rxMbps, q.recentMbps, q.freshMbps, q.freshSec, dd.needMbps,
                m_OrigNeedMbps, sourceName(to.kbps), to.height, at, playerquality::reasonName(dd.reason));
    startSwitch(to, at);
    m_SwitchIsUp = dd.action == playerquality::Action::Up;
    return false;
}

void PlayerSession::pumpAdvice(double nowSec, const MediaPipeline::QualityInputs& q, double posSec)
{
    // 原始畫質、或主機不能轉檔：連線比影片慢時說明先暫停存多久就能一路看完；使用者暫停＝選了等，緩衝上限放寬
    (void)nowSec;
    const bool autoTranscode = m_Quality.mode() == playerquality::Mode::Auto && m_Quality.transcodeOk();
    const bool network = m_Config.source.contains(QLatin1String("://")) && !QUrl(m_Config.source).isLocalFile();
    if (autoTranscode || !network || m_DurationSec <= 0.0 || m_Ended) {
        return;
    }
    const double need = m_Active.kbps > 0 ? m_Active.kbps / 1000.0 : q.needMbps;
    const bool measured = q.freshSec >= playerquality::kFreshMinSec && q.rxMbps >= 0.0;
    const double remain = std::max(m_DurationSec - posSec, 0.0);
    const bool paused = m_Media->paused();
    if (!m_AdviceShown) {
        if (!measured || paused) {
            return;
        }
        m_Advice = playerquality::bufferAdvice(remain, q.aheadSec, q.rxMbps, need);
        if (!m_Advice.show) {
            return;
        }
        m_AdviceShown = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-MEDIA-QUALITY] advice: need=%.1f Mbps rx=%.1f Mbps remain=%.0f s buffer=%.1f s -> wait %.0f s (%s, plays %.0f s)",
                    need, q.rxMbps, remain, q.aheadSec, m_Advice.waitSec, m_Advice.feasible ? "fits" : "too big to hold",
                    m_Advice.playSec);
        if (m_Xr != nullptr) {
            const int mins = std::max(1, static_cast<int>(std::ceil((m_Advice.feasible ? m_Advice.waitSec : m_Advice.playSec) / 60.0)));
            m_Xr->showToast(m_Advice.feasible
                                ? tr("The connection (%1 Mbps) is slower than this video (%2 Mbps). Pause for about %3 min and it plays to "
                                     "the end without stopping, or keep watching.")
                                      .arg(q.rxMbps, 0, 'f', 1)
                                      .arg(need, 0, 'f', 1)
                                      .arg(mins)
                                : tr("The connection (%1 Mbps) is slower than this video (%2 Mbps). Pausing for a while lets it play about "
                                     "%3 min without stopping.")
                                      .arg(q.rxMbps, 0, 'f', 1)
                                      .arg(need, 0, 'f', 1)
                                      .arg(mins),
                            kAdviceToastMs);
        }
        return;
    }
    if (paused && !m_AdviceWaiting) {
        m_AdviceWaiting = true;
        m_Media->setQueueGoal(remain + 5.0, playerquality::kMaxWaitBytes);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] paused after the advice: buffering up to %.0f s (memory cap %.0f MB)",
                    remain + 5.0, playerquality::kMaxWaitBytes / 1048576.0);
    }
    if (m_AdviceWaiting && paused && measured) {
        m_Advice = playerquality::bufferAdvice(remain, q.aheadSec, q.rxMbps, need);  // 存夠了 show 會變成 false
    }
}

bool PlayerSession::showWaitNotice()
{
    if (!m_AdviceWaiting || !m_Media->paused()) {
        return false;
    }
    const MediaPipeline::QualityInputs q = m_Media->qualityInputs();
    QString text;
    double progress = 1.0;
    if (!m_Advice.show) {
        text = tr("Buffered enough to play to the end without stopping.");
    }
    else if (m_Advice.feasible) {
        text = tr("Buffering so it plays to the end without stopping: about %1 min left")
                   .arg(std::max(1, static_cast<int>(std::ceil(m_Advice.waitSec / 60.0))));
        progress = m_Advice.neededBufferSec > 0.0 ? q.aheadSec / m_Advice.neededBufferSec : 0.0;
    }
    else {
        const double need = m_Active.kbps > 0 ? m_Active.kbps / 1000.0 : q.needMbps;
        const double cap = playerquality::queueBudget(need, m_DurationSec, playerquality::kMaxWaitBytes).sec;
        text = tr("Buffering as much as fits: then it plays about %1 min without stopping")
                   .arg(std::max(1, static_cast<int>(std::ceil(m_Advice.playSec / 60.0))));
        progress = cap > 0.0 ? q.aheadSec / cap : 0.0;
        if (q.queueFull) {
            progress = 1.0;
        }
    }
    progress = std::clamp(progress, 0.0, 1.0);
    const QString label = tr("Buffering %1%").arg(std::clamp(static_cast<int>(progress * 100.0), 0, 100));
    const QString key = text + QLatin1Char('\n') + label;
    if (key != m_SubShown) {
        m_SubShown = key;
        m_Xr->setPlayerSubtitle(PlayerPanel::renderNotice(text, label, progress, XrContext::kSubW, XrContext::kSubH));
    }
    return true;
}

void PlayerSession::showQualityToast(const SourceChoice& c, int beforeKbps)
{
    if (m_Xr == nullptr) {
        return;
    }
    m_Xr->showToast(c.kbps <= 0 ? tr("Back to the original quality")
                    : beforeKbps > 0 && c.kbps > beforeKbps
                        ? tr("Raised to %1 Mbps, the connection is faster now").arg(c.kbps / 1000.0, 0, 'f', 1)
                        : tr("Lowered to %1 Mbps to suit the connection").arg(c.kbps / 1000.0, 0, 'f', 1),
                    kQualityToastMs);
}

}  // namespace player
