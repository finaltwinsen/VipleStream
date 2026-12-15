#include "vrnetbenchrunner.h"

#include "backend/computermanager.h"
#include "backend/nvcomputer.h"
#include "backend/vrlauncher.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>

#include <Limelight.h>
#include <SDL.h>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
constexpr int kStates = 3;                // B → C → B
constexpr qint64 kPauseTimeoutMs = 20000; // 服務暫停家用 Wi-Fi 的等待上限
constexpr qint64 kResumeTimeoutMs = 60000;
constexpr qint64 kSettleAdapterMs = 6000;   // 切到只用轉接器之後
constexpr qint64 kSettleHomeMs = 20000;     // 接回家用 Wi-Fi 之後（單一無線電重新連線，熱點跟著掉約 20 秒）
constexpr qint64 kBetweenStepsMs = 3000;    // 上一階的子行程結束、host 停掉片段
// 一階的子行程超過這麼久還沒結束就強制結束（正常＝步長＋連線約 15 秒；子行程自己在寫完結果 20 秒後也會結束）
constexpr qint64 kStepTimeoutExtraMs = 150000;

bool stateIsAdapterOnly(int idx) { return idx == 1; }
QString stateName(int idx) { return stateIsAdapterOnly(idx) ? QStringLiteral("C") : QStringLiteral("B"); }
qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

// §REVIEW-1119：跟 vrnetmode.h 的 locKeySafe 一樣。/、\ 或換行會讓 QSettings 切成別的群組，讀取端也會拒讀。
bool locKeySafe(const QString& loc)
{
    return !loc.isEmpty() && loc.size() <= 128
        && !loc.contains(QLatin1Char('/')) && !loc.contains(QLatin1Char('\\'))
        && !loc.contains(QLatin1Char('\n')) && !loc.contains(QLatin1Char('\r'));
}
}  // namespace

VrNetBenchRunner::VrNetBenchRunner(QObject* parent) : QObject(parent)
{
    QString dataHome = qEnvironmentVariable("XDG_DATA_HOME");
    // §REVIEW-1119：XDG 規定必須是絕對路徑。相對路徑會跟著工作目錄走。
    // QStandardPaths 會讀同一個變數，所以不能拿它當退路，這個測試直接不做。
    if (!dataHome.isEmpty() && !QDir::isAbsolutePath(dataHome)) {
        dataHome.clear();
    } else if (dataHome.isEmpty()) {
        dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    }
    if (!dataHome.isEmpty()) {
        m_Dir = QDir(dataHome).filePath(QStringLiteral("viplestream"));
    }
    m_Timer.setInterval(500);
    connect(&m_Timer, &QTimer::timeout, this, &VrNetBenchRunner::tick);
}

VrNetBenchRunner::~VrNetBenchRunner()
{
    if (m_AdapterOnly) {
        writeRequest(false);  // 程式結束：交還家用 Wi-Fi（服務 5 秒沒看到心跳也會自己交還）
    }
}

int VrNetBenchRunner::progress() const
{
    if (m_Phase == Phase::Idle) {
        return m_Verdict.isEmpty() ? 0 : 100;
    }
    const int perState = NetBench::ladderEyes().size();
    return qBound(0, (m_StateIdx * perState + m_EyeIdx) * 100 / (kStates * perState), 99);
}

QVariantList VrNetBenchRunner::rows() const
{
    QVariantList out;
    for (size_t li = 0; li < m_Ladders.size(); ++li) {
        const NetBench::Ladder& l = m_Ladders[li];
        for (const NetBench::StepResult& s : l.steps) {
            QVariantMap m;
            m[QStringLiteral("state")] = l.state == QLatin1String("C") ? tr("Adapter only") : tr("Home Wi-Fi + adapter");
            m[QStringLiteral("eye")] = s.eye;
            m[QStringLiteral("held")] = s.held;
            m[QStringLiteral("deficit")] = s.ran ? QString::number(s.deficitPct, 'f', 2) + QLatin1Char('%') : QStringLiteral("-");
            m[QStringLiteral("mtp95")] = s.ran && s.mtp95 > 0 ? QString::number(s.mtp95, 'f', 1) : QStringLiteral("-");
            m[QStringLiteral("mbps")] = s.ran ? QString::number(s.recvMbps, 'f', 0) : QStringLiteral("-");
            QString note;
            if (!s.ran) {
                note = tr("no result");
            }
            else if (s.half) {
                note = s.headsetLimited ? tr("headset limit") : tr("dropped to half rate");
            }
            else if (!s.held) {
                note = s.headsetLimited ? tr("headset limit") : tr("not smooth");
            }
            m[QStringLiteral("note")] = note;
            out << m;
        }
    }
    return out;
}

QString VrNetBenchRunner::lastSaved() const
{
    QSettings settings;
    return settings.value(QStringLiteral("vrnetbench/last")).toString();
}

void VrNetBenchRunner::log(const QString& msg)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-NETBENCH] %s", qUtf8Printable(msg));
}

void VrNetBenchRunner::setStatus(const QString& s)
{
    m_Status = s;
    emit changed();
}

bool VrNetBenchRunner::start(QObject* launcher, QObject* computerManager)
{
    if (running()) {
        return false;
    }
    m_Launcher = qobject_cast<VrLauncher*>(launcher);
    m_Cm = qobject_cast<ComputerManager*>(computerManager);
    m_Cancel = false;
    m_Retried = false;
    m_StateIdx = 0;
    m_EyeIdx = 0;
    if (m_Launcher == nullptr || m_Cm == nullptr || m_Dir.isEmpty()) {
        setStatus(tr("The network test is not available here."));
        return false;
    }
    if (m_Launcher->running()) {
        setStatus(tr("Stop the current stream first."));
        return false;
    }
    // 主機：線上、配對過、有 PCVR 的第一台
    m_Computer = nullptr;
    for (NvComputer* c : m_Cm->getComputers()) {
        QReadLocker lock(&c->lock);
        if (c->state == NvComputer::CS_ONLINE && c->pairState == NvComputer::PS_PAIRED &&
                (c->vipleStreamVr & VIPLE_VR_SERVER_CAP_PCVR) && !c->activeAddress.isNull()) {
            m_Computer = c;
            break;
        }
    }
    if (m_Computer == nullptr) {
        setStatus(tr("No VR-capable host is online. Turn on the host PC and try again."));
        return false;
    }
    const NetStatus st = readStatus();
    // §REVIEW-1215 R049：不修——各階段對 helper 狀態的檢查維持原樣（開始時只看新鮮、只用轉接器的階段才看狀態、不新鮮不計）。
    // 連家用 Wi-Fi 的階段也檢查、不新鮮也算失聯的話，nmcli 慢個幾秒或家用 Wi-Fi 漫遊就整輪作廢；門檻沒有在頭盔上量過。
    if (!st.fresh) {
        setStatus(tr("The headset network helper is not running. Reinstall VipleStream with the Steam Frame installer script."));
        return false;
    }
    if (!st.apStation) {
        setStatus(tr("The streaming adapter is not connected, so there is nothing to compare."));
        return false;
    }
    if (hostFor(true).isEmpty()) {
        setStatus(tr("The host has no address on the streaming adapter's network."));
        return false;
    }
    m_Loc = st.loc;
    // §REVIEW-1111：上一輪的表與結論等前面的檢查都過了才清。原本一進來就清，主機離線、轉接器沒接這類
    // 「根本沒開測」的失敗也會把畫面上的上一輪結果洗掉。
    m_Ladders.clear();
    m_Verdict.clear();
    m_AdapterLostTicks = 0;
    // §REVIEW-1111：改成排進事件佇列。子行程在 start() 返回之前就失敗時，finished 是在 launchNetBenchStep 裡面
    // 直接發出來的，那時階段還沒改成 Step、訊號被丟掉，之後整個測試停在那一階，取消也結束不了。
    connect(m_Launcher, &VrLauncher::finished, this, &VrNetBenchRunner::onChildFinished,
            static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::UniqueConnection));
    // §REVIEW-1119：loc 不合鍵名規則時不印原文，避免換行把 log 拆開。
    const QString locLog = m_Loc.isEmpty() ? QStringLiteral("(none)")
                                           : (locKeySafe(m_Loc) ? m_Loc : QStringLiteral("(rejected)"));
    log(QStringLiteral("start: host=%1 loc=%2").arg(hostFor(false), locLog));
    m_Timer.start();
    beginState();
    return true;
}

void VrNetBenchRunner::cancel()
{
    if (!running()) {
        return;
    }
    m_Cancel = true;
    log(QStringLiteral("cancel requested"));
    if (m_Phase != Phase::Step || m_Launcher == nullptr || !m_Launcher->running()) {
        finish(tr("Cancelled."));  // 沒有子行程在跑就不會有人來通知「這一階結束」，直接收
    }
    else {
        setStatus(tr("Cancelling after this step..."));
    }
}

void VrNetBenchRunner::beginState()
{
    m_EyeIdx = 0;
    NetBench::Ladder l;
    l.state = stateName(m_StateIdx);
    m_Ladders.push_back(l);
    const bool want = stateIsAdapterOnly(m_StateIdx);
    m_PhaseStartMs = nowMs();
    if (want != m_AdapterOnly) {
        m_AdapterOnly = want;
        writeRequest(want);
        log(QStringLiteral("state %1: %2").arg(l.state, want ? QStringLiteral("pausing home Wi-Fi") : QStringLiteral("giving home Wi-Fi back")));
        setStatus(want ? tr("Pausing the headset's home Wi-Fi...") : tr("Reconnecting the headset's home Wi-Fi..."));
        m_Phase = Phase::SwitchNet;
    }
    else {
        log(QStringLiteral("state %1: no switch needed").arg(l.state));
        m_Phase = Phase::Settle;
        m_PhaseStartMs = nowMs() - (stateIsAdapterOnly(m_StateIdx) ? kSettleAdapterMs : kSettleHomeMs);  // 不用等
    }
    emit changed();
}

void VrNetBenchRunner::tick()
{
    if (m_AdapterOnly) {
        writeRequest(true);  // 心跳：服務 5 秒沒看到就交還家用 Wi-Fi
    }
    const qint64 now = nowMs();
    switch (m_Phase) {
    case Phase::SwitchNet: {
        const NetStatus st = readStatus();
        if (m_AdapterOnly) {
            if (st.applied == QLatin1String("adapter-only")) {
                log(QStringLiteral("home Wi-Fi paused; settling"));
                m_Phase = Phase::Settle;
                m_PhaseStartMs = now;
                setStatus(tr("Home Wi-Fi paused; waiting for the adapter link to settle..."));
            }
            else if (now - m_PhaseStartMs > kPauseTimeoutMs) {
                finish(tr("Could not pause the headset's home Wi-Fi (%1).").arg(st.err.isEmpty() ? tr("no answer from the helper") : st.err));
            }
        }
        else {
            // §REVIEW-1111：狀態字來自 helper 的 nmcli；helper 已固定用英文輸出（install-steamframe.sh 的 LC_ALL=C）。
            // 舊版 helper 在非英文系統會寫成譯文，這裡刻意不放寬——譯文分不出「已連線」還是「已斷線」。
            if (st.applied == QLatin1String("normal") && st.wlan0.startsWith(QLatin1String("connected"))) {
                log(QStringLiteral("home Wi-Fi reconnected; settling"));
                m_Phase = Phase::Settle;
                m_PhaseStartMs = now;
                setStatus(tr("Home Wi-Fi reconnected; waiting for the network to settle..."));
            }
            else if (now - m_PhaseStartMs > kResumeTimeoutMs) {
                finish(tr("The headset's home Wi-Fi did not reconnect (state: %1).").arg(st.wlan0));
            }
        }
        return;
    }
    case Phase::Settle: {
        const qint64 need = stateIsAdapterOnly(m_StateIdx) ? kSettleAdapterMs : kSettleHomeMs;
        if (now - m_PhaseStartMs >= need) {
            launchStep();
        }
        return;
    }
    case Phase::Step:
        // §REVIEW-1111：只用轉接器的那幾階進行中，helper 自己把家用 Wi-Fi 交還（轉接器那邊的連線不見了）的話，
        // 這一階量到的其實是家用 Wi-Fi，卻會被當成「只用轉接器」的成績拿去比、存成這個地點 14 天的選擇。
        // 連續三次（約 1.5 秒）都不是 adapter-only 就整個放棄、不存結果。
        if (m_AdapterOnly) {
            const NetStatus st = readStatus();
            if (st.fresh && (st.applied != QLatin1String("adapter-only") || !st.apStation)) {
                if (++m_AdapterLostTicks >= 3) {
                    log(QStringLiteral("adapter-only state lost during a step (applied=%1 ap_station=%2)").arg(st.applied).arg(st.apStation));
                    if (m_Launcher != nullptr) {
                        m_Launcher->killChild();
                    }
                    finish(tr("The streaming adapter dropped out during the test, so no choice was saved. Try again."));
                    return;
                }
            }
            else {
                m_AdapterLostTicks = 0;
            }
        }
        if (now - m_PhaseStartMs > NetBench::kDefaultStepSec * 1000ll + kStepTimeoutExtraMs && m_Launcher != nullptr) {
            if (!m_Launcher->running()) {
                finish(tr("Could not start the test stream."));
                return;
            }
            log(QStringLiteral("step did not end in time - stopping the stream process"));
            m_PhaseStartMs = now;  // killChild 之後 finished() 會進 onChildFinished
            m_Launcher->killChild();
        }
        return;
    default:
        return;
    }
}

QString VrNetBenchRunner::resultPath() const
{
    return QDir(m_Dir).filePath(QStringLiteral("netbench-step.json"));
}

void VrNetBenchRunner::launchStep()
{
    if (m_Cancel) {
        finish(tr("Cancelled."));
        return;
    }
    if (m_Launcher == nullptr) {
        finish(tr("The network test is not available here."));
        return;
    }
    const int eye = NetBench::ladderEyes().value(m_EyeIdx);
    const QString path = resultPath();
    QDir().mkpath(m_Dir);
    QFile::remove(path);
    const QString host = hostFor(stateIsAdapterOnly(m_StateIdx));
    if (host.isEmpty() || !m_Launcher->launchNetBenchStep(host, eye, NetBench::kDefaultStepSec, path)) {
        finish(tr("Could not start the test stream."));
        return;
    }
    m_Phase = Phase::Step;
    m_PhaseStartMs = nowMs();
    const QString stateText = stateIsAdapterOnly(m_StateIdx) ? tr("adapter only") : tr("home Wi-Fi + adapter");
    setStatus(tr("Testing %1: %2 x %2 per eye at 144 Hz (step %3 of up to %4)...")
                  .arg(stateText).arg(eye).arg(m_StateIdx * NetBench::ladderEyes().size() + m_EyeIdx + 1)
                  .arg(kStates * NetBench::ladderEyes().size()));
}

void VrNetBenchRunner::onChildFinished(int exitCode, const QString& error)
{
    if (m_Phase != Phase::Step) {
        return;
    }
    const int eye = NetBench::ladderEyes().value(m_EyeIdx);
    NetBench::StepResult r = NetBench::readResult(resultPath(), eye);
    if (!r.ran && r.error.isEmpty()) {
        r.error = QStringLiteral("no measurements");
    }
    if (!error.isEmpty()) {
        r.error = error;
    }
    // 一次性的狀況重跑一次（三個網路狀態用同一條規則）：
    //   整階沒影像（11-09：頭盔硬體解碼器有一階 0 張解出，跟網路無關）、
    //   差一點沒過（沒掉到半速、缺額 ≤ 1%，只是某一兩次連續重複超過 3 格——11-09 C 在 1152 只有一次 5 格就判不撐住）
    const bool noVideo = !r.ran || (r.recvMbps < 1.0 && r.deficitPct > 99.0);
    const bool marginal = r.ran && !r.held && !r.half && r.deficitPct <= 1.0;
    if ((noVideo || marginal) && !m_Retried && !m_Cancel) {
        m_Retried = true;
        log(QStringLiteral("state %1 eye=%2: %3 - running this step once more")
                .arg(m_Ladders.back().state).arg(eye)
                .arg(noVideo ? QStringLiteral("no video") : QStringLiteral("only just missed (deficit %1%, run %2)").arg(r.deficitPct, 0, 'f', 3).arg(r.maxRun)));
        m_Phase = Phase::Settle;
        m_PhaseStartMs = nowMs() - (stateIsAdapterOnly(m_StateIdx) ? kSettleAdapterMs : kSettleHomeMs) + kBetweenStepsMs;
        emit changed();
        return;
    }
    m_Retried = false;
    m_Ladders.back().steps.push_back(r);
    log(QStringLiteral("state %1 eye=%2 exit=%3 held=%4 deficit=%5% rep10=%6 run=%7 half=%8 mtp95=%9 recv=%10 Mbps lateNet=%11 lateHeadset=%12%13")
            .arg(m_Ladders.back().state).arg(eye).arg(exitCode).arg(r.held ? 1 : 0).arg(r.deficitPct, 0, 'f', 3).arg(r.rep10, 0, 'f', 1)
            .arg(r.maxRun).arg(r.half ? 1 : 0).arg(r.mtp95, 0, 'f', 1).arg(r.recvMbps, 0, 'f', 1).arg(r.lateNet).arg(r.lateHeadset)
            .arg(r.error.isEmpty() ? QString() : QStringLiteral(" error=") + r.error));
    // 第一階就沒有結果：多半是主機不支援（沒有「VR Network Test」）或連不上，不往下跑
    if (!r.ran && m_StateIdx == 0 && m_EyeIdx == 0) {
        finish(tr("The test stream did not run: %1").arg(r.error));
        return;
    }
    if (m_Cancel) {
        finish(tr("Cancelled."));
        return;
    }
    const bool more = r.held && m_EyeIdx + 1 < NetBench::ladderEyes().size();
    if (more) {
        ++m_EyeIdx;
        m_Phase = Phase::Settle;
        m_PhaseStartMs = nowMs() - (stateIsAdapterOnly(m_StateIdx) ? kSettleAdapterMs : kSettleHomeMs) + kBetweenStepsMs;
        emit changed();
        return;
    }
    if (m_StateIdx + 1 < kStates) {
        ++m_StateIdx;
        beginState();
        return;
    }
    finish(QString());
}

void VrNetBenchRunner::finish(const QString& failure)
{
    m_Timer.stop();
    if (m_AdapterOnly) {
        m_AdapterOnly = false;
        writeRequest(false);
    }
    m_Phase = Phase::Idle;
    if (!failure.isEmpty()) {
        log(QStringLiteral("ended without a result: %1").arg(failure));
        m_Verdict.clear();
        setStatus(failure);
        return;
    }
    const NetBench::Ladder* b2 = m_Ladders.size() >= 3 ? &m_Ladders[2] : nullptr;
    const NetBench::Decision d = NetBench::compareLadders(m_Ladders[0], m_Ladders[1], b2);
    const bool pickC = d.verdict == NetBench::Verdict::AdapterOnly;
    log(QStringLiteral("result: %1 (basis: %2, level %3) top B=%4 C=%5 B2=%6")
            .arg(pickC ? QStringLiteral("adapter only") : QStringLiteral("keep home Wi-Fi"), d.basis).arg(d.level)
            .arg(m_Ladders[0].topHeld()).arg(m_Ladders[1].topHeld()).arg(b2 != nullptr ? b2->topHeld() : -1));
    const QString date = QDate::currentDate().toString(Qt::ISODate);
    QSettings settings;
    if (locKeySafe(m_Loc)) {
        // vrnetmode.h 的「自動」讀這個（14 天後重測）
        // §REVIEW-1119：不合鍵名規則的 loc 不寫。QSettings 會把 /、\ 切成子群組，讀取端也會拒讀。
        settings.setValue(QStringLiteral("vrnetsel/") + m_Loc, QStringLiteral("%1|%2").arg(pickC ? QStringLiteral("C") : QStringLiteral("B"), date));
    }
    const int topB = (std::min)(m_Ladders[0].topHeld(), b2 != nullptr ? b2->topHeld() : m_Ladders[0].topHeld());
    const int topC = m_Ladders[1].topHeld();
    m_Verdict = pickC ? tr("Use adapter only: the headset pauses home Wi-Fi while you play VR here (smoothest: %1 per eye with adapter only, %2 with home Wi-Fi).")
                            .arg(topC).arg(topB)
                      : tr("Keep home Wi-Fi: adapter only was not clearly better here (smoothest: %1 per eye with home Wi-Fi, %2 with adapter only).")
                            .arg(topB).arg(topC);
    if (m_Ladders[1].headsetCapped() || m_Ladders[0].headsetCapped()) {
        m_Verdict += QLatin1Char(' ') + tr("The highest step was limited by the headset itself, not the network.");
    }
    settings.setValue(QStringLiteral("vrnetbench/last"),
                      QStringLiteral("%1: %2").arg(date, pickC ? tr("adapter only") : tr("keep home Wi-Fi")));
    setStatus(tr("Network test finished."));
}

void VrNetBenchRunner::writeRequest(bool adapterOnly)
{
    if (m_Dir.isEmpty() || !QDir().mkpath(m_Dir)) {
        return;
    }
    QJsonObject o;
    o.insert(QStringLiteral("mode"), adapterOnly ? QStringLiteral("adapter-only") : QStringLiteral("normal"));
    o.insert(QStringLiteral("t"), static_cast<qint64>(QDateTime::currentSecsSinceEpoch()));
    QSaveFile f(QDir(m_Dir).filePath(QStringLiteral("netmode-request.json")));
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
        f.commit();
    }
}

VrNetBenchRunner::NetStatus VrNetBenchRunner::readStatus() const
{
    NetStatus s;
    const QString path = QDir(m_Dir).filePath(QStringLiteral("netmode-status.json"));
    // §REVIEW-1119：狀態檔在使用者可寫的目錄。符號連結、裝置檔或超大檔會讓讀取堵在介面執行緒，或一次吃進整份內容。
#ifdef Q_OS_UNIX
    // §REVIEW-1215 R049：先以不跟隨連結、非阻塞方式開啟，再從同一個 fd 取 fstat；避免 QFileInfo 與 QFile 之間的 TOCTOU。
    int rflags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
    rflags |= O_NOFOLLOW;
#endif
    const int fd = ::open(QFile::encodeName(path).constData(), rflags);
    if (fd < 0) {
        return s;
    }
    struct stat stbuf;
    if (::fstat(fd, &stbuf) != 0 || !S_ISREG(stbuf.st_mode) || stbuf.st_size < 0 || stbuf.st_size > 64 * 1024) {
        ::close(fd);
        return s;
    }
    QByteArray raw;
    raw.reserve(static_cast<int>(stbuf.st_size));
    char buf[4096];
    bool ok = true;
    while (raw.size() <= 64 * 1024) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            raw.append(buf, static_cast<int>(n));
        }
        else if (n == 0) {
            break;
        }
        else if (errno != EINTR) {
            ok = false;
            break;
        }
    }
    ::close(fd);
    if (!ok || raw.size() > 64 * 1024) {
        return s;
    }
#elif defined(Q_OS_WIN)
    // §REVIEW-1215 R049：Windows 也先開啟再從同一個 handle 驗證，不跟隨符號連結／reparse point。
    HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return s;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 || info.nFileSizeHigh != 0 ||
        info.nFileSizeLow > 64u * 1024u) {
        CloseHandle(h);
        return s;
    }
    QByteArray raw;
    raw.reserve(static_cast<int>(info.nFileSizeLow));
    char buf[4096];
    bool ok = true;
    while (raw.size() <= 64 * 1024) {
        DWORD got = 0;
        if (!ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) {
            break;
        }
        raw.append(buf, static_cast<int>(got));
    }
    CloseHandle(h);
    if (!ok || raw.size() > 64 * 1024) {
        return s;
    }
#else
    const QFileInfo fi(path);
    if (!fi.isFile() || fi.isSymLink() || fi.size() < 0 || fi.size() > 64 * 1024) {
        return s;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return s;
    }
    const QByteArray raw = f.read(64 * 1024 + 1);
    if (raw.size() > 64 * 1024) {
        return s;
    }
#endif
    const QJsonObject o = QJsonDocument::fromJson(raw).object();
    const qint64 t = o.value(QStringLiteral("t")).toVariant().toLongLong();
    // §REVIEW-1119：t 若遠大於現在，直接相減可能有號溢位。未來 5 秒內仍算新鮮（同 REVIEW-1111）。
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const bool recent = t > 0 && (t >= now ? (t - now <= 5) : (now - t <= 5));
    s.fresh = recent;
    s.apStation = o.value(QStringLiteral("ap_station")).toBool();
    s.applied = o.value(QStringLiteral("applied")).toString();
    s.loc = o.value(QStringLiteral("loc")).toString();
    s.wlan0 = o.value(QStringLiteral("wlan0")).toString();
    s.err = o.value(QStringLiteral("err")).toString();
    return s;
}

// 家用 Wi-Fi 的狀態用平常串流的位址；只用轉接器時家用網段連不到，改用主機在轉接器網段上的位址
// （主機在 /serverinfo 廣告的介面裡，和頭盔某張網卡（wlan0 以外）同一個子網路的那一個）
QString VrNetBenchRunner::hostFor(bool adapterOnly) const
{
    if (m_Computer == nullptr) {
        return QString();
    }
    // §REVIEW-1111：測試要十幾分鐘，這段時間使用者可以把這台主機從清單移除（物件會被刪掉）。
    // 用之前先確認它還在清單裡——只比指標、不解參考；移除和這裡都在介面執行緒上。
    if (m_Cm == nullptr || !m_Cm->getComputers().contains(m_Computer)) {
        return QString();
    }
    QReadLocker lock(&m_Computer->lock);
    if (!adapterOnly) {
        return m_Computer->activeAddress.isNull() ? QString() : m_Computer->activeAddress.toString();
    }
    const auto ifaces = QNetworkInterface::allInterfaces();
    for (const auto& adv : m_Computer->serverAdvertisedInterfaces) {
        const QHostAddress host(adv.address);
        if (host.protocol() != QAbstractSocket::IPv4Protocol) {
            continue;
        }
        for (const QNetworkInterface& ni : ifaces) {
            if (ni.name() == QLatin1String("wlan0") || (ni.flags() & QNetworkInterface::IsLoopBack) ||
                    !(ni.flags() & QNetworkInterface::IsUp)) {
                continue;
            }
            for (const QNetworkAddressEntry& e : ni.addressEntries()) {
                if (e.ip().protocol() != QAbstractSocket::IPv4Protocol || e.prefixLength() <= 0 ||
                        !host.isInSubnet(e.ip(), e.prefixLength())) {
                    continue;
                }
                // §REVIEW-1119：位址來自遠端 /serverinfo。自己、網路位址、廣播、迴環、多播、未指定都不是主機。
                // 前綴小於 31 才把主機位元全 0／全 1 排掉；/31 的兩個位址都可用。broadcast() 有時是空的。
                const int prefix = e.prefixLength();
                const quint32 ipv4 = host.toIPv4Address();
                const quint32 hostMask = (prefix > 0 && prefix < 31) ? (0xFFFFFFFFu >> prefix) : 0u;
                const bool edgeAddr = hostMask != 0 && ((ipv4 & hostMask) == 0 || (ipv4 & hostMask) == hostMask);
                if (host.isNull() || host.isLoopback() || host.isMulticast() || edgeAddr ||
                        host == e.ip() || host == e.broadcast() || host == QHostAddress::Broadcast) {
                    continue;
                }
                return host.toString();
            }
        }
    }
    return QString();
}
