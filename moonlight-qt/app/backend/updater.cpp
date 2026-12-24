#include "updater.h"
#include "updatenotes.h"
#include "cli/commandlineparser.h"
#include "settings/streamingpreferences.h"

#include <QCoreApplication>
#include <QStandardPaths>
#include <QDir>
#include <QDateTime>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QEventLoop>
#include <QProcess>
#include <QTimer>
#include <QSysInfo>
#include <QSettings>
#include <QPointer>
#include <QDebug>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shellapi.h>
#include "updateapply_win.h"
#endif

#ifdef Q_OS_ANDROID
#include <QJniObject>
#endif

// GitHub 對未認證 IP 限 60 req/hr；只在 startUpdate()（使用者點更新）內
// 主動觸發一次。AutoUpdateChecker（§UPDATE-HEAD）平常走 github.com 網頁端的
// HEAD/302，不吃這個配額，只有備援路徑才會打同一個 API。
static const char* RELEASE_API_URL =
    "https://api.github.com/repos/finaltwinsen/VipleStream/releases/latest";

// §F9：--dev-update-url 只活在這次行程。空字串就是正式的 GitHub。
static bool devUpdateActive()
{
    return !GlobalCommandLineParser::devUpdateUrl().isEmpty();
}

// §UPDATE-PROBE：記住這台機器跑不起來的那一版（QSettings，沒有新增介面選項）。
static const char* kUnrunnableVersionKey = "autoupdate/unrunnableVersion";

// §UPDATE-PROBE：Linux AppImage 換檔前在暫存位置試跑新檔的 shell helper。
// 用新的暫存 HOME/XDG（不讀寫使用者設定與快取）、offscreen QPA（不開視窗）、逾時，
// 沒有 FUSE 時退回 APPIMAGE_EXTRACT_AND_RUN；失敗判斷在 updateassetrules.h 的純函式。
// 測試會直接從這裡抽出腳本在 Git Bash 跑假 AppImage（tests/update_assets/test_appimage_probe.sh），
// 所以抽出的內容必須是完整可執行的 bash，不能依賴 C++ 端先展開。
// 不放進 #if 裡：MSVC 對未啟用區塊裡的 raw string 會把腳本的 /* 當成註解開頭而編不過。
[[maybe_unused]] static const char kAppImageProbeScript[] = R"VIPLEPROBE(#!/bin/bash
# VipleStream Linux AppImage update probe.
# Usage: probe.sh <new-appimage> <expected-version> [timeout-seconds]
# Exit: 0 version matches; 20 libraries too old; 21 version mismatch;
#       22 timeout; 23 cannot execute; 24 other failure; 64 bad arguments;
#       25 programs cannot run from this directory (noexec), so nothing was tested.
set -u

if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    echo "viplestream-update-probe: usage: $0 <new-appimage> <expected-version> [timeout-seconds]" >&2
    exit 64
fi
NEW=$1
EXPECTED=$2
TIMEOUT=${3:-20}

case "$TIMEOUT" in
    ''|*[!0-9]*) echo "viplestream-update-probe: invalid timeout: $TIMEOUT" >&2; exit 64 ;;
esac
[ "$TIMEOUT" -gt 0 ] || { echo "viplestream-update-probe: invalid timeout: $TIMEOUT" >&2; exit 64; }
case "$EXPECTED" in
    ''|*[!0-9A-Za-z._-]*) echo "viplestream-update-probe: invalid expected version: $EXPECTED" >&2; exit 64 ;;
esac

if [ -L "$NEW" ] || [ ! -f "$NEW" ]; then
    echo "viplestream-update-probe: not a regular file: $NEW" >&2
    exit 24
fi
CANARY="$(dirname -- "$NEW")/viplestream_canary.$$"
printf '#!/bin/sh\nexit 0\n' >"$CANARY" && chmod 700 "$CANARY"
"$CANARY" >/dev/null 2>&1
canary=$?
rm -f -- "$CANARY"
if [ "$canary" -ne 0 ]; then
    echo "viplestream-update-probe: programs cannot run from the download directory" >&2
    exit 25
fi
if [ ! -x "$NEW" ]; then
    echo "viplestream-update-probe: not executable: $NEW" >&2
    exit 23
fi
case "$NEW" in
    /*) ;;
    *) NEW="$PWD/$NEW" ;;
esac

WORK=$(mktemp -d "${TMPDIR:-/tmp}/viplestream-probe.XXXXXX") || {
    echo "viplestream-update-probe: cannot create a temporary directory" >&2
    exit 24
}
cleanup() { rm -rf -- "$WORK"; }
trap cleanup EXIT
trap 'exit 130' HUP INT TERM

mkdir -p "$WORK/home" "$WORK/config" "$WORK/data" "$WORK/cache" "$WORK/state" "$WORK/runtime" "$WORK/tmp" || exit 24
chmod 700 "$WORK/home" "$WORK/runtime" 2>/dev/null || true
OUT="$WORK/output"

run_once() {
    local extract=$1
    (
        cd "$WORK/tmp" || exit 24
        unset APPIMAGE APPDIR ARGV0 OWD APPIMAGE_EXTRACT_AND_RUN
        unset LD_LIBRARY_PATH LD_PRELOAD QT_PLUGIN_PATH QML2_IMPORT_PATH QT_QML_IMPORT_PATH QT_QPA_PLATFORMTHEME
        unset QML_DISK_CACHE_PATH BASH_ENV ENV DBUS_SESSION_BUS_ADDRESS
        unset DISPLAY WAYLAND_DISPLAY XDG_CONFIG_DIRS XDG_DATA_DIRS
        export HOME="$WORK/home"
        export XDG_CONFIG_HOME="$WORK/config"
        export XDG_DATA_HOME="$WORK/data"
        export XDG_CACHE_HOME="$WORK/cache"
        export XDG_STATE_HOME="$WORK/state"
        export XDG_RUNTIME_DIR="$WORK/runtime"
        export TMPDIR="$WORK/tmp" TMP="$WORK/tmp" TEMP="$WORK/tmp"
        export QT_QPA_PLATFORM=offscreen
        export SDL_VIDEODRIVER=dummy
        export LC_ALL=C LANG=C LANGUAGE=C
        if [ "$extract" = "1" ]; then
            export APPIMAGE_EXTRACT_AND_RUN=1
        fi
        if command -v timeout >/dev/null 2>&1; then
            timeout --kill-after=2 "$TIMEOUT" "$NEW" --version
        else
            "$NEW" --version &
            child=$!
            (
                i=0
                while [ "$i" -lt "$((TIMEOUT * 10))" ]; do
                    kill -0 "$child" 2>/dev/null || exit 0
                    sleep 0.1
                    i=$((i + 1))
                done
                kill -TERM "$child" 2>/dev/null
                sleep 0.2
                kill -KILL "$child" 2>/dev/null
                exit 124
            ) &
            watchdog=$!
            wait "$child"
            rc=$?
            wait "$watchdog"
            wrc=$?
            [ "$wrc" -eq 124 ] && exit 124
            exit "$rc"
        fi
    )
}

run_once 0 >"$OUT" 2>&1
rc=$?
if [ "$rc" -ne 0 ] && [ "$rc" -ne 124 ] && [ "$rc" -ne 137 ] && grep -Eqi 'fuse|libfuse' "$OUT"; then
    echo "viplestream-update-probe: FUSE unavailable, retrying with --appimage-extract-and-run" >&2
    : >"$OUT"
    run_once 1 >>"$OUT" 2>&1
    rc=$?
fi

tr -d '\r' <"$OUT" >"$OUT.clean"
if [ -s "$OUT.clean" ]; then
    cat "$OUT.clean"
fi

if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "viplestream-update-probe: timed out after ${TIMEOUT}s" >&2
    exit 22
fi
if grep -Eq 'GLIBC_[0-9]|GLIBCXX_[0-9]|error while loading shared libraries' "$OUT.clean"; then
    exit 20
fi
if grep -Fxq "VipleStream $EXPECTED" "$OUT.clean"; then
    if [ "$rc" -eq 0 ]; then
        exit 0
    fi
    echo "viplestream-update-probe: version matched but the command exited $rc" >&2
    exit 24
fi
got=$(grep -m1 -E '^VipleStream[[:space:]]+' "$OUT.clean" || true)
if [ -n "$got" ]; then
    echo "viplestream-update-probe: version mismatch: got '$got', expected 'VipleStream $EXPECTED'" >&2
    exit 21
fi
if [ "$rc" -eq 126 ] || [ "$rc" -eq 127 ]; then
    echo "viplestream-update-probe: could not execute the new AppImage (exit $rc)" >&2
    exit 23
fi
if [ "$rc" -eq 0 ]; then
    echo "viplestream-update-probe: no version line in output (expected 'VipleStream $EXPECTED')" >&2
    exit 21
fi
echo "viplestream-update-probe: new AppImage failed with exit $rc" >&2
exit 24
)VIPLEPROBE";

Updater::Updater(QObject *parent)
    : QObject(parent),
      m_Nam(new QNetworkAccessManager(this)),
      m_CurrentReply(nullptr),
      m_DownloadFile(nullptr),
      m_BytesReceived(0),
      m_BytesTotal(0),
      m_Cancelled(false),
      m_DownloadWriteFailed(false),
      m_Platform(UpdateAssetRules::detectPlatform()),
      m_NotesReply(nullptr)
{
    m_Nam->setStrictTransportSecurityEnabled(true);
    m_Nam->setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
    if (devUpdateActive()) {
        // §F9：測試用的 asset 可以是 http://127.0.0.1。開著 HSTS 會被改寫成 https。
        m_Nam->setStrictTransportSecurityEnabled(false);
        qDebug() << "[VIPLE-UPDATE] dev update url" << GlobalCommandLineParser::devUpdateUrl();
    }

    qDebug() << "[VIPLE-UPDATE] platform" << UpdateAssetRules::describe(m_Platform)
             << "install mode =" << UpdateAssetRules::toString(UpdateAssetRules::installMode(m_Platform));
    if (m_Platform.emulated) {
        // §F9：模擬執行時 asset 仍依建置架構選（要覆蓋的是這支 binary）
        qDebug() << "[VIPLE-UPDATE] running under emulation — cpu" << m_Platform.currentArch
                 << "build" << m_Platform.buildArch << "; assets follow the build architecture";
    }
}

void Updater::cleanupStaleDownloads(const QString& currentVersion)
{
#ifdef Q_OS_ANDROID
    // 下載目錄結構：<AppDataLocation>/viplestream-update-XXXXXX/<asset>（見 startUpdate 的 staging）
    const QDir root(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation));
    const QFileInfoList stages = root.entryInfoList({QStringLiteral("viplestream-update-*")},
                                                    QDir::Dirs | QDir::NoDotAndDotDot);
    int removedDirs = 0;
    qint64 removedBytes = 0;
    for (const QFileInfo& stage : stages) {
        QDir dir(stage.absoluteFilePath());
        const QFileInfoList files = dir.entryInfoList(QDir::Files);
        int kept = 0;
        for (const QFileInfo& f : files) {
            const qint64 age = f.lastModified().secsTo(QDateTime::currentDateTime());
            if (UpdateAssetRules::shouldDeleteStaleDownload(f.fileName(), age, currentVersion)) {
                removedBytes += f.size();
                QFile::remove(f.absoluteFilePath());
            } else {
                kept++;
            }
        }
        if (kept == 0 && dir.removeRecursively()) {
            removedDirs++;
        }
    }
    qInfo("[VIPLE-UPDATE] stale download cleanup: stages=%d removedDirs=%d freed=%lld bytes current=%s",
          int(stages.size()), removedDirs, (long long)removedBytes, qPrintable(currentVersion));
#else
    Q_UNUSED(currentVersion);
#endif
}

bool Updater::autoInstallSupported() const
{
    return UpdateAssetRules::installMode(m_Platform) == UpdateAssetRules::InstallMode::AutoInstall;
}

bool Updater::backgroundInstallSupported() const
{
#ifdef Q_OS_ANDROID
    // Quest：更新一定要經過使用者按「更新」，不能在啟動時自動下載。
    return false;
#else
    return autoInstallSupported();
#endif
}

bool Updater::usesSystemInstaller() const
{
#ifdef Q_OS_ANDROID
    return true;
#else
    return false;
#endif
}

QString Updater::manualUpdateHint() const
{
    // §F9：不能自動安裝的平台，UpdateDialog 顯示這段說明＋「Open release page」
    using namespace UpdateAssetRules;
    switch (installMode(m_Platform)) {
    case InstallMode::AutoInstall:
        return QString();
    case InstallMode::NotifyOnly:
        if (m_Platform.packaging == Packaging::Flatpak) {
            // §AUTO-UPDATE：Steam Frame（arm64）用安裝腳本裝的，頭盔上的 viplestream-update.timer 會在 app 關著時自動更新
            // （沙盒裡的 app 沒辦法替自己裝 bundle）；x64 Flatpak 是本機建的，照舊手動
            if (m_Platform.arch == Arch::Arm64) {
                return tr("On the Steam Frame, VipleStream updates itself in the background while it is closed "
                          "(when installed with the installer script). "
                          "To update right away, close VipleStream and run the new installer script from the release page.");
            }
            return tr("This copy of VipleStream is installed as a Flatpak. "
                      "Download the new .flatpak from the release page and install it with "
                      "\"flatpak install --bundle <file>\". "
                      "If you installed it from a Flatpak repository, run \"flatpak update\" instead.");
        }
        if (m_Platform.arch == Arch::X64) {
            return tr("VipleStream is not running from an AppImage, so it cannot replace itself. "
                      "Download the new version from the release page.");
        }
        return tr("Automatic install is not available for Linux arm64 yet. "
                  "Download the new version from the release page.");
    case InstallMode::Unsupported:
    default:
        return tr("Automatic install is not available on this platform (%1). "
                  "Download the new version from the release page.")
            .arg(QStringLiteral("%1/%2").arg(m_Platform.currentArch, m_Platform.buildArch));
    }
}

Updater::~Updater()
{
    // §UPDATE-PROBE：解構可能發生在試跑的區域事件迴圈裡（引擎／對話框收掉）。
    // 先叫醒迴圈並殺掉探測行程；checkAppImageCanRun 醒來後看 QPointer 就知道不能再碰 this。
    if (m_ActiveProbeProcess && m_ActiveProbeProcess->state() != QProcess::NotRunning) {
        m_ActiveProbeProcess->kill();
    }
    if (m_ActiveProbeLoop) {
        m_ActiveProbeLoop->quit();
    }
    if (m_CurrentReply) {
        // §REVIEW-1119：abort() 會同步發出 finished，槽函式把 m_CurrentReply 清成空之後再 deleteLater 就會崩。
        // 和下面的 m_NotesReply 一樣，先斷開這個物件的連線。
        m_CurrentReply->disconnect(this);
        m_CurrentReply->abort();
        m_CurrentReply->deleteLater();
        m_CurrentReply = nullptr;
    }
    // §REVIEW-1111：更新摘要的請求也要中止。原本解構後它的 finished 還會進來，槽裡用的是已經解構的 Updater。
    if (m_NotesReply) {
        m_NotesReply->disconnect(this);
        m_NotesReply->abort();
        m_NotesReply->deleteLater();
        m_NotesReply = nullptr;
    }
    if (m_DownloadFile) {
        m_DownloadFile->close();
        delete m_DownloadFile;
    }
}

void Updater::setStatus(const QString& s)
{
    if (m_Status != s) {
        m_Status = s;
        emit statusChanged();
    }
}

// §REVIEW-1119：錯誤與安裝路徑會進除錯日誌。家目錄前綴改成 ~，才不會把帳號名稱一起寫出去。
static QString redactHomePath(QString text)
{
    const QString home = QDir::homePath();
    if (home.size() <= 3) {
        return text;
    }
    text.replace(home, QStringLiteral("~"));
    const QString nativeHome = QDir::toNativeSeparators(home);
    if (nativeHome != home) {
        text.replace(nativeHome, QStringLiteral("~"));
    }
    return text;
}

void Updater::fail(const QString& errorMessage)
{
    qWarning() << "[VIPLE-UPDATE] failed:" << redactHomePath(errorMessage);
    if (m_CurrentReply) {
        m_CurrentReply->abort();
        m_CurrentReply->deleteLater();
        m_CurrentReply = nullptr;
    }
    if (m_DownloadFile) {
        m_DownloadFile->close();
        m_DownloadFile->remove();
        delete m_DownloadFile;
        m_DownloadFile = nullptr;
    }
    // §REVIEW-1119：spawnHelperAndQuit 失敗（UAC 取消）時下載檔已經先關掉，
    // 這裡原本沒清暫存目錄，zip 會留在 %TEMP%。成功交給套用行程的那條不會進 fail()。
    if (!m_StageDir.isEmpty()) {
        QDir(m_StageDir).removeRecursively();
        m_StageDir.clear();
        m_DownloadPath.clear();
    }
    setStatus(QString());
    emit updateFailed(errorMessage);
}

void Updater::startUpdate(const QString& version)
{
    if (UpdateAssetRules::updateBusy(m_CurrentReply != nullptr, m_ProbeActive)) {
        qDebug() << "[VIPLE-UPDATE] startUpdate ignored — already in progress";
        return;
    }
    if (!autoInstallSupported()) {
        // §F9：UpdateDialog 在這些平台只顯示通知、不會呼叫 startUpdate；
        // 這裡是防線——連 API 都不打，更不下載。
        qDebug() << "[VIPLE-UPDATE] startUpdate refused — install mode"
                 << UpdateAssetRules::toString(UpdateAssetRules::installMode(m_Platform));
        fail(manualUpdateHint());
        return;
    }

    m_Version       = version;
    m_Cancelled     = false;
    m_ApiError.clear();
    m_DownloadWriteFailed = false;
    m_BytesReceived = 0;
    m_BytesTotal    = 0;
    emit progressChanged();

    setStatus(tr("Querying release assets…"));

    QString releaseApi = QString::fromLatin1(RELEASE_API_URL);
    if (devUpdateActive()) {
        releaseApi = GlobalCommandLineParser::devUpdateUrl() + QStringLiteral("/releases/latest");
        qDebug() << "[VIPLE-UPDATE] querying dev release" << releaseApi;
    }
    QUrl url(releaseApi);
    QNetworkRequest request(url);
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
    request.setRawHeader("User-Agent", "VipleStream-Qt-Updater/1.0");
    if (devUpdateActive()) {
        // 測試伺服器要自己回 200。跟著 3xx 會離開允許的網址。
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    }
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, true);
#else
    request.setAttribute(QNetworkRequest::HTTP2AllowedAttribute, true);
#endif
    request.setTransferTimeout(15000);

    m_CurrentReply = m_Nam->get(request);
    connect(m_CurrentReply, &QNetworkReply::readyRead, this, [this]() {
        // §REVIEW-1119：GitHub 的 release JSON 只有幾十 KB。太大就中止，避免整包讀進記憶體再解析。
        auto* reply = qobject_cast<QNetworkReply*>(sender());
        if (reply && reply->bytesAvailable() > (2 * 1024 * 1024)) {
            reply->abort();
        }
    });
    connect(m_CurrentReply, &QNetworkReply::finished,
            this, &Updater::handleAssetListFinished);
}

bool Updater::autoInstallAllowed(const QString& version) const
{
    // §UPDATE-PROBE：只擋自動更新；手動（UpdateDialog confirm）不呼叫這個，直接 startUpdate 重試。
    QSettings settings;
    const QString blocked = settings.value(QLatin1String(kUnrunnableVersionKey)).toString();
    if (!UpdateAssetRules::allowAutoInstallForVersion(blocked, version)) {
        qInfo() << "[VIPLE-UPDATE] auto install skipped for" << version
                << "— this version was already found unable to run on this system (manual retry still allowed)";
        return false;
    }
    return true;
}

void Updater::fetchReleaseNotes(const QString& version)
{
    if (version.isEmpty()) {
        return;
    }
    if (version == m_NotesVersion && (m_NotesState == QLatin1String("ready") || m_NotesState == QLatin1String("loading"))) {
        return;
    }
    if (m_NotesReply) {
        m_NotesReply->abort();  // handleNotesFinished 會因為版號不同而丟掉
    }
    m_NotesVersion = version;
    m_NotesText.clear();
    m_NotesState = QStringLiteral("loading");
    emit releaseNotesChanged();

    // §F9：--dev-update-url 時向測試來源要摘要。原本固定打 GitHub，測試用的版號在那裡沒有，
    // 對話框只會顯示讀取失敗，驗不到「依介面語系顯示哪一段」。
    QString notesUrl = QStringLiteral(
        "https://api.github.com/repos/finaltwinsen/VipleStream/releases/tags/v%1").arg(version);
    if (devUpdateActive()) {
        notesUrl = GlobalCommandLineParser::devUpdateUrl() + QStringLiteral("/releases/tags/v%1").arg(version);
    }
    QNetworkRequest request{QUrl(notesUrl)};
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
    request.setRawHeader("User-Agent", "VipleStream-Qt-Updater/1.0");
    request.setTransferTimeout(15000);
    if (devUpdateActive()) {
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    }
    m_NotesReply = m_Nam->get(request);
    m_NotesReply->setProperty("notesVersion", version);
    connect(m_NotesReply, &QNetworkReply::readyRead, this, [this]() {
        // §REVIEW-1119：同資產清單，release notes 的 JSON 不該超過 2 MB。
        auto* reply = qobject_cast<QNetworkReply*>(sender());
        if (reply && reply->bytesAvailable() > (2 * 1024 * 1024)) {
            reply->abort();
        }
    });
    connect(m_NotesReply, &QNetworkReply::finished, this, &Updater::handleNotesFinished);
}

void Updater::handleNotesFinished()
{
    auto* reply = qobject_cast<QNetworkReply*>(sender());
    if (!reply) {
        return;
    }
    reply->deleteLater();
    if (reply == m_NotesReply) {
        m_NotesReply = nullptr;
    }
    if (reply->property("notesVersion").toString() != m_NotesVersion) {
        return;  // 已經改查別的版本
    }

    QString body;
    if (reply->error() == QNetworkReply::NoError) {
        const QByteArray raw = reply->readAll();
        if (raw.size() > (2 * 1024 * 1024)) {
            qWarning() << "[VIPLE-UPDATE] release notes for" << m_NotesVersion << "exceeded 2 MB";
        }
        else {
            const QJsonDocument doc = QJsonDocument::fromJson(raw);
            body = doc.object().value(QStringLiteral("body")).toString();
        }
    }
    else {
        qWarning() << "[VIPLE-UPDATE] release notes for" << m_NotesVersion << "failed:" << reply->errorString();
    }

    // 摘要依介面語系取雙語 release notes 的其中一段（規則在 updatenotes.h）
    m_NotesText = UpdateNotes::summarize(body, StreamingPreferences::get()->uiLocaleName());
    m_NotesState = m_NotesText.isEmpty() ? QStringLiteral("failed") : QStringLiteral("ready");
    qDebug() << "[VIPLE-UPDATE] release notes for" << m_NotesVersion << m_NotesState
             << "(" << body.size() << "->" << m_NotesText.size() << "chars)";
    emit releaseNotesChanged();
}

void Updater::cancel()
{
    if (!m_CurrentReply) {
        // §UPDATE-PROBE：試跑時沒有網路 reply，取消要殺掉探測行程並叫醒區域事件迴圈。
        if (m_ProbeActive) {
            m_Cancelled = true;
            if (m_ActiveProbeProcess && m_ActiveProbeProcess->state() != QProcess::NotRunning) {
                m_ActiveProbeProcess->kill();
            }
            if (m_ActiveProbeLoop) {
                m_ActiveProbeLoop->quit();
            }
        }
        return;
    }
    m_Cancelled = true;
    m_CurrentReply->abort();
    // handleDownloadFinished / handleAssetListFinished 會看到 OperationCanceledError
    // 並走 fail() 清理；不要在這裡 emit updateFailed，避免重複信號。
}

UpdateAssetRules::ReleasePlan Updater::selectAssetForPlatform(const QJsonObject& release)
{
    // Asset 命名規則在 updateassetrules.h 的檔頭。
    // §F9：決策全部在 updateassetrules.h 的 planRelease（精確錨定＋建置架構＋
    // 版號）。asset 版號比對的是這份 JSON 的 tag_name，不是 startUpdate 收到的
    // m_Version——UI 的版號是啟動時（或快取）查到的，可能已經過時。
    using namespace UpdateAssetRules;

    const ReleasePlan plan =
        planRelease(release, m_Platform, QCoreApplication::applicationVersion());

    for (const QString& s : plan.skippedClient) {
        qDebug() << "[VIPLE-UPDATE] skip asset" << s;
    }
    if (plan.result == PlanResult::Ok) {
        qDebug() << "[VIPLE-UPDATE] matched asset" << plan.assetName
                 << "action =" << toString(plan.action) << "release tag" << plan.tagName;
    }
    else {
        qWarning() << "[VIPLE-UPDATE] no asset for" << describe(m_Platform)
                   << "— plan" << toString(plan.result) << "release tag" << plan.tagName
                   << "current" << QCoreApplication::applicationVersion()
                   << "among" << plan.assetNames;
    }
    return plan;
}

void Updater::handleAssetListFinished()
{
    QNetworkReply* reply = m_CurrentReply;
    m_CurrentReply = nullptr;
    reply->deleteLater();

    if (m_Cancelled) {
        fail(tr("Update cancelled."));
        return;
    }
    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (devUpdateActive() && httpStatus >= 300 && httpStatus < 400) {
        fail(tr("Failed to query release info: %1").arg(QStringLiteral("unexpected redirect")));
        return;
    }
    if (reply->error() != QNetworkReply::NoError) {
        // §UPDATE-SUMS：403／429（共用 IP 的 API 配額用光）或 API 本身出問題時，改用 release 附的校驗檔
        if (!devUpdateActive() && startSumsFallback(httpStatus, reply->errorString())) {
            return;
        }
        fail(tr("Failed to query release info: %1").arg(reply->errorString()));
        return;
    }

    QByteArray body = reply->readAll();
    if (body.size() > (2 * 1024 * 1024)) {
        fail(tr("Release JSON malformed: %1").arg(QStringLiteral("response too large")));
        return;
    }
    QJsonParseError pe;
    QJsonDocument doc = QJsonDocument::fromJson(body, &pe);
    if (doc.isNull() || !doc.isObject()) {
        fail(tr("Release JSON malformed: %1").arg(pe.errorString()));
        return;
    }
    processRelease(doc.object());
}

bool Updater::startSumsFallback(int httpStatus, const QString& apiError)
{
    // 版號來自不吃配額的 HEAD 通道；不是純版號就不猜網址
    if (!UpdateAssetRules::isPlainVersion(m_Version)) {
        return false;
    }
    m_ApiError = apiError;
    const QString sumsName = UpdateAssetRules::sha256SumsName(m_Version);
    qWarning() << "[VIPLE-UPDATE] release API failed (HTTP" << httpStatus << ")" << apiError
               << "- trying" << sumsName;

    QNetworkRequest request(QUrl(UpdateAssetRules::releaseDownloadUrl(m_Version, sumsName)));
    request.setRawHeader("User-Agent", "VipleStream-Qt-Updater/1.0");
    request.setTransferTimeout(15000);
    m_CurrentReply = m_Nam->get(request);
    connect(m_CurrentReply, &QNetworkReply::readyRead, this, [this]() {
        auto* reply = qobject_cast<QNetworkReply*>(sender());
        if (reply && reply->bytesAvailable() > (64 * 1024)) {
            reply->abort();
        }
    });
    connect(m_CurrentReply, &QNetworkReply::finished,
            this, &Updater::handleSumsFinished);
    return true;
}

void Updater::handleSumsFinished()
{
    QNetworkReply* reply = m_CurrentReply;
    m_CurrentReply = nullptr;
    reply->deleteLater();

    if (m_Cancelled) {
        fail(tr("Update cancelled."));
        return;
    }
    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "[VIPLE-UPDATE]" << UpdateAssetRules::sha256SumsName(m_Version)
                   << "failed:" << reply->errorString();
        fail(tr("Failed to query release info: %1").arg(m_ApiError));
        return;
    }
    const QJsonObject release = UpdateAssetRules::releaseFromSha256Sums(m_Version, reply->readAll());
    if (release.isEmpty()) {
        qWarning() << "[VIPLE-UPDATE]" << UpdateAssetRules::sha256SumsName(m_Version) << "has no usable lines";
        fail(tr("Failed to query release info: %1").arg(m_ApiError));
        return;
    }
    qDebug() << "[VIPLE-UPDATE] using" << UpdateAssetRules::sha256SumsName(m_Version)
             << "instead of the release API";
    processRelease(release);
}

void Updater::processRelease(const QJsonObject& release)
{
    using UpdateAssetRules::PlanResult;
    const UpdateAssetRules::ReleasePlan plan = selectAssetForPlatform(release);

    // §F9：實際要裝的版號以這次抓到的 release 為準。和 UI 傳進來的不同時
    // （常駐期間又發了新版、API 快取落後等）記一行；tag 有效且比目前新時改用
    // 抓到的 tag，helper 腳本檔名與狀態文字才會和真正下載的檔案一致。
    if (!plan.releaseVersion.isEmpty() && plan.releaseVersion != m_Version) {
        qDebug() << "[VIPLE-UPDATE] fetched release" << plan.tagName
                 << "differs from the version offered in the UI" << m_Version;
    }
    const bool tagIsNewer = plan.result == PlanResult::Ok ||
                            plan.result == PlanResult::NoAssets ||
                            plan.result == PlanResult::NoMatch;
    if (tagIsNewer) {
        m_Version = plan.releaseVersion;
    }

    switch (plan.result) {
    case PlanResult::Ok:
        break;
    case PlanResult::MissingTag:
        fail(tr("Release info from GitHub has no tag."));
        return;
    case PlanResult::BadTag:
        fail(tr("The latest release tag \"%1\" is not a version number.").arg(plan.tagName));
        return;
    case PlanResult::NotNewer:
        // API 回應有 max-age 快取，剛發佈時可能比 HEAD 302（AutoUpdateChecker）
        // 慢；也可能 release 被撤回。這不是「平台沒有安裝檔」，別那樣講。
        fail(tr("GitHub's release information is not up to date yet: it still reports %1, "
                "which is not newer than this version (%2). Please try again in a few minutes.")
             .arg(plan.releaseVersion, QCoreApplication::applicationVersion()));
        return;
    case PlanResult::NoAssets:
        fail(tr("Release %1 has no files attached yet. Please try again in a few minutes.")
             .arg(plan.releaseVersion));
        return;
    case PlanResult::NoMatch:
    default:
        // §F9：本平台在這次 release 沒有可安裝的 asset（還沒上傳、版號對不上、
        // 或本架構根本沒出）——不猜、不下載別的，交給 release 頁面。
        fail(tr("Release %1 has no installable package for this platform (%2).")
             .arg(plan.releaseVersion, UpdateAssetRules::describe(m_Platform)));
        return;
    }

    m_AssetName = plan.assetName;
    m_AssetUrl  = plan.assetUrl;
    m_AssetSha256 = plan.assetSha256;
    if (plan.action != UpdateAssetRules::AssetAction::AutoInstall) {
        // §F9：只通知的 asset（arm64 Flatpak／zip 等）絕不自動下載安裝
        fail(tr("VipleStream %1 is available as %2, but it has to be installed manually. %3")
             .arg(m_Version, m_AssetName, manualUpdateHint()));
        return;
    }

    qDebug() << "[VIPLE-UPDATE] selected asset" << m_AssetName << "→" << m_AssetUrl
             << "sha256" << (m_AssetSha256.isEmpty() ? QStringLiteral("<none>") : m_AssetSha256);

    // §UPDATE-DIGEST（§REVIEW-1111 第二輪）：下載回來的檔案原本只核對大小就覆蓋安裝目錄（需要時還提權）。
    // 現在：(1) 只從自己 repo 的 release 下載；(2) release 一定要帶 sha256，下載完核對（host 的自我更新早就這樣做）。
    // §REVIEW-1119：字首比對擋不住 download/../../ 其他 repo。正規化後的路徑必須仍在自己的 releases 底下。
    {
        const QUrl assetUrl(m_AssetUrl);
        bool dotDotSegment = false;
        for (const QString& segment : assetUrl.path().split(QLatin1Char('/'))) {
            if (segment == QLatin1String("..")) {
                dotDotSegment = true;
                break;
            }
        }
        bool allowed = false;
        if (devUpdateActive()) {
            // §F9：測試伺服器不在 github.com。名單與 --dev-update-url 相同，sha256 一樣必填。
            allowed = GlobalCommandLineParser::isAllowedDevUpdateUrl(m_AssetUrl)
                    && !m_AssetUrl.contains(QLatin1Char('\\'))
                    && !dotDotSegment;
        }
        else {
            const QString normalizedPath = assetUrl.adjusted(QUrl::NormalizePathSegments).path();
            allowed = assetUrl.isValid() && assetUrl.scheme() == QLatin1String("https")
                    // 沒寫埠號或寫 443 才放行。v2.0.285 把「有埠號就拒絕」改寫成「全部成立才放行」時這一項沒反過來
                    //（port(-1) != -1），GitHub 的網址沒有埠號 → 正式版自我更新一律回 unexpected download address
                    && assetUrl.host() == QLatin1String("github.com") && assetUrl.port(443) == 443
                    && assetUrl.userInfo().isEmpty() && !m_AssetUrl.contains(QLatin1Char('\\'))
                    && !dotDotSegment
                    && normalizedPath.startsWith(QLatin1String("/finaltwinsen/VipleStream/releases/download/"));
        }
        if (!allowed) {
            fail(tr("Download failed: %1").arg(QStringLiteral("unexpected download address")));
            return;
        }
    }
    if (m_AssetSha256.isEmpty()) {
        fail(tr("Download failed: %1").arg(QStringLiteral("the release does not list a SHA-256 for %1").arg(m_AssetName)));
        return;
    }
    m_DownloadHash.reset();

    // 開啟 staging 檔。放暫存位置而非 install dir，避免半套狀態污染目前安裝；helper 接手後才搬到 install dir。
    // 用隨機名稱的目錄（QTemporaryDir：只有自己可讀寫）：原本是暫存根目錄下的固定檔名，Linux 的 /tmp 是共用的，
    // 別的使用者可以先放一個同名的檔案或符號連結。
    {
#ifdef Q_OS_ANDROID
        // Quest：FileProvider 的 qtprovider_paths 只放行 files 目錄，下載檔要放在那裡才拿得到 content:// URI。
        const QString stageRoot = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        QDir().mkpath(stageRoot);
        QTemporaryDir stage(QDir(stageRoot).filePath(QStringLiteral("viplestream-update-XXXXXX")));
#else
        QTemporaryDir stage(QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
                                .filePath(QStringLiteral("viplestream-update-XXXXXX")));
#endif
        stage.setAutoRemove(false);
        if (!stage.isValid()) {
            fail(tr("Cannot open download file: %1").arg(stage.errorString()));
            return;
        }
        m_StageDir = stage.path();
    }
    m_DownloadPath = QDir(m_StageDir).filePath(m_AssetName);

    m_DownloadFile = new QFile(m_DownloadPath);
    if (!m_DownloadFile->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        fail(tr("Cannot open download file: %1").arg(m_DownloadFile->errorString()));
        return;
    }

    setStatus(tr("Downloading %1…").arg(m_AssetName));

    QNetworkRequest request{QUrl(m_AssetUrl)};
    request.setRawHeader("User-Agent", "VipleStream-Qt-Updater/1.0");
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, true);
#else
    request.setAttribute(QNetworkRequest::HTTP2AllowedAttribute, true);
#endif
    // §REVIEW-1119：資產查詢有 15 秒逾時，下載這條沒有。60 秒沒有任何位元組才中止，慢速但持續的下載不受影響。
    request.setTransferTimeout(60000);
    if (devUpdateActive()) {
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    }

    m_CurrentReply = m_Nam->get(request);
    connect(m_CurrentReply, &QNetworkReply::downloadProgress,
            this, &Updater::handleDownloadProgress);
    connect(m_CurrentReply, &QNetworkReply::readyRead, this, [this]() {
        if (m_DownloadFile && m_CurrentReply) {
            const QByteArray data = m_CurrentReply->readAll();
            m_DownloadHash.addData(data);
            // §REVIEW-1104：磁碟滿時 write 會少寫；先記下，收尾改走 fail()，不要把截斷的 zip 交給 helper
            // §REVIEW-1119：只設旗標的話檔案大小不再增加，1 GB 上限與閒置逾時都不會到，下載會一直收。
            // abort() 可能同步跑到 finished；這裡要立刻返回，不能再碰已經收掉的檔案。
            if (m_DownloadFile->write(data) != data.size()) {
                m_DownloadWriteFailed = true;
                m_CurrentReply->abort();
                return;
            }
            // §UPDATE-DIGEST：安裝檔不到 200 MB；超過 1 GB 就不是我們的檔案，別把磁碟寫滿
            if (m_DownloadFile->size() > (qint64(1) << 30)) {
                m_DownloadWriteFailed = true;
                m_CurrentReply->abort();
                return;
            }
        }
    });
    connect(m_CurrentReply, &QNetworkReply::finished,
            this, &Updater::handleDownloadFinished);
}

void Updater::handleDownloadProgress(qint64 bytesReceived, qint64 bytesTotal)
{
    m_BytesReceived = bytesReceived;
    m_BytesTotal    = bytesTotal;
    emit progressChanged();
}

void Updater::handleDownloadFinished()
{
    QNetworkReply* reply = m_CurrentReply;
    m_CurrentReply = nullptr;

    // Flush 殘留 buffer（readyRead 之後 finished 之前可能還有 bytes）
    if (m_DownloadFile && reply) {
        const QByteArray tail = reply->readAll();
        m_DownloadHash.addData(tail);
        // §REVIEW-1104：write／flush 失敗或位元組數對不上總長度，不能當成下載成功，否則會關程式去解截斷的 zip
        if (m_DownloadFile->write(tail) != tail.size() || !m_DownloadFile->flush()) {
            m_DownloadWriteFailed = true;
        }
        const qint64 written = m_DownloadFile->size();
        m_DownloadFile->close();
        if (m_BytesTotal > 0 && written != m_BytesTotal) {
            m_DownloadWriteFailed = true;
        }
    }

    if (m_Cancelled) {
        if (reply) reply->deleteLater();
        if (m_DownloadFile) {
            m_DownloadFile->remove();
            delete m_DownloadFile;
            m_DownloadFile = nullptr;
        }
        fail(tr("Update cancelled."));
        return;
    }
    // §REVIEW-1119：寫入失敗時會 abort()，reply 的錯誤會變成 Operation canceled。先看旗標，磁碟已滿才不會被蓋掉。
    if (m_DownloadWriteFailed) {
        if (reply) {
            reply->deleteLater();
        }
        QFile::remove(m_DownloadPath);
        fail(tr("Could not save the downloaded update. The disk may be full."));
        return;
    }
    if (reply && reply->error() != QNetworkReply::NoError) {
        QString err = reply->errorString();
        reply->deleteLater();
        if (m_DownloadFile) {
            m_DownloadFile->remove();
            delete m_DownloadFile;
            m_DownloadFile = nullptr;
        }
        fail(tr("Download failed: %1").arg(err));
        return;
    }
    if (reply && devUpdateActive()) {
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (httpStatus >= 300 && httpStatus < 400) {
            reply->deleteLater();
            QFile::remove(m_DownloadPath);
            fail(tr("Download failed: %1").arg(QStringLiteral("unexpected redirect")));
            return;
        }
    }
    if (reply) reply->deleteLater();

    // §UPDATE-DIGEST：和 release 回報的 sha256 不同就不安裝
    {
        const QString got = QString::fromLatin1(m_DownloadHash.result().toHex());
        if (got != m_AssetSha256) {
            qWarning() << "[VIPLE-UPDATE] sha256 mismatch: got" << got << "expected" << m_AssetSha256;
            QFile::remove(m_DownloadPath);
            fail(tr("Download failed: %1").arg(QStringLiteral("SHA-256 mismatch")));
            return;
        }
        qDebug() << "[VIPLE-UPDATE] sha256 verified" << got;
    }

    if (m_DownloadFile) {
        delete m_DownloadFile;
        m_DownloadFile = nullptr;
    }

    setStatus(tr("Preparing installer…"));
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // §UPDATE-PROBE：AppImage 覆蓋前先在暫存位置試跑新檔；失敗保留舊檔（還沒動過），
    // fail() 清掉整個 staging 並把訊息交給更新對話框。
    if (m_Platform.packaging == UpdateAssetRules::Packaging::AppImage) {
        QPointer<Updater> self(this);
        QString probeError;
        if (!checkAppImageCanRun(&probeError)) {
            if (!self) {
                return;  // 試跑期間物件已被收掉（程式結束／引擎解構），不要再碰 this
            }
            fail(m_Cancelled ? tr("Update cancelled.") : probeError);
            return;
        }
        if (!self) {
            return;
        }
    }
#endif
    if (!spawnHelperAndQuit()) {
        // spawnHelperAndQuit() 內已呼叫 fail()
        return;
    }

#ifdef Q_OS_ANDROID
    // Quest：系統安裝畫面已經叫出來，app 不結束；使用者在系統畫面確認後才會換版。
    setStatus(tr("Opening the Android installer…"));
    emit installerOpened();
#else
    setStatus(tr("Restarting to apply update…"));
    emit readyToRestart();
#endif
}

#ifdef Q_OS_WIN
// §UPDATE-SELF（2026-12-05）：Windows 不再寫腳本、不再啟動 PowerShell。
// 這裡只做一件事：用「--apply-update …」再啟動自己這支 exe（安裝目錄寫不進去時帶 UAC），
// 之後的等待、解壓、核對 sha256、換檔、失敗還原、重開都在那個行程裡（updateapply_win.h）。
//
// 為什麼換掉 PowerShell：未簽章的程式用編碼指令啟動 PowerShell 去覆蓋自己的安裝目錄，
// 防毒會把它當成木馬（已發佈的版本跑過一次更新後約一小時被移走）。
static bool isPathWritable(const QString& dir)
{
    // §REVIEW-1111（第二輪）：隨機檔名、只在不存在時建立。原本是固定檔名：那裡如果已經有一個同名的連結，
    // 開檔會把連結指到的檔案清空。
    QTemporaryFile f(QDir(dir).filePath(QStringLiteral(".vs-write-test-XXXXXX")));
    return f.open();  // 解構時自己刪掉
}

static bool shellExecuteRunas(const QString& exe, const QString& args, bool elevate)
{
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = elevate ? L"runas" : L"open";
    QString exeNative  = QDir::toNativeSeparators(exe);
    QString argsNative = args;
    sei.lpFile        = reinterpret_cast<LPCWSTR>(exeNative.utf16());
    sei.lpParameters  = reinterpret_cast<LPCWSTR>(argsNative.utf16());
    sei.nShow         = SW_HIDE;
    sei.fMask         = SEE_MASK_NOCLOSEPROCESS;
    if (!ShellExecuteExW(&sei)) {
        qWarning() << "[VIPLE-UPDATE] ShellExecuteExW failed, GetLastError ="
                   << GetLastError();
        return false;
    }
    if (sei.hProcess) {
        CloseHandle(sei.hProcess);
    }
    return true;
}
#endif

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
bool Updater::checkAppImageCanRun(QString* errorMessage)
{
    const QPointer<Updater> self(this);
    const QString probePath = QDir(m_StageDir).filePath(QStringLiteral("viplestream_probe.sh"));
    const QString downloadPath = m_DownloadPath;
    const QString version = m_Version;
    QFile sf(probePath);
    if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *errorMessage = tr("Cannot write helper script: %1").arg(sf.errorString());
        return false;
    }
    const QByteArray scriptBytes = QByteArray(kAppImageProbeScript);
    if (sf.write(scriptBytes) != scriptBytes.size() || !sf.flush()) {
        const QString err = sf.errorString();
        sf.close();
        QFile::remove(probePath);
        *errorMessage = tr("Cannot write helper script: %1").arg(err);
        return false;
    }
    sf.close();
    QFile::setPermissions(probePath,
        QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

    // 下載檔由 QFile 建立，沒有執行位元；和後面換檔 helper 一樣先加執行權限。
    // 不看 isExecutable()：暫存目錄掛成 noexec 時它也回 false，那種情況由腳本回 25。
    if (!QFile::setPermissions(downloadPath,
            QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
            QFileDevice::ReadGroup | QFileDevice::ExeGroup |
            QFileDevice::ReadOther | QFileDevice::ExeOther)) {
        QFile::remove(probePath);
        qWarning() << "[VIPLE-UPDATE] cannot make the new AppImage executable";
        *errorMessage = tr("The new version could not be executed on this system, so the update was not installed.");
        return false;
    }

    QProcess proc;
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start(QStringLiteral("/bin/bash"),
               QStringList{ probePath, downloadPath, version, QStringLiteral("20") });
    bool started = proc.waitForStarted(5000);
    bool finished = false;
    bool processTimedOut = false;
    if (started) {
        // 腳本自己有 20 秒逾時（另加 2 秒 kill-after）；外層多等一點防 helper 本身卡住。
        // 沒有 FUSE 的系統要先解開整包，等待時照常更新畫面，但不收使用者輸入（避免重入）。
        QEventLoop loop;
        QTimer guard;
        guard.setSingleShot(true);
        connect(&proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), &loop, &QEventLoop::quit);
        connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
        // 沒有 FUSE 時會跑兩次，各自最多 22 秒
        guard.start(50000);
        if (proc.state() != QProcess::NotRunning) {
            m_ProbeActive = true;
            m_ActiveProbeLoop = &loop;
            m_ActiveProbeProcess = &proc;
            loop.exec(QEventLoop::ExcludeUserInputEvents);
            if (self) {
                self->m_ActiveProbeProcess = nullptr;
                self->m_ActiveProbeLoop = nullptr;
                self->m_ProbeActive = false;
            }
            else {
                // 試跑期間物件被收掉（程式結束／引擎解構）：收掉行程與腳本就走，不再碰 this。
                if (proc.state() != QProcess::NotRunning) {
                    proc.kill();
                    proc.waitForFinished(2000);
                }
                QFile::remove(probePath);
                return false;
            }
        }
        finished = proc.state() == QProcess::NotRunning;
        if (!finished) {
            processTimedOut = true;
            proc.kill();
            proc.waitForFinished(2000);
        }
    }
    else {
        qWarning() << "[VIPLE-UPDATE] could not start the AppImage probe helper:" << proc.errorString();
    }
    const int exitCode = !started ? 24
                        : processTimedOut ? 22
                        : proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : 24;
    const QString output = QString::fromLocal8Bit(proc.readAll());
    QFile::remove(probePath);
    if (m_Cancelled) {
        *errorMessage = tr("Update cancelled.");
        return false;
    }
    if (exitCode == 25) {
        // 暫存目錄不准執行程式：測不了，不代表新版跑不起來，照原本的流程更新。
        qInfo() << "[VIPLE-UPDATE] AppImage probe skipped: programs cannot run from the download directory";
        return true;
    }

    const UpdateAssetRules::AppImageProbeVerdict verdict =
        UpdateAssetRules::classifyAppImageProbe(exitCode, processTimedOut, output, version);
    qDebug() << "[VIPLE-UPDATE] AppImage probe" << UpdateAssetRules::toString(verdict.outcome)
             << "exit" << exitCode << "reported" << verdict.reportedVersion;

    if (verdict.outcome == UpdateAssetRules::AppImageProbeOutcome::Ok) {
        QSettings settings;
        if (!settings.value(QLatin1String(kUnrunnableVersionKey)).toString().isEmpty()) {
            settings.remove(QLatin1String(kUnrunnableVersionKey));
            settings.sync();
        }
        return true;
    }

    const QString detail = verdict.detail.isEmpty() ? QStringLiteral("(no output)") : verdict.detail;
    qWarning() << "[VIPLE-UPDATE] new AppImage" << version << "failed the trial run:"
               << UpdateAssetRules::toString(verdict.outcome) << "—" << redactHomePath(detail);
    if (!output.trimmed().isEmpty()) {
        // 除了重點行，留一小段完整輸出方便判斷（路徑可能落在家目錄就遮掉）。
        qWarning().noquote() << "[VIPLE-UPDATE] probe output:"
                             << redactHomePath(output.trimmed().left(600));
    }
    if (verdict.rememberAsUnrunnable) {
        QSettings settings;
        settings.setValue(QLatin1String(kUnrunnableVersionKey), version);
        settings.sync();
        qInfo() << "[VIPLE-UPDATE] remembered version" << version
                << "as unable to run on this system; automatic updates will skip it";
    }

    switch (verdict.outcome) {
    case UpdateAssetRules::AppImageProbeOutcome::LibrariesTooOld:
        *errorMessage = tr("This system's libraries are too old to run the new version, so the update was not installed. The current version is still in use.");
        break;
    case UpdateAssetRules::AppImageProbeOutcome::VersionMismatch:
        *errorMessage = tr("The downloaded update did not report version %1, so it was not installed.").arg(version);
        break;
    case UpdateAssetRules::AppImageProbeOutcome::Timeout:
        *errorMessage = tr("The new version did not start in time, so the update was not installed.");
        break;
    case UpdateAssetRules::AppImageProbeOutcome::NotExecutable:
        *errorMessage = tr("The new version could not be executed on this system, so the update was not installed.");
        break;
    default:
        *errorMessage = tr("The new version failed to start on this system, so the update was not installed.");
        break;
    }
    return false;
}
#endif

bool Updater::spawnHelperAndQuit()
{
#ifdef Q_OS_ANDROID
    // Quest：沒有可以替自己換檔的 helper。下載、驗 sha256 完之後用 ACTION_VIEW＋
    // FileProvider 把 APK 交給系統的套件安裝程式；app 留在背景，不自己結束。
    const QJniObject context = QNativeInterface::QAndroidApplication::context();
    if (!context.isValid()) {
        fail(tr("Failed to open the Android installer."));
        return false;
    }
    const QJniObject path = QJniObject::fromString(m_DownloadPath);
    const jboolean opened = QJniObject::callStaticMethod<jboolean>(
        "io/github/finaltwinsen/viplestream/QuestUpdateInstaller",
        "install",
        "(Landroid/content/Context;Ljava/lang/String;)Z",
        context.object(), path.object());
    if (!opened) {
        fail(tr("Failed to open the Android installer."));
        return false;
    }
    qDebug() << "[VIPLE-UPDATE] handed the APK to the system package installer";
    return true;

#elif defined(Q_OS_WIN)
    const QString installDir = QCoreApplication::applicationDirPath();
    const QString exePath    = QCoreApplication::applicationFilePath();

    const bool needElevate = !isPathWritable(installDir);
    qDebug() << "[VIPLE-UPDATE] install dir" << redactHomePath(installDir)
             << "writable =" << !needElevate;

    // 參數全部放在命令列（沒有落地的腳本可以被換掉，同 §UPDATE-NOFILE）。套用行程只會更新它自己那支 exe
    // 所在的目錄，所以不傳安裝目錄。zip 在使用者的暫存目錄：套用行程會先把它複製進安裝目錄、
    // 對副本再核對一次 sha256 才解壓（提權時安裝目錄只有系統管理員能寫）。
    UpdateApplyWin::ApplyArgs applyArgs;
    applyArgs.appPid    = DWORD(QCoreApplication::applicationPid());
    applyArgs.zipPath   = QDir::toNativeSeparators(m_DownloadPath).toStdWString();
    applyArgs.sha256    = m_AssetSha256.toLatin1().toStdString();
    applyArgs.version   = m_Version.toStdWString();
    applyArgs.dropAdmin = needElevate;
    // §REVIEW-1104：舊程式 90 秒內沒結束就不覆蓋。那時這個行程的翻譯已經不在，提示文字先傳過去。
    applyArgs.timeoutMessage = tr("The update was not installed because VipleStream did not exit in time. "
                                  "Please close VipleStream and try updating again.").toStdWString();
    const QString args = QString::fromStdWString(UpdateApplyWin::buildApplyParameters(applyArgs));
    if (args.size() > 30000) {
        fail(tr("Failed to launch updater (UAC denied or PowerShell missing)."));
        return false;
    }

    qDebug() << "[VIPLE-UPDATE] handing over to the apply process, elevate =" << needElevate;
    if (!shellExecuteRunas(exePath, args, needElevate)) {
        // 使用者取消 UAC prompt 也會走這條。
        // 這句訊息還留著「PowerShell」是為了沿用 30 個語系已有的翻譯；下一次整理翻譯時再改字。
        fail(tr("Failed to launch updater (UAC denied or PowerShell missing)."));
        return false;
    }
    return true;

#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    if (m_Platform.packaging == UpdateAssetRules::Packaging::Deb) {
        // §CLIENT-DEB：下載檔在使用者可寫的暫存目錄。helper 會先複製再驗套件名與版號，
        // 所以不把 sha256 當參數傳進去（呼叫端可以連雜湊一起換掉）。
        // 安裝失敗不重開：更新模式 2 會一啟動就再叫 pkexec。下次使用者自己打開才再通知。
        const QString helperBin = QStringLiteral("/usr/libexec/viplestream-client/self-update");
        const QFileInfo helperInfo(helperBin);
        const QFile::Permissions helperPerms = helperInfo.permissions();
        if (helperInfo.isSymLink() || !helperInfo.isFile() || !helperInfo.isExecutable()
                || helperInfo.ownerId() != 0
                || (helperPerms & (QFileDevice::WriteGroup | QFileDevice::WriteOther))) {
            fail(tr("This install cannot update itself yet. Install the new .deb from the release page once, then try again."));
            return false;
        }
        const QFileInfo pkexec(QStringLiteral("/usr/bin/pkexec"));
        if (!pkexec.isExecutable()) {
            fail(tr("pkexec is not installed, so the update cannot be applied automatically."));
            return false;
        }

        const qint64 pid = QCoreApplication::applicationPid();
        const QString tempRoot = m_StageDir.isEmpty()
                ? QStandardPaths::writableLocation(QStandardPaths::TempLocation)
                : m_StageDir;
        const QString helperPath = QDir(tempRoot).filePath(QStringLiteral("viplestream_update_%1.sh").arg(m_Version));
        const QString script = QStringLiteral(
            "#!/bin/bash\n"
            "set -u\n"
            "APP_PID=\"$1\"\n"
            "DEB=\"$2\"\n"
            "HELPER=/usr/libexec/viplestream-client/self-update\n"
            "LOG_DIR=\"${XDG_CACHE_HOME:-${HOME:-/tmp}/.cache}/viplestream\"\n"
            "umask 077\n"
            "mkdir -p \"$LOG_DIR\" 2>/dev/null || true\n"
            "LOG=\"$LOG_DIR/update.log\"\n"
            "log() { echo \"$(date '+%F %T') [VIPLE-UPDATE] $*\" >> \"$LOG\" 2>/dev/null || true; }\n"
            "note() {\n"
            "  log \"$1\"\n"
            "  if command -v notify-send >/dev/null 2>&1; then\n"
            "    notify-send \"VipleStream\" \"$1\" >/dev/null 2>&1 || true\n"
            "  fi\n"
            "}\n"
            "cleanup_download() {\n"
            "  rm -f -- \"$DEB\" \"$0\"\n"
            "  rmdir \"$(dirname -- \"$0\")\" 2>/dev/null || true\n"
            "}\n"
            "if [ -L \"$HELPER\" ] || [ ! -f \"$HELPER\" ] || [ ! -x \"$HELPER\" ]; then\n"
            "  note \"self-update helper is missing; update not installed\"\n"
            "  cleanup_download\n"
            "  exit 4\n"
            "fi\n"
            "owner=$(stat -c '%u' \"$HELPER\" 2>/dev/null || true)\n"
            "mode=$(stat -c '%a' \"$HELPER\" 2>/dev/null || true)\n"
            "case \"$mode\" in\n"
            "  ''|*[!0-7]*)\n"
            "    note \"self-update helper mode is unexpected; update not installed\"\n"
            "    cleanup_download\n"
            "    exit 4\n"
            "    ;;\n"
            "esac\n"
            "if [ \"$owner\" != 0 ] || [ $(( 8#$mode & 022 )) -ne 0 ]; then\n"
            "  note \"self-update helper is not root-owned or is writable; update not installed\"\n"
            "  cleanup_download\n"
            "  exit 4\n"
            "fi\n"
            "for i in $(seq 1 180); do\n"
            "  kill -0 \"$APP_PID\" 2>/dev/null || break\n"
            "  sleep 0.5\n"
            "done\n"
            "if kill -0 \"$APP_PID\" 2>/dev/null; then\n"
            "  note \"the app did not exit in time; update not installed\"\n"
            "  cleanup_download\n"
            "  exit 2\n"
            "fi\n"
            "log \"running pkexec self-update\"\n"
            "pkexec \"$HELPER\" \"$DEB\" >> \"$LOG\" 2>&1\n"
            "rc=$?\n"
            "if [ \"$rc\" -ne 0 ]; then\n"
            "  note \"deb install failed (rc $rc); the previous version is still installed and the update notification returns when VipleStream next starts\"\n"
            "  cleanup_download\n"
            "  exit 1\n"
            "fi\n"
            "log \"installed; restarting /usr/bin/viplestream\"\n"
            "cleanup_download\n"
            "nohup /usr/bin/viplestream >/dev/null 2>&1 &\n"
            "disown\n"
            "exit 0\n"
        );

        QFile sf(helperPath);
        if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            fail(tr("Cannot write helper script: %1").arg(sf.errorString()));
            return false;
        }
        const QByteArray scriptBytes = script.toUtf8();
        if (sf.write(scriptBytes) != scriptBytes.size() || !sf.flush()) {
            const QString err = sf.errorString();
            sf.close();
            QFile::remove(helperPath);
            fail(tr("Cannot write helper script: %1").arg(err));
            return false;
        }
        sf.close();
        QFile::setPermissions(helperPath,
            QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
            QFileDevice::ReadGroup | QFileDevice::ExeGroup |
            QFileDevice::ReadOther | QFileDevice::ExeOther);

        if (!QProcess::startDetached(QStringLiteral("/bin/bash"),
                                     QStringList{ helperPath, QString::number(pid), m_DownloadPath })) {
            fail(tr("Failed to launch updater helper script."));
            return false;
        }
        qDebug() << "[VIPLE-UPDATE] scheduling deb install via pkexec";
        return true;
    }

    // AppImage 路徑必須從 APPIMAGE 環境變數取得 — applicationFilePath()
    // 在 AppImage 內會回傳 mount 點下的內部 binary 路徑，不是 .AppImage 本身。
    QByteArray appImage = qgetenv("APPIMAGE");
    if (appImage.isEmpty()) {
        fail(tr("Not running from AppImage — APPIMAGE env not set. "
                "Please reinstall manually."));
        return false;
    }
    QString currentAppImage = QString::fromLocal8Bit(appImage);
    qint64  pid             = QCoreApplication::applicationPid();

    // AppImage 通常在 ~/Applications/ 或 ~/Downloads/，user-writable；
    // 若在 /opt 等 system 路徑就 fail。
    if (!QFileInfo(QFileInfo(currentAppImage).absolutePath()).isWritable()) {
        fail(tr("AppImage directory not writable: %1. Move VipleStream to a "
                "user-writable location (e.g. ~/Applications/) and retry.")
             .arg(QFileInfo(currentAppImage).absolutePath()));
        return false;
    }

    QString tempRoot   = m_StageDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::TempLocation) : m_StageDir;
    QString helperPath = QDir(tempRoot).filePath(QStringLiteral("viplestream_update_%1.sh").arg(m_Version));

    QString script = QStringLiteral(
        "#!/bin/bash\n"
        "APP_PID=\"$1\"\n"
        "NEW_APPIMAGE=\"$2\"\n"
        "CURRENT_APPIMAGE=\"$3\"\n"
        // §REVIEW-1111：和 Windows 一樣等 90 秒（VR 收尾可以超過 30 秒），還沒結束就放棄。原本 30 秒後照樣覆蓋並重開：
        // 舊行程還握著單一實例鎖，新的那個被擋掉就退出，使用者看到的是「更新後程式沒有再打開」。
        "for i in $(seq 1 180); do\n"
        "  kill -0 \"$APP_PID\" 2>/dev/null || break\n"
        "  sleep 0.5\n"
        "done\n"
        "if kill -0 \"$APP_PID\" 2>/dev/null; then\n"
        "  echo \"VipleStream updater: the app did not exit in time; update not installed\" >&2\n"
        "  exit 2\n"
        "fi\n"
        // §REVIEW-1213 M25：NEW_APPIMAGE 在暫存目錄（多半是 tmpfs），跟 CURRENT_APPIMAGE 不同檔案系統時 mv 會退化成
        // 「截斷目的地再複製」，複製到一半失敗（磁碟滿、I/O 錯誤）就留下截斷的執行檔，舊版也沒了、更新器自己也開不起來。
        // 改成先複製到同一目錄的暫存檔、sync，再 mv（同檔案系統＝rename，不是成功就是原檔不動）；失敗就刪暫存檔、重開舊版
        "TMP_APPIMAGE=\"$CURRENT_APPIMAGE.new.$$\"\n"
        "fail() { rm -f \"$TMP_APPIMAGE\"; echo \"VipleStream updater: $1; keeping the current version\" >&2;"
        " nohup \"$CURRENT_APPIMAGE\" >/dev/null 2>&1 & disown; exit 1; }\n"
        "cp -f \"$NEW_APPIMAGE\" \"$TMP_APPIMAGE\" || fail \"copy failed\"\n"
        "chmod +x \"$TMP_APPIMAGE\" || fail \"chmod failed\"\n"
        "sync \"$TMP_APPIMAGE\" 2>/dev/null || sync\n"
        "mv -f \"$TMP_APPIMAGE\" \"$CURRENT_APPIMAGE\" || fail \"rename failed\"\n"
        "rm -f \"$NEW_APPIMAGE\"\n"
        "rm -f \"$0\"; rmdir \"$(dirname \"$0\")\" 2>/dev/null\n"
        "nohup \"$CURRENT_APPIMAGE\" >/dev/null 2>&1 &\n"
        "disown\n"
    );

    QFile sf(helperPath);
    if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        fail(tr("Cannot write helper script: %1").arg(sf.errorString()));
        return false;
    }
    // §REVIEW-1118：同 Windows。寫不完整就不要交給 bash，否則更新會安靜失敗、程式也已經關了。
    const QByteArray scriptBytes = script.toUtf8();
    if (sf.write(scriptBytes) != scriptBytes.size() || !sf.flush()) {
        const QString err = sf.errorString();
        sf.close();
        QFile::remove(helperPath);
        fail(tr("Cannot write helper script: %1").arg(err));
        return false;
    }
    sf.close();
    QFile::setPermissions(helperPath,
        QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
        QFileDevice::ReadGroup | QFileDevice::ExeGroup |
        QFileDevice::ReadOther | QFileDevice::ExeOther);

    QStringList args{ QString::number(pid), m_DownloadPath, currentAppImage };
    if (!QProcess::startDetached(QStringLiteral("/bin/bash"),
                                 QStringList{ helperPath } + args)) {
        fail(tr("Failed to launch updater helper script."));
        return false;
    }
    return true;

#else
    fail(tr("Automatic update not supported on this platform."));
    return false;
#endif
}
