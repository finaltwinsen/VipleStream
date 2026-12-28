#include "computermanager.h"
#include "boxartmanager.h"
#include "nvhttp.h"
#include "tailscalepath.h"
#include "nvpairingmanager.h"
#include "identitymanager.h"
#include "relaylookup.h"
#include "pollgrace.h"
#include "uiactivity.h"     // §HOST-ASLEEP
#include "settings/streamingpreferences.h"

#include <Limelight.h>
#include <QtEndian>

#include <QThread>
#include <QThreadPool>
#include <QCoreApplication>
#include <QRandomGenerator>
#include <QDateTime>     // VipleStream §K.X — currentMSecsSinceEpoch for wake-cadence deadline
#include <QElapsedTimer>
#include <QHostAddress>
#include <QTcpSocket>    // §LAN-PREF：輪詢前先用短逾時的 TCP 連線探區網位址

#define SER_HOSTS "hosts"
#define SER_HOSTS_BACKUP "hostsbackup"

class PcMonitorThread : public QThread
{
    Q_OBJECT

#define TRIES_BEFORE_OFFLINING 2
#define POLLS_PER_APPLIST_FETCH 10

// VipleStream §K.X auto-wake fix — polling cadence selected per iteration
// based on online state + autoWakeOnLan toggle + recent explicit-wake.
//
// The original 3 s cadence is fine for online hosts (UI must reflect a
// state change quickly) and acceptable when autoWakeOnLan == true (user
// opted in to the implicit Wake-on-Pattern-Match behavior caused by the
// /serverinfo TCP SYN burst hitting a sleeping NIC).  When autoWakeOnLan
// is false and the host is offline, drop to 60 s — well under the SYN
// pattern threshold most NICs use to wake — so the toggle actually
// stops the unwanted wake without forfeiting recovery latency once the
// user explicitly clicks "Wake PC".
#define POLL_INTERVAL_FAST_MS  3000     // online or wake-allowed offline
#define POLL_INTERVAL_SLOW_MS  60000    // offline + autoWakeOnLan == false
#define EXPLICIT_WAKE_TTL_MS   90000    // grace period after user-initiated wake

public:
    PcMonitorThread(NvComputer* computer, StreamingPreferences* prefs, ComputerManager* manager)
        : m_Computer(computer),
          m_Prefs(prefs),
          m_Manager(manager),
          m_ExplicitWakeUntil(0)
    {
        // §REVIEW-1215 R046：name 會被 GUI 的 renameHost 在寫鎖下更換，建構時也要拿讀鎖複製
        QString name;
        {
            QReadLocker lock(&computer->lock);
            name = computer->name;
        }
        setObjectName("Polling thread for " + name);
    }

    // §VR-LAUNCHER：GUI 切換桌面／VR 模式（ComputerManager::setVrAppLists，任何執行緒）——下一輪立刻重抓
    // app 清單、而且不等平常的輪詢間隔
    void requestAppListRefresh()
    {
        m_AppListRefresh.store(true);
        QMutexLocker locker(&m_WakeMutex);
        m_WakeCondition.wakeAll();
    }

    // Called from ComputerManager::notifyExplicitWake (any thread) to
    // tell us the user just kicked off a manual wake on this host —
    // we should switch back to fast cadence for EXPLICIT_WAKE_TTL_MS so
    // they see the host come Online quickly, even if autoWakeOnLan == false.
    void notifyExplicitWake()
    {
        // 使用者明確喚醒時取消恢復寬限，並立即叫醒等待（含寬限的 1 秒重試）
        m_ResumeGraceCancelled.store(true);
        QMutexLocker locker(&m_WakeMutex);
        m_ExplicitWakeUntil = QDateTime::currentMSecsSinceEpoch() + EXPLICIT_WAKE_TTL_MS;
        m_WakeCondition.wakeAll();   // also interrupts any in-progress slow sleep
    }

    // §PERF-R3（2026-11-26）：ComputerPollingEntry::interrupt() 在 requestInterruption() 之後呼叫，
    // 叫醒正在等輪詢間隔的這條執行緒。有了它，下面的等待就不必切成 1 秒一段只為了發現 interruption。
    // 先設旗標、再在同一把鎖下 wakeAll：執行緒要嘛還沒進 wait（會看到旗標）、要嘛已在 wait（會被叫醒）。
    void wakeForInterruption()
    {
        QMutexLocker locker(&m_WakeMutex);
        m_WakeCondition.wakeAll();
    }

private:
    // §LAN-PREF（2026-11-08）：目前用的位址是 VPN（Tailscale 的 100.64.0.0/10）而 host 有廣告區網位址時，每 15 秒探一次區網：
    // 400 ms 內 TCP 連得上就用它輪詢，成功的話 activeAddress 換成區網位址（之後串流、/launch、/cancel 都走區網）。
    // 原本 activeAddress 一律排第一，從外面用 Tailscale 連過一次，回家後就一直繞 Tailscale
    // （11-08 頭盔實測：控制通道綁在家用 Wi-Fi 上的 Tailscale，家用 Wi-Fi 一暫停就斷 18 秒）。
    // 離開區網時探不到，只多一次 400 ms 的 TCP 嘗試，照原本的順序輪詢
    bool tryLanPreferred(QNetworkAccessManager* nam, bool& changed)
    {
        NvAddress active;
        QVector<NvAddress> lans;
        QString hostName;
        {
            QReadLocker lock(&m_Computer->lock);
            active = m_Computer->activeAddress;
            lans = m_Computer->lanAddresses;
            hostName = m_Computer->name;
        }
        const QHostAddress activeHost(active.address());
        // 2026-11-15：行程剛啟動時 activeAddress 還是空的，原本這裡直接放棄、第一輪照存檔的順序輪詢——在外面用過 Tailscale
        // 之後存檔的第一個位址就是 Tailscale，而命令列的 stream（頭盔 VR 介面開串流也是這一條）第一輪一成功就開始串流，
        // 等不到 15 秒後的下一次探測：在家整場走 VPN 位址（封包縮小、host 當成遠端不連頭盔熱點）。空的也先探區網
        const bool activeIsVpn = activeHost.protocol() == QAbstractSocket::IPv4Protocol &&
                                 activeHost.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10);
        if (lans.isEmpty() || !(active.isNull() || activeIsVpn)) {
            return false;
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (m_LanProbeAtMs != 0 && now - m_LanProbeAtMs < 15000) {
            return false;
        }
        m_LanProbeAtMs = now;
        for (const NvAddress& lan : lans) {
            QTcpSocket probe;
            probe.connectToHost(lan.address(), lan.port());
            const bool reachable = probe.waitForConnected(400);
            probe.abort();
            if (!reachable) {
                continue;
            }
            if (tryPollComputer(nam, lan, changed, true)) {
                qInfo() << "[VIPLE-LAN-PREF]" << hostName << "reachable on the LAN - using it instead of the VPN address";
                changed = true;
                return true;
            }
        }
        return false;
    }

    // §PERF-1113：allowCachedHttpsPort＝主機上一輪還在線上、這個位址的 HTTP 埠和目前用的位址相同時，直接帶上一輪
    // 學到的 HTTPS 埠（Sunshine 的埠都以 HTTP 埠為基準；同 Android 的 portMatchesActiveAddress）。原本一律傳 0，
    // 已配對的線上主機每 3 秒都先打一次 HTTP 只為了問 HTTPS 埠，再打 HTTPS。
    // 帶快取埠失敗時不在這裡退回重試：睡著的主機判定離線的時間與 SYN 數會翻倍。線上主機原本就有第 2 輪，
    // 那一輪傳 false 走原本的路徑，host 換了埠也在那一輪修好。
    bool tryPollComputer(QNetworkAccessManager* nam, NvAddress address, bool& changed, bool allowCachedHttpsPort)
    {
        uint16_t httpsPort = 0;
        QSslCertificate serverCert;
        QString hostName;
        QString hostUuid;
        {
            // 讀完就放：下面的 update() 要拿寫鎖（這把鎖不可重入）
            QReadLocker computerLock(&m_Computer->lock);
            serverCert = m_Computer->serverCert;
            hostName = m_Computer->name;
            hostUuid = m_Computer->uuid;
            if (allowCachedHttpsPort &&
                    m_Computer->state == NvComputer::CS_ONLINE &&
                    m_Computer->activeHttpsPort != 0 &&
                    address.port() == m_Computer->activeAddress.port()) {
                httpsPort = m_Computer->activeHttpsPort;
            }
        }

        NvHTTP http(address, httpsPort, serverCert, nam);

        QString serverInfo;
        QString plaintextUuid;  // 明文裡自稱的 uuid。沒有驗證過，只用來決定畫面上怎麼說明
        bool httpsAttempt = false;
        try {
            if (!serverCert.isNull()) {
                // §REVIEW-1119：已配對時 getServerInfo 在憑證不符（401）會退回明文，
                // 同一份 uuid 就能改位址。這裡只採用釘選憑證的 HTTPS。逾時比照 fastFail 的 2 秒。
                // 埠還沒學到時，明文只拿來讀 HttpsPort（與畫面說明用的 uniqueid）。
                if (http.httpsPort() == 0) {
                    const QString probe = http.openConnectionToString(
                        http.m_BaseUrlHttp, QStringLiteral("serverinfo"), QString(), 2000, NvHTTP::NVLL_NONE);
                    // 明文回應的大小上限在 NvHTTP::openConnection（kMaxUnverifiedResponseBytes），超過就丟例外、當成沒回應
                    NvHTTP::verifyResponseStatus(probe);
                    const uint16_t learned = NvHTTP::getXmlString(probe, QStringLiteral("HttpsPort")).toUShort();
                    http.setHttpsPort(learned == 0 ? DEFAULT_HTTPS_PORT : learned);
                    plaintextUuid = NvHTTP::getXmlString(probe, QStringLiteral("uniqueid"));
                }
                httpsAttempt = true;
                // §HOST-ASLEEP：使用者正在翻這台主機的遊戲清單或影片時告訴主機，主機才不會翻到一半閒置睡著。
                // 舊的 server 會忽略這個參數。只加在配對過的 HTTPS 這一次
                const bool userActive = UiActivity::activeFor(hostUuid);
                if (userActive != m_UserActiveSent) {
                    m_UserActiveSent = userActive;
                    qInfo().noquote() << "[VIPLE-UI-HOST] user activity hint" << (userActive ? "on" : "off") << "host=" + hostName;
                }
                serverInfo = http.openConnectionToString(
                    http.m_BaseUrlHttps, QStringLiteral("serverinfo"),
                    userActive ? QStringLiteral("vipleactive=1") : QString(), 2000, NvHTTP::NVLL_NONE);
                if (serverInfo.size() > (1 << 20)) {
                    return false;
                }
                NvHTTP::verifyResponseStatus(serverInfo);
            }
            else {
                serverInfo = http.getServerInfo(NvHTTP::NvLogLevel::NVLL_NONE, true);
            }
        } catch (const GfeHttpResponseException& e) {
            // 憑證不符或 HTTPS 回 401：明文只拿來確認 uuid，並且 PairStatus 是 0 才把配對降級。
            // 位址、埠、activeAddress 不採用明文裡的值。不是目前這台的位址就換下一個，避免別的機器把整台降級。
            if (!httpsAttempt || e.getStatusCode() != 401) {
                return false;
            }
            // §REVIEW-1119：憑證不符和伺服器真的回 401 共用狀態碼。不符代表這個位址不是釘選的那台，
            // 不能降級、也不能把 activeAddress 鎖在這裡，否則冷啟動會停在攻擊者的位址、不再試後面的位址。
            if (NvHTTP::isCertMismatch(e)) {
                // §REVIEW-1223 U1：自稱是這一台才向使用者說「身分和配對時不同」。同一個公網 IP 後面的另一台、或同一台電腦的另一套
                // 系統回應時，這台只是沒上線，維持顯示離線。帶快取埠的這一次沒有問過明文，補問一次（Android tryPollIp 同一條規則）
                if (plaintextUuid.isEmpty()) {
                    try {
                        const QString probe = http.openConnectionToString(
                            http.m_BaseUrlHttp, QStringLiteral("serverinfo"), QString(), 2000, NvHTTP::NVLL_NONE);
                        NvHTTP::verifyResponseStatus(probe);
                        plaintextUuid = NvHTTP::getXmlString(probe, QStringLiteral("uniqueid"));
                    } catch (...) {
                    }
                }
                if (hostUuid.isEmpty() || plaintextUuid != hostUuid) {
                    return false;
                }
                m_CertMismatchThisRound = true;
                if (!m_CertMismatchLogged) {
                    m_CertMismatchLogged = true;  // 每 3 秒輪詢一次，只記第一次
                    qWarning() << "[VIPLE-HTTP]" << hostName << "answered with a different certificate than the paired one -"
                               << "treated as unreachable (if the host was reinstalled, pair with it again)";
                }
                return false;
            }
            QString httpInfo;
            try {
                httpInfo = http.openConnectionToString(
                    http.m_BaseUrlHttp, QStringLiteral("serverinfo"), QString(), 2000, NvHTTP::NVLL_NONE);
                NvHTTP::verifyResponseStatus(httpInfo);
            } catch (...) {
                return false;
            }
            NvComputer httpState(http, httpInfo);
            // §REVIEW-1215 R046：uuid 同為隱式共享欄位，先在讀鎖下與上面一起快照
            if (hostUuid != httpState.uuid || httpState.pairState != NvComputer::PS_NOT_PAIRED) {
                return false;
            }
            QString learnedVersion = httpState.appVersion;
            if (learnedVersion.size() > 32) {
                learnedVersion.truncate(32);
            }
            const uint16_t learnedHttpsPort = httpState.activeHttpsPort;
            QWriteLocker computerLock(&m_Computer->lock);
            if (!m_Computer->activeAddress.isNull() && m_Computer->activeAddress != address) {
                return false;
            }
            if (m_Computer->activeAddress.isNull()) {
                m_Computer->activeAddress = address;
                changed = true;
            }
            if (m_Computer->pairState != NvComputer::PS_NOT_PAIRED) {
                m_Computer->pairState = NvComputer::PS_NOT_PAIRED;
                changed = true;
            }
            // §REVIEW-1119：這條降級原本不補 appversion。冷啟動重配對會因 parseQuad 是空的一直失敗。
            if (m_Computer->appVersion.isEmpty() && !learnedVersion.isEmpty()) {
                m_Computer->appVersion = learnedVersion;
                changed = true;
            }
            if (m_Computer->activeHttpsPort == 0 && learnedHttpsPort != 0) {
                m_Computer->activeHttpsPort = learnedHttpsPort;
                changed = true;
            }
            // §HOST-OUTDATED：版號只用來顯示，跟著這份更新。主機更新過、又清掉這台的配對時，留著舊版號會一直標成「比 app 舊」
            if (httpState.vipleStreamVersion.size() <= 32 &&
                    (m_Computer->isVipleStreamPeer != httpState.isVipleStreamPeer ||
                     m_Computer->vipleStreamVersion != httpState.vipleStreamVersion)) {
                m_Computer->isVipleStreamPeer = httpState.isVipleStreamPeer;
                m_Computer->vipleStreamVersion = httpState.vipleStreamVersion;
                changed = true;
            }
            if (m_Computer->state != NvComputer::CS_ONLINE) {
                m_Computer->state = NvComputer::CS_ONLINE;
                changed = true;
            }
            return true;
        } catch (...) {
            return false;
        }

        NvComputer newState(http, serverInfo);

        // Ensure the machine that responded is the one we intended to contact
        if (hostUuid != newState.uuid) {
            qInfo() << "Found unexpected PC" << newState.name << "looking for" << hostName;
            return false;
        }

        changed = m_Computer->update(newState);
        return true;
    }

    bool updateAppList(QNetworkAccessManager* nam, bool& changed)
    {
        // §REVIEW-1215 R046：NvHTTP(NvComputer*) 會直接複製 activeAddress／serverCert；與輪詢寫入、配對同時發生是資料競爭
        NvAddress address;
        uint16_t httpsPort = 0;
        QSslCertificate serverCert;
        {
            QReadLocker computerLock(&m_Computer->lock);
            address = m_Computer->activeAddress;
            httpsPort = m_Computer->activeHttpsPort;
            serverCert = m_Computer->serverCert;
        }
        if (address.isNull()) {
            return false;
        }
        NvHTTP http(address, httpsPort, serverCert, nam);

        QVector<NvApp> appList;

        // §VR-LAUNCHER：抓的途中 GUI 切換了模式（世代號變了）就丟掉這次結果，下一輪重抓
        const uint32_t generation = m_Manager->appListGeneration();
        try {
            // VipleStream 2.0 §VR M1b V5（S3-06 的 client 部分）：CLI 帶 --display-target pcvr（行程啟動時就定）
            // 或 GUI 在 VR 模式（§VR-LAUNCHER）而且 host 宣告 PCVR bit 時改打 /applist?vr=1，才找得到「SteamVR Home」
            // （vanilla／舊 server 不會宣告這個 bit，不會收到 vr=1）
            auto prefs = StreamingPreferences::get(nullptr);
            const bool vrMode = m_Manager->vrAppLists() ||
                                (prefs && prefs->displayTarget == StreamingPreferences::DT_PCVR);
            bool vrList;
            {
                QReadLocker computerLock(&m_Computer->lock);
                vrList = vrMode && (m_Computer->vipleStreamVr & VIPLE_VR_SERVER_CAP_PCVR);
            }
            appList = http.getAppList(vrList);
            if (appList.isEmpty()) {
                return false;
            }
        } catch (...) {
            return false;
        }
        if (m_Manager->appListGeneration() != generation) {
            m_AppListRefresh.store(true);
            return false;
        }

        QWriteLocker lock(&m_Computer->lock);
        changed = m_Computer->updateAppList(appList);
        return true;
    }

    void run() override
    {
        // Reduce the power and performance impact of our
        // computer status polling while it's running.
        setPriority(QThread::LowPriority);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
        setServiceLevel(QThread::QualityOfService::Eco);
#endif

        // Share the QNetworkAccessManager to conserve resources when polling.
        // Each instance creates a worker thread, so sharing them ensures that
        // we are not spamming a new thread for every single polling attempt.
        //
        // Since QThread inherit the priority of the current thread, this also
        // ensures that the NAM's worker thread will inherit our lower priority.
        QNetworkAccessManager nam;

        // Always fetch the applist the first time
        int pollsSinceLastAppListFetch = POLLS_PER_APPLIST_FETCH;
        QElapsedTimer threadTimer;
        threadTimer.start();
        bool startedOnline = false;
        {
            QReadLocker lock(&m_Computer->lock);
            startedOnline = (m_Computer->state == NvComputer::CS_ONLINE);
        }
        bool everSucceeded = false;
        int resumeGraceFailures = 0;
        while (!isInterruptionRequested()) {
            bool stateChanged = false;
            bool online = false;
            bool relayOnly = false;  // true if only reachable via relay (no TCP)
            // §REVIEW-1215 R046：name／uuid／state 等欄位由其他執行緒在電腦寫鎖下更換，這一輪先快照再使用
            QString hostName;
            QString hostUuid;
            NvComputer::ComputerState pollState;
            {
                QReadLocker lock(&m_Computer->lock);
                hostName = m_Computer->name;
                hostUuid = m_Computer->uuid;
                pollState = m_Computer->state;
            }
            bool wasOnline = pollState == NvComputer::CS_ONLINE;
            m_CertMismatchThisRound = false;
            online = tryLanPreferred(&nam, stateChanged);
            for (int i = 0; i < (wasOnline ? TRIES_BEFORE_OFFLINING : 1) && !online; i++) {
                for (auto& address : m_Computer->uniqueAddresses()) {
                    if (isInterruptionRequested()) {
                        return;
                    }

                    // §PERF-1113：只有第 1 輪帶快取的 HTTPS 埠；第 2 輪照原本先問 HTTP
                    if (tryPollComputer(&nam, address, stateChanged, i == 0)) {
                        if (!wasOnline) {
                            QString activeText;
                            {
                                QReadLocker lock(&m_Computer->lock);
                                activeText = m_Computer->activeAddress.toString();
                            }
                            qInfo() << hostName << "is now online at" << activeText;
                        }
                        online = true;
                        break;
                    }
                }
            }

            // VipleStream: If all direct addresses failed, try relay lookup
            if (!online) {
                // §REVIEW-1215 R046：不修——relayUrl／relayPsk（以及 autoWakeOnLan／detectNetworkBlocking）是
                // StreamingPreferences 的無鎖 Q_PROPERTY MEMBER，GUI 可同時改值。正確修法要在
                // streamingpreferences.h 加鎖與 snapshot getter；該檔不在這一批可改的範圍
                auto prefs = StreamingPreferences::get(nullptr);
                if (prefs && !prefs->relayUrl.isEmpty() && !hostUuid.isEmpty()) {
                    // §REVIEW-1127 qt_ui #4：relay lookup 的結果快取（成功 30 秒、失敗 15 秒）。原本每一輪（上線或開了 autoWake 時
                    // 每 3 秒）都開一條 relay TLS＋WS 連線。relay 設定改了、或使用者明確喚醒時重新查
                    const qint64 relayNowMs = QDateTime::currentMSecsSinceEpoch();
                    const QString relayKey = prefs->relayUrl + QLatin1Char('|') + prefs->relayPsk;
                    const bool relayCacheValid = m_RelayLookupAtMs != 0 && m_RelayLookupKey == relayKey &&
                            relayNowMs - m_RelayLookupAtMs < (m_RelayLookupCache.success ? kRelayLookupCacheOkMs
                                                                                          : kRelayLookupCacheFailMs);
                    RelayLookup::Result result;
                    if (relayCacheValid) {
                        result = m_RelayLookupCache;
                    }
                    else {
                        result = RelayLookup::lookup(prefs->relayUrl, prefs->relayPsk, hostUuid, 5000);
                        m_RelayLookupCache = result;
                        m_RelayLookupAtMs = relayNowMs;
                        m_RelayLookupKey = relayKey;
                        m_RelayProxyOkAtMs = 0;  // 位址可能變了，下一次 proxy 照常打
                    }
                    if (result.success) {
                        NvAddress relayAddr;
                        QString stunNatToStore;
                        uint16_t stunPunchToStore = 0;
                        NvAddress stunBefore;
                        QString natBefore;
                        uint16_t punchBefore = 0;
                        // §REVIEW-1119：relay 的 stun_ip 沒驗過。不是單播字面值（迴環、鏈路本地、多播、未指定、0.0.0.0/8）就當成沒有 STUN。
                        // IPv4-mapped 要看 ok：0.0.0.0 和「不是 IPv4」都回 0。
                        QString stunIp = result.stunIp;
                        if (!stunIp.isEmpty()) {
                            QHostAddress stunHost;
                            bool stunOk = stunIp.size() <= 64 && stunHost.setAddress(stunIp);
                            if (stunOk && !stunHost.scopeId().isEmpty()) {
                                stunOk = false;
                            }
                            if (stunOk && stunHost.protocol() == QAbstractSocket::IPv6Protocol) {
                                bool isV4 = false;
                                const quint32 v4 = stunHost.toIPv4Address(&isV4);
                                if (isV4) {
                                    stunHost = QHostAddress(v4);
                                }
                            }
                            if (!stunOk || stunHost.isLoopback() || stunHost.isLinkLocal() || stunHost.isMulticast() ||
                                    stunHost == QHostAddress::Any || stunHost == QHostAddress::AnyIPv4 ||
                                    stunHost == QHostAddress::AnyIPv6 || stunHost == QHostAddress::Broadcast ||
                                    (stunHost.protocol() == QAbstractSocket::IPv4Protocol &&
                                     stunHost.isInSubnet(QHostAddress(QStringLiteral("0.0.0.0")), 8))) {
                                stunIp.clear();
                            }
                        }
                        // §REVIEW-1111：這幾個欄位（QString／NvAddress，隱式共享）同時被效能浮層、開串流的執行緒、
                        // 存檔執行緒讀；原本在這裡沒拿鎖就賦值，讀的人可能拿到正在被釋放的字串。
                        if (!stunIp.isEmpty()) {
                            QReadLocker computerLock(&m_Computer->lock);
                            // §REVIEW-1111：HTTP 埠原本寫死 47989；主機用別的對外埠（手動位址、<ExternalPort>）時對不到。
                            uint16_t httpPort = m_Computer->externalPort ? m_Computer->externalPort : m_Computer->activeAddress.port();
                            if (httpPort == 0) {
                                httpPort = 47989;
                            }
                            relayAddr = NvAddress(stunIp, httpPort);
                            // §REVIEW-1119：釘選憑證還沒對上就寫進主機的話，輪詢失敗也會留在設定裡。先抄舊值，成功才補。
                            stunBefore = m_Computer->stunAddress;
                            natBefore = m_Computer->stunNatType;
                            punchBefore = m_Computer->stunPunchPort;
                            if (result.natType == QLatin1String("punchable") ||
                                    result.natType == QLatin1String("symmetric")) {
                                stunNatToStore = result.natType;
                            }
                            stunPunchToStore = result.stunPort;
                        } else {
                            // No STUN endpoint — use a placeholder address.
                            // All communication will go through relay proxy/tunnel.
                            QReadLocker computerLock(&m_Computer->lock);
                            relayAddr = m_Computer->activeAddress;
                            // §REVIEW-1119：冷啟動 activeAddress 是空的。空位址拿去建 NvHTTP 會在 setAddress 斷言。
                            if (relayAddr.isNull()) {
                                const NvAddress* candidates[] = {
                                    &m_Computer->localAddress, &m_Computer->remoteAddress, &m_Computer->manualAddress,
                                    &m_Computer->ipv6Address, &m_Computer->vpnAddress, &m_Computer->stunAddress
                                };
                                for (const NvAddress* candidate : candidates) {
                                    if (!candidate->isNull()) {
                                        relayAddr = *candidate;
                                        break;
                                    }
                                }
                            }
                            qInfo() << "[VIPLE-NAT]" << hostName
                                    << "online via relay (no STUN, relay-only mode)";
                        }

                        // First try direct poll (works if UPnP mapped the HTTP port)
                        // §PERF-1113：這裡不帶快取的 HTTPS 埠——失敗就直接改走 relay proxy，沒有第 2 輪可以修正
                        if (!stunIp.isEmpty() &&
                            tryPollComputer(&nam, relayAddr, stateChanged, false)) {
                            {
                                QWriteLocker computerLock(&m_Computer->lock);
                                // §REVIEW-1119：serverinfo 若已寫入不同的值，那份過了釘選憑證，不要用 relay 蓋掉。
                                if (m_Computer->stunAddress == stunBefore) {
                                    m_Computer->stunAddress = relayAddr;
                                }
                                if (m_Computer->stunNatType == natBefore && !stunNatToStore.isEmpty()) {
                                    m_Computer->stunNatType = stunNatToStore;
                                }
                                if (m_Computer->stunPunchPort == punchBefore && stunPunchToStore != 0) {
                                    m_Computer->stunPunchPort = stunPunchToStore;
                                }
                            }
                            qInfo() << "[VIPLE-NAT]" << hostName
                                    << "is now ONLINE via relay (direct poll)!";
                            online = true;
                        } else if (m_RelayProxyOkAtMs != 0 && relayNowMs - m_RelayProxyOkAtMs < kRelayProxyIntervalMs &&
                                   wasOnline && relayOnlyNow()) {
                            // §REVIEW-1127 qt_ui #4：只能走 relay 時，/serverinfo proxy 改成 kRelayProxyIntervalMs 一次（原本每 3 秒一條
                            // TLS＋WS、host 也每 3 秒被打一次）；中間的輪次沿用上一次的狀態。主機離線最多晚這麼久才發現
                            online = true;
                            relayOnly = true;
                        } else {
                            // TCP unreachable or no STUN — try polling via relay HTTP proxy
                            qInfo() << "[VIPLE-NAT] Using relay HTTP proxy for" << hostName;
                            // Use the same hardcoded uniqueid that NvHTTP uses (see nvhttp.cpp line 480)
                            QString serverInfoPath = QString("/serverinfo?uniqueid=0123456789ABCDEF");
                            QString proxyResp = RelayLookup::httpProxy(
                                prefs->relayUrl, prefs->relayPsk,
                                hostUuid, serverInfoPath, 8000);

                            if (!proxyResp.isEmpty()) {
                                // Parse the proxied serverInfo XML, but preserve cached pair state
                                // (relay proxy can't present the Moonlight client's TLS certificate,
                                //  so PairStatus from proxy is always 0 — use the cached value instead)
                                // §REVIEW-1104：複製、update、還原必須在電腦寫鎖內完成，否則 appList／憑證會和讀端交錯
                                NvComputer::PairState cachedPairState = NvComputer::PS_UNKNOWN;
                                QVector<NvApp> cachedAppList;
                                QSslCertificate cachedServerCert;
                                {
                                    QReadLocker computerLock(&m_Computer->lock);
                                    cachedPairState = m_Computer->pairState;
                                    cachedAppList = m_Computer->appList;
                                    cachedServerCert = m_Computer->serverCert;
                                }

                                if (relayAddr.isNull()) {
                                    // §REVIEW-1119：仍然沒有位址就不要建 NvHTTP（Debug 會斷言）。這一輪當沒查到。
                                    qWarning() << "[VIPLE-NAT] Relay HTTP proxy skipped for" << hostName
                                               << "(no address)";
                                } else try {
                                    NvHTTP http(relayAddr, 0, cachedServerCert, &nam);
                                    NvComputer newState(http, proxyResp);

                                    QWriteLocker computerLock(&m_Computer->lock);
                                    cachedPairState = m_Computer->pairState;
                                    cachedAppList = m_Computer->appList;
                                    cachedServerCert = m_Computer->serverCert;
                                    if (m_Computer->uuid == newState.uuid) {
                                        // §REVIEW-1213 M4：relay 轉來的 serverinfo 沒有經過配對憑證驗證（relay 或路徑上的人可以改）。
                                        // 只採用狀態類欄位（上線、執行中的遊戲、能力）；位址、MAC、STUN、連接埠、名稱這些會被存檔、
                                        // 之後直接拿去連線的欄位一律沿用原本的值（同 §REVIEW-1119：明文結果不能蓋掉已配對主機）
                                        const QString keepName = m_Computer->name;
                                        const QByteArray keepMac = m_Computer->macAddress;
                                        const NvAddress keepLocal = m_Computer->localAddress;
                                        const NvAddress keepRemote = m_Computer->remoteAddress;
                                        const NvAddress keepIpv6 = m_Computer->ipv6Address;
                                        const NvAddress keepManual = m_Computer->manualAddress;
                                        const NvAddress keepVpn = m_Computer->vpnAddress;
                                        const auto keepLan = m_Computer->lanAddresses;
                                        const NvAddress keepStun = m_Computer->stunAddress;
                                        const auto keepStunNat = m_Computer->stunNatType;
                                        const auto keepPunch = m_Computer->stunPunchPort;
                                        const auto keepHttps = m_Computer->activeHttpsPort;
                                        const auto keepExternal = m_Computer->externalPort;
                                        {
                                            QReadLocker newStateLock(&newState.lock);
                                            stateChanged = m_Computer->updateUnlocked(newState);
                                        }
                                        m_Computer->name = keepName;
                                        m_Computer->macAddress = keepMac;
                                        m_Computer->localAddress = keepLocal;
                                        m_Computer->remoteAddress = keepRemote;
                                        m_Computer->ipv6Address = keepIpv6;
                                        m_Computer->manualAddress = keepManual;
                                        m_Computer->vpnAddress = keepVpn;
                                        m_Computer->lanAddresses = keepLan;
                                        m_Computer->stunAddress = keepStun;
                                        m_Computer->stunNatType = keepStunNat;
                                        m_Computer->stunPunchPort = keepPunch;
                                        m_Computer->activeHttpsPort = keepHttps;
                                        m_Computer->externalPort = keepExternal;

                                        // Restore cached pair state, cert, and app list
                                        // Relay proxy can't verify pairing (no client TLS cert),
                                        // so trust the cached state. If we have cached apps,
                                        // the device was paired at some point — force PAIRED.
                                        // §REVIEW-1223 U1：釘選憑證被清掉（重新配對）之後清單還在，不可以因此又算成已配對
                                        m_Computer->serverCert = cachedServerCert;
                                        if (!cachedAppList.isEmpty()) {
                                            m_Computer->pairState = cachedServerCert.isNull() ? NvComputer::PS_NOT_PAIRED
                                                                                             : NvComputer::PS_PAIRED;
                                            m_Computer->appList = cachedAppList;
                                        } else {
                                            m_Computer->pairState = cachedPairState;
                                        }

                                        m_Computer->activeAddress = relayAddr;
                                        qInfo() << "[VIPLE-NAT]" << m_Computer->name
                                                << "ONLINE via relay (pairState:"
                                                << (m_Computer->pairState == NvComputer::PS_PAIRED ? "PAIRED" : "NOT_PAIRED")
                                                << ", apps:" << m_Computer->appList.size() << ")";
                                        online = true;
                                        relayOnly = true;
                                        m_RelayProxyOkAtMs = relayNowMs;  // §REVIEW-1127 qt_ui #4
                                    }
                                } catch (...) {
                                    // §REVIEW-1111（第二輪）：relay 回的內容解析不了＝沒有拿到任何 serverinfo。
                                    // 原本在這裡把主機標成「上線、已配對、走 relay」；現在當成這一輪沒查到。
                                    qWarning() << "[VIPLE-NAT] Relay HTTP proxy returned an unusable serverinfo for" << hostName;
                                }
                            } else {
                                qWarning() << "[VIPLE-NAT] Relay HTTP proxy failed for" << hostName;
                            }
                        }
                    }
                }
            }

            // Check if we failed after all retry attempts
            // §REVIEW-1111：寫入要拿寫鎖——別的執行緒是拿著讀鎖在讀 state／onlineViaRelay 的
            // （原本的註解說「這條是唯一寫入的執行緒所以不用鎖」，那只保證了寫與寫不衝突）。
            // §REVIEW-1215 SV-R046：不修——輪詢途中被中斷的執行緒仍會寫入這一輪的結果，可能蓋掉新執行緒較新的狀態。
            // 跳過寫入會留下 state 與 onlineViaRelay 不一致的半套狀態；要修得讓新舊輪詢帶世代編號，沒有實測不動。
            bool graceKeptOnline = false;
            {
                QWriteLocker computerLock(&m_Computer->lock);
                if (online) {
                    everSucceeded = true;
                }
                else if (m_Computer->state == NvComputer::CS_ONLINE && !m_ResumeGraceCancelled.load()) {
                    const int nextFail = resumeGraceFailures + 1;
                    const qint64 elapsedMs = threadTimer.elapsed();
                    if (pollgrace::shouldKeepOnline(!everSucceeded, nextFail, elapsedMs, startedOnline)) {
                        resumeGraceFailures = nextFail;
                        graceKeptOnline = true;
                    }
                }
                else if (m_Computer->state != NvComputer::CS_ONLINE) {
                    // 已被外部路徑（例如 checkHostResponding → markHostUnreachable）標為離線，不再寬限
                    startedOnline = false;
                }

                // 這一輪途中使用者選了「重新配對」（釘選憑證被清掉）：這一輪比的是舊憑證，結果作廢，維持「未知」等下一輪
                const bool pinForgotten = m_CertMismatchThisRound && m_Computer->serverCert.isNull();
                if (!online && !graceKeptOnline && !pinForgotten && m_Computer->state != NvComputer::CS_OFFLINE) {
                    qInfo() << hostName << "is now offline";
                    m_Computer->state = NvComputer::CS_OFFLINE;
                    stateChanged = true;
                }

                // VipleStream: expose relay-only reachability to the session layer
                // so /launch (and /quit) can skip direct HTTPS and go straight to
                // relay proxy instead of waiting for the direct request to time out.
                if (!graceKeptOnline && m_Computer->onlineViaRelay != relayOnly) {
                    m_Computer->onlineViaRelay = relayOnly;
                    stateChanged = true;
                }

                // §REVIEW-1223 U1：憑證不符時照樣當成離線，但要讓介面說得出原因，不然主機重裝後使用者只看到「離線」
                const bool certMismatch = !online && m_CertMismatchThisRound && !pinForgotten;
                if (!graceKeptOnline && m_Computer->certMismatch != certMismatch) {
                    m_Computer->certMismatch = certMismatch;
                    stateChanged = true;
                }
            }
            if (graceKeptOnline) {
                qInfo().noquote() << QStringLiteral("[VIPLE-POLL] %1 did not answer right after polling resumed (%2/%3) - keeping it online for now")
                                         .arg(hostName)
                                         .arg(resumeGraceFailures)
                                         .arg(pollgrace::kMaxFailures);
                stateChanged = false;
                // 寬限提早重試時不要沿用 1 秒前的 relay 失敗快取
                m_RelayLookupAtMs = 0;
            }

            // Grab the applist if it's empty or it's been long enough that we need to refresh
            // Skip if relay-only (TCP HTTP unreachable — can't fetch app list)
            if (!graceKeptOnline) {
                pollsSinceLastAppListFetch++;
            }
            if (m_AppListRefresh.exchange(false)) {
                pollsSinceLastAppListFetch = POLLS_PER_APPLIST_FETCH;  // §VR-LAUNCHER：模式切換，立刻重抓
            }
            bool shouldFetchAppList = false;
            {
                QReadLocker lock(&m_Computer->lock);
                shouldFetchAppList = m_Computer->state == NvComputer::CS_ONLINE &&
                        m_Computer->pairState == NvComputer::PS_PAIRED &&
                        (m_Computer->appList.isEmpty() || pollsSinceLastAppListFetch >= POLLS_PER_APPLIST_FETCH);
            }
            if (!graceKeptOnline && !relayOnly && shouldFetchAppList) {
                // Notify prior to the app list poll since it may take a while, and we don't
                // want to delay onlining of a machine, especially if we already have a cached list.
                if (stateChanged) {
                    emit computerStateChanged(m_Computer);
                    stateChanged = false;
                }

                if (updateAppList(&nam, stateChanged)) {
                    pollsSinceLastAppListFetch = 0;
                }
            }

            if (stateChanged) {
                // Tell anyone listening that we've changed state
                emit computerStateChanged(m_Computer);
            }

            // VipleStream §K.X — pick this iteration's poll interval.
            // Read prefs every iteration so flipping the autoWakeOnLan
            // toggle while we're sleeping takes effect on the next loop
            // (cap = current interval).  We also short-circuit to fast
            // cadence inside the explicit-wake TTL so the right-click
            // "Wake PC" path produces a visible online-state transition
            // within seconds rather than up to a minute.
            qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            NvComputer::ComputerState wakeState;
            {
                QReadLocker lock(&m_Computer->lock);
                wakeState = m_Computer->state;
            }
            bool isOffline = (wakeState != NvComputer::CS_ONLINE);
            bool autoWake = (m_Prefs && m_Prefs->autoWakeOnLan);

            // §AUTO-WAKE（2026-12-21 使用者回報）：開了自動喚醒，主機清單上的主機離線卻沒有被喚醒，要點一下才送
            // 喚醒封包。原因是這個開關原本只在「關→開」的那一刻批次送一次；平常只靠輪詢的 TCP SYN 碰運氣
            // （網卡要開 pattern match 才會被叫醒）。改成：每次開始輪詢（進主機清單、結束串流回來、程式啟動）後，
            // 第一次確認這台離線就送一次喚醒封包。同一輪只送一次——主機自己閒置睡著時不會被停在清單頁的 client 反覆叫醒。
            if (autoWake && !m_AutoWakeSent && wakeState == NvComputer::CS_OFFLINE) {
                m_AutoWakeSent = true;
                bool hasMac;
                {
                    QReadLocker lock(&m_Computer->lock);
                    hasMac = !m_Computer->macAddress.isEmpty();
                }
                if (hasMac) {
                    const bool sent = m_Computer->wake();
                    qInfo() << "[VIPLE-AUTO-WAKE] host offline on first poll - wake packet" << (sent ? "sent" : "failed");
                    QMutexLocker locker(&m_WakeMutex);
                    m_ExplicitWakeUntil = QDateTime::currentMSecsSinceEpoch() + EXPLICIT_WAKE_TTL_MS;
                } else {
                    qInfo() << "[VIPLE-AUTO-WAKE] host offline on first poll - no MAC address known, cannot wake";
                }
            }

            // QWaitCondition replaces the previous 30×100 ms busy-poll
            // (FIXME-noted in the original code).  We wake on either
            // notifyExplicitWake() (explicit user "Wake PC") or — via
            // wakeForInterruption()（§PERF-R3，原本靠 1 秒一段的逾時）— on
            // requestInterruption() at shutdown.  QThread::requestInterruption is non-virtual so
            // we can't override it from ComputerPollingEntry's QThread*
            // pointer; chunking caps shutdown latency at ~1 s while
            // still letting a 60 s sleep be one ~no-op cv wait the rest
            // of the time (no busy-poll cycles spent).
            {
                QMutexLocker locker(&m_WakeMutex);
                // §REVIEW-1215 R046：sleepMs 與等待必須在同一把 m_WakeMutex 下計算／進入，
                // 否則 notifyExplicitWake() 落在檢查與 wait 之間時 wakeAll 沒有等待者，會睡滿 60 秒
                const bool explicitWakeActive = (m_ExplicitWakeUntil > nowMs);
                unsigned long sleepMs = graceKeptOnline ? pollgrace::kRetryIntervalMs : POLL_INTERVAL_FAST_MS;
                if (!graceKeptOnline && isOffline && !autoWake && !explicitWakeActive) {
                    sleepMs = POLL_INTERVAL_SLOW_MS;
                }
                qint64 deadlineMs = QDateTime::currentMSecsSinceEpoch() + (qint64)sleepMs;
                bool wokenByCv = false;
                // §VR-LAUNCHER：抓清單途中已收到重抓要求（喚醒發生在這次等待之前）就不睡
                while (!isInterruptionRequested() && !wokenByCv && !m_AppListRefresh.load()) {
                    qint64 nowChunk = QDateTime::currentMSecsSinceEpoch();
                    if (nowChunk >= deadlineMs) {
                        break;
                    }
                    unsigned long remaining = (unsigned long)(deadlineMs - nowChunk);
                    // §PERF-R3（2026-11-26）：原本切成 1 秒一段，只為了每秒看一次 isInterruptionRequested()；
                    // 離線 60 秒間隔時每台主機每分鐘白醒 59 次。現在 interrupt() 會透過 wakeForInterruption()
                    // 叫醒，直接睡到期限（迴圈保留，處理 spurious wakeup 與三個結束條件）。
                    unsigned long chunkMs = remaining;
                    // wait() returns true iff signaled before timeout.
                    if (m_WakeCondition.wait(&m_WakeMutex, chunkMs)) {
                        wokenByCv = true;
                    }
                }
                if (wokenByCv) {
                    // §REVIEW-1127 qt_ui #4：明確喚醒（或其他要求立刻重輪詢）時不用 relay 的快取，馬上重查
                    m_RelayLookupAtMs = 0;
                    m_RelayProxyOkAtMs = 0;
                }
            }
        }
    }

signals:
   void computerStateChanged(NvComputer* computer);

private:
    NvComputer* m_Computer;
    StreamingPreferences* m_Prefs;       // VipleStream §K.X — for autoWakeOnLan gating
    ComputerManager* m_Manager;          // §VR-LAUNCHER：app 清單模式與世代號
    std::atomic<bool> m_AppListRefresh {false};
    std::atomic<bool> m_ResumeGraceCancelled {false};
    bool m_CertMismatchLogged = false;   // 憑證和釘選的不同只記一次（只在輪詢執行緒存取）
    bool m_CertMismatchThisRound = false;  // 這一輪有位址用別的憑證回應（只在輪詢執行緒存取）
    bool m_UserActiveSent = false;       // §HOST-ASLEEP：上一次輪詢有沒有帶 vipleactive=1（只給 log；只在輪詢執行緒存取）
    qint64 m_LanProbeAtMs = 0;           // §LAN-PREF：上次探區網位址的時間（只在輪詢執行緒存取）
    // §REVIEW-1127 qt_ui #4：relay lookup 的快取與 relay-only 時 /serverinfo proxy 的間隔（只在輪詢執行緒存取）
    static constexpr qint64 kRelayLookupCacheOkMs = 30000;
    static constexpr qint64 kRelayLookupCacheFailMs = 15000;
    static constexpr qint64 kRelayProxyIntervalMs = 12000;
    qint64 m_RelayLookupAtMs = 0;        // 0＝沒有快取
    QString m_RelayLookupKey;            // relayUrl＋PSK；設定改了快取就作廢
    RelayLookup::Result m_RelayLookupCache;
    qint64 m_RelayProxyOkAtMs = 0;       // 上次 proxy /serverinfo 成功的時刻（0＝沒有／要重打）
    bool relayOnlyNow()
    {
        QReadLocker computerLock(&m_Computer->lock);
        return m_Computer->state == NvComputer::CS_ONLINE && m_Computer->onlineViaRelay;
    }
    qint64 m_ExplicitWakeUntil;          // wallclock ms; protected by m_WakeMutex
    bool m_AutoWakeSent = false;         // §AUTO-WAKE：這一輪輪詢已經自動送過喚醒封包（只在輪詢執行緒讀寫）
    QMutex m_WakeMutex;
    QWaitCondition m_WakeCondition;
};

// §PERF-R3（2026-11-26）：見 computermanager.h 的宣告
void computerPollingWakeThread(QThread* thread)
{
    PcMonitorThread* monitor = qobject_cast<PcMonitorThread*>(thread);
    if (monitor != nullptr) {
        monitor->wakeForInterruption();
    }
}

ComputerManager::ComputerManager(StreamingPreferences* prefs)
    : m_Prefs(prefs),
      m_PollingRef(0),
      m_MdnsBrowser(nullptr),
      m_CompatFetcher(nullptr),
      m_NeedsDelayedFlush(false)
{
    QSettings settings;

    // If there's a hosts backup copy, we must have failed to commit
    // a previous update before exiting. Restore the backup now.
    int hosts = settings.beginReadArray(SER_HOSTS_BACKUP);
    if (hosts == 0) {
        // If there's no host backup, read from the primary location.
        settings.endArray();
        hosts = settings.beginReadArray(SER_HOSTS);
    }

    // Inflate our hosts from QSettings
    for (int i = 0; i < hosts; i++) {
        settings.setArrayIndex(i);
        NvComputer* computer = new NvComputer(settings);
        m_KnownHosts[computer->uuid] = computer;
        m_LastSerializedHosts[computer->uuid] = *computer;
    }
    settings.endArray();

    // Fetch latest compatibility data asynchronously
    m_CompatFetcher.start();

    // Start the delayed flush thread to handle saveHosts() calls
    m_DelayedFlushThread = new DelayedFlushThread(this);
    m_DelayedFlushThread->start();

    // To quit in a timely manner, we must block additional requests
    // after we receive the aboutToQuit() signal. This is necessary
    // because NvHTTP uses aboutToQuit() to abort requests in progress
    // while quitting, however this is a one time signal - additional
    // requests would not be aborted and block termination.
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &ComputerManager::handleAboutToQuit);
}

ComputerManager::~ComputerManager()
{
    // §CM-TASK-GATE：先關門，執行緒池上還在跑的工作（PendingAddTask 等）之後就碰不到這個物件與主機物件。這裡只等已經在門裡的
    // 那幾行（它們不連網路），不等工作做完；配對可能在等 PIN、STUN 要好幾秒，那些都在門外。
    // 一定要排第一：門裡的工作會用到下面要拆的東西（m_Lock、延遲存檔的執行緒）。（原 §REVIEW-1215 R046 的不修項目）
    m_TaskGate->close();

    // Stop the delayed flush thread before acquiring the lock in write mode
    // to avoid deadlocking with a flush that needs the lock in read mode.
    {
        // Wake the delayed flush thread under its mutex so an interruption can't be lost
        // §REVIEW-1215 R046：原本鎖外 wakeOne 若落在執行緒檢查與 wait 之間，喚醒會遺失而卡死解構
        {
            QMutexLocker flushLock(&m_DelayedFlushMutex);
            m_DelayedFlushThread->requestInterruption();
            m_DelayedFlushCondition.wakeOne();
        }

        // Wait for it to terminate (and finish any pending flush)
        m_DelayedFlushThread->wait();
        delete m_DelayedFlushThread;

        // Delayed flushes should have completed by now
        Q_ASSERT(!m_NeedsDelayedFlush);
    }

    QWriteLocker lock(&m_Lock);

    // Delete machines that haven't been resolved yet
    while (!m_PendingResolution.isEmpty()) {
        MdnsPendingComputer* computer = m_PendingResolution.first();
        delete computer;
        m_PendingResolution.removeFirst();
    }

    // Delete the browser to stop discovery
    delete m_MdnsBrowser;
    m_MdnsBrowser = nullptr;

    // Interrupt polling
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }

    // Delete all polling entries (and associated threads)
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        delete entry;
    }
    // §CM-TASK-GATE：剛刪除的主機，收尾的工作還沒輪到就關門了。它的輪詢執行緒還握著下面要釋放的 NvComputer
    for (ComputerPollingEntry* entry : std::as_const(m_DeletedPollEntries)) {
        delete entry;
    }
    m_DeletedPollEntries.clear();

    // Destroy all NvComputer objects now that polling is halted
    for (NvComputer* computer : std::as_const(m_KnownHosts)) {
        delete computer;
    }

    // §REVIEW-1213 H8：使用者刪掉的主機延到這裡才釋放
    for (NvComputer* computer : std::as_const(m_DeletedHosts)) {
        delete computer;
    }
    m_DeletedHosts.clear();
}

void DelayedFlushThread::run() {
    for (;;) {
        // Wait for a delayed flush request or an interruption
        {
            QMutexLocker locker(&m_ComputerManager->m_DelayedFlushMutex);

            while (!QThread::currentThread()->isInterruptionRequested() && !m_ComputerManager->m_NeedsDelayedFlush) {
                m_ComputerManager->m_DelayedFlushCondition.wait(&m_ComputerManager->m_DelayedFlushMutex);
            }

            // Bail without flushing if we woke up for an interruption alone.
            // If we have both an interruption and a flush request, do the flush.
            if (!m_ComputerManager->m_NeedsDelayedFlush) {
                Q_ASSERT(QThread::currentThread()->isInterruptionRequested());
                break;
            }

            // Reset the delayed flush flag to ensure any racing saveHosts() call will set it again
            m_ComputerManager->m_NeedsDelayedFlush = false;

            // Update the last serialized hosts map under the delayed flush mutex
            // §REVIEW-1104：m_KnownHosts 由 m_Lock 保護，只拿 flush mutex 走訪會和新增／刪除交錯
            m_ComputerManager->m_LastSerializedHosts.clear();
            {
                QReadLocker hostsLock(&m_ComputerManager->m_Lock);
                for (const NvComputer* computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    // Copy the current state of the NvComputer to allow us to check later if we need
                    // to serialize it again when attribute updates occur.
                    QReadLocker computerLock(&computer->lock);
                    m_ComputerManager->m_LastSerializedHosts[computer->uuid] = *computer;
                }
            }
        }

        // Perform the flush
        {
            QSettings settings;

            // First, write to the backup location
            settings.beginWriteArray(SER_HOSTS_BACKUP);
            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                int i = 0;
                for (const NvComputer* computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    settings.setArrayIndex(i++);
                    computer->serialize(settings, false);
                }
            }
            settings.endArray();

            // Next, write to the primary location
            settings.remove(SER_HOSTS);
            settings.beginWriteArray(SER_HOSTS);
            {
                QReadLocker lock(&m_ComputerManager->m_Lock);
                int i = 0;
                for (const NvComputer* computer : std::as_const(m_ComputerManager->m_KnownHosts)) {
                    settings.setArrayIndex(i++);
                    computer->serialize(settings, true);
                }
            }
            settings.endArray();

            // Finally, delete the backup copy
            settings.remove(SER_HOSTS_BACKUP);
        }
    }
}

void ComputerManager::saveHosts()
{
    Q_ASSERT(m_DelayedFlushThread != nullptr && m_DelayedFlushThread->isRunning());

    // Punt to a worker thread because QSettings on macOS can take ages (> 500 ms)
    // to persist our host list to disk (especially when a host has a bunch of apps).
    QMutexLocker locker(&m_DelayedFlushMutex);
    m_NeedsDelayedFlush = true;
    m_DelayedFlushCondition.wakeOne();
}

// §REVIEW-1119：mDNS 的 A/AAAA 來自同網段、未驗證的封包。迴環、未指定、多播、廣播會讓探索去連本機。
// 169.254.169.254 是雲端中繼資料服務。其餘 169.254/16 仍留給沒有 DHCP 的直連。
static bool isAcceptableMdnsAddress(const QHostAddress& address)
{
    if (address.isNull() || address.isLoopback() || address.isMulticast() ||
            address == QHostAddress::Any || address == QHostAddress::AnyIPv4 ||
            address == QHostAddress::AnyIPv6 || address == QHostAddress::Broadcast) {
        return false;
    }
    QHostAddress v4 = address;
    if (address.protocol() == QAbstractSocket::IPv6Protocol) {
        bool isV4 = false;
        const quint32 mapped = address.toIPv4Address(&isV4);
        if (!isV4) {
            return true;
        }
        v4 = QHostAddress(mapped);
    }
    if (v4.protocol() != QAbstractSocket::IPv4Protocol) {
        return false;
    }
    if (v4 == QHostAddress(QStringLiteral("169.254.169.254")) ||
            v4.isInSubnet(QHostAddress(QStringLiteral("0.0.0.0")), 8)) {
        return false;
    }
    return true;
}

QHostAddress ComputerManager::getBestGlobalAddressV6(QVector<QHostAddress> &addresses)
{
    for (const QHostAddress& address : addresses) {
        if (address.protocol() == QAbstractSocket::IPv6Protocol) {
            // §REVIEW-1119：::1、多播、未指定，以及 IPv4-mapped（例如 ::ffff:127.0.0.1）不是全球 IPv6。
            if (!isAcceptableMdnsAddress(address)) {
                continue;
            }
            bool mapped = false;
            address.toIPv4Address(&mapped);
            if (mapped) {
                continue;
            }
            if (address.isInSubnet(QHostAddress("fe80::"), 10)) {
                // Link-local
                continue;
            }

            if (address.isInSubnet(QHostAddress("fec0::"), 10)) {
                qInfo() << "Ignoring site-local address:" << address;
                continue;
            }

            if (address.isInSubnet(QHostAddress("fc00::"), 7)) {
                qInfo() << "Ignoring ULA:" << address;
                continue;
            }

            if (address.isInSubnet(QHostAddress("2002::"), 16)) {
                qInfo() << "Ignoring 6to4 address:" << address;
                continue;
            }

            if (address.isInSubnet(QHostAddress("2001::"), 32)) {
                qInfo() << "Ignoring Teredo address:" << address;
                continue;
            }

            return address;
        }
    }

    return QHostAddress();
}

void ComputerManager::startPolling()
{
    QWriteLocker lock(&m_Lock);

    if (++m_PollingRef > 1) {
        return;
    }

    if (m_Prefs->enableMdns) {
        // Start an MDNS query for GameStream hosts
        m_MdnsServer.reset(new QMdnsEngine::Server());
        m_MdnsBrowser = new QMdnsEngine::Browser(m_MdnsServer.data(), "_nvstream._tcp.local.");
        connect(m_MdnsBrowser, &QMdnsEngine::Browser::serviceAdded,
                this, [this](const QMdnsEngine::Service& service) {
            qInfo() << "Discovered mDNS host:" << service.hostname();

            // §REVIEW-1111（第二輪）：同網段的裝置可以無限制地送應答；等待解析的最多留 64 個
            if (m_PendingResolution.size() >= 64) {
                return;
            }

            MdnsPendingComputer* pendingComputer = new MdnsPendingComputer(m_MdnsServer, service);
            connect(pendingComputer, &MdnsPendingComputer::resolvedHost,
                    this, &ComputerManager::handleMdnsServiceResolved);
            m_PendingResolution.append(pendingComputer);
            // §REVIEW-1119：解析放棄只在標頭裡 cleanup()，沒有信號可把物件移出清單。
            // §REVIEW-1224 S3-4：解析器自己從 1 秒開始加倍重問、最多 4 次（約 15 秒），
            // 超過 30 秒還在就丟掉，否則 64 個失敗的解析會把之後的 mDNS 探索全部擋掉。
            QTimer::singleShot(30000, pendingComputer, [this, pendingComputer]() {
                if (!m_PendingResolution.removeOne(pendingComputer)) {
                    return;
                }
                pendingComputer->deleteLater();
            });
        });
        // §REVIEW-1224 S3-4：服務消失時就停掉它的位址解析，不再繼續重問 A／AAAA。
        connect(m_MdnsBrowser, &QMdnsEngine::Browser::serviceRemoved,
                this, [this](const QMdnsEngine::Service& service) {
            for (int i = m_PendingResolution.size() - 1; i >= 0; --i) {
                MdnsPendingComputer* pendingComputer = m_PendingResolution.at(i);
                if (pendingComputer->rawHostname() == service.hostname() &&
                        pendingComputer->port() == service.port()) {
                    m_PendingResolution.removeAt(i);
                    pendingComputer->deleteLater();
                }
            }
        });
    }
    else {
        // startPolling() 每次前景切換都會進來；使用者偏好不會中途變，只印首次
        static bool s_LoggedMdnsDisabled = false;
        if (!s_LoggedMdnsDisabled) {
            s_LoggedMdnsDisabled = true;
            qInfo() << "mDNS is disabled by user preference";
        }
    }

    // Start polling threads for each known host
    QMapIterator<QString, NvComputer*> i(m_KnownHosts);
    while (i.hasNext()) {
        i.next();
        startPollingComputer(i.value());
    }
}

// Must hold m_Lock for write
void ComputerManager::startPollingComputer(NvComputer* computer)
{
    if (m_PollingRef == 0) {
        return;
    }

    ComputerPollingEntry* pollingEntry;

    if (!m_PollEntries.contains(computer->uuid)) {
        pollingEntry = m_PollEntries[computer->uuid] = new ComputerPollingEntry();
    }
    else {
        pollingEntry = m_PollEntries[computer->uuid];
    }

    if (!pollingEntry->isActive()) {
        // VipleStream §K.X — pass the prefs handle so the thread can
        // observe the autoWakeOnLan toggle each iteration and adjust
        // its polling cadence accordingly (avoids relaunching the
        // thread when the user flips the setting mid-session).
        PcMonitorThread* thread = new PcMonitorThread(computer, m_Prefs, this);
        connect(thread, &PcMonitorThread::computerStateChanged,
                this, &ComputerManager::handleComputerStateChanged);
        pollingEntry->setActiveThread(thread);
        thread->start();
    }
}

// VipleStream §K.X auto-wake fix — invoked from ComputerModel::wakeComputer
// (right-click "Wake PC") so the matching host's polling thread switches
// back to fast cadence and sees the host come Online quickly even when
// autoWakeOnLan is OFF.
void ComputerManager::notifyExplicitWake(const QString& uuid)
{
    // §REVIEW-1215 R046：呼叫端（ComputerModel::wakeAllOfflineHosts）可能正持有 computer->lock，
    // 這裡直接取 m_Lock 會與 PendingAddTask 的 m_Lock→computer->lock 順序相反造成死結；
    // 排回本物件的事件迴圈再處理，讓呼叫端先放掉電腦鎖。
    QMetaObject::invokeMethod(this, [this, uuid]() {
        // §REVIEW-1119：getActiveThread() 會刪掉已結束的執行緒。讀鎖不互斥，和 aboutToQuit 的 interrupt() 會同時改同一份清單。
        QWriteLocker lock(&m_Lock);

        auto it = m_PollEntries.find(uuid);
        if (it == m_PollEntries.end() || it.value() == nullptr) {
            return;
        }

        QThread* activeThread = it.value()->getActiveThread();
        if (activeThread == nullptr) {
            return;
        }

        // PcMonitorThread is fully declared in this translation unit, so the
        // qobject_cast is safe.  No-op if cast fails (defensive).
        PcMonitorThread* monitor = qobject_cast<PcMonitorThread*>(activeThread);
        if (monitor != nullptr) {
            monitor->notifyExplicitWake();
        }
    }, Qt::QueuedConnection);
}

void ComputerManager::handleMdnsServiceResolved(MdnsPendingComputer* computer,
                                                QVector<QHostAddress>& addresses)
{
    QHostAddress v6Global = getBestGlobalAddressV6(addresses);
    bool added = false;

    // Add the host using the IPv4 address
    for (const QHostAddress& address : std::as_const(addresses)) {
        // §REVIEW-1119：第一筆 IPv4 可能是迴環或中繼資料位址。跳過，改試下一筆。
        if (address.protocol() == QAbstractSocket::IPv4Protocol && isAcceptableMdnsAddress(address)) {
            // NB: We don't just call addNewHost() here with v6Global because the IPv6
            // address may not be reachable (if the user hasn't installed the IPv6 helper yet
            // or if this host lacks outbound IPv6 capability). We want to add IPv6 even if
            // it's not currently reachable.
            addNewHost(NvAddress(address, computer->port()),
                       true, computer->hostname(),
                       NvAddress(v6Global, computer->port()));
            added = true;
            break;
        }
    }

    if (!added) {
        // If we get here, there wasn't an IPv4 address so we'll do it v6-only
        for (const QHostAddress& address : std::as_const(addresses)) {
            if (address.protocol() == QAbstractSocket::IPv6Protocol && isAcceptableMdnsAddress(address)) {
                // Use a link-local or site-local address for the "local address"
                if (address.isInSubnet(QHostAddress("fe80::"), 10) ||
                        address.isInSubnet(QHostAddress("fec0::"), 10) ||
                        address.isInSubnet(QHostAddress("fc00::"), 7)) {
                    addNewHost(NvAddress(address, computer->port()),
                               true, computer->hostname(),
                               NvAddress(v6Global, computer->port()));
                    break;
                }
            }
        }
    }

    m_PendingResolution.removeOne(computer);
    computer->deleteLater();
}

void ComputerManager::saveHost(NvComputer *computer)
{
    // If no serializable properties changed, don't bother saving hosts
    QMutexLocker lock(&m_DelayedFlushMutex);
    QReadLocker computerLock(&computer->lock);
    if (!m_LastSerializedHosts.value(computer->uuid).isEqualSerialized(*computer)) {
        // Queue a request for a delayed flush to QSettings outside of the lock
        computerLock.unlock();
        lock.unlock();
        saveHosts();
    }
}

void ComputerManager::handleComputerStateChanged(NvComputer* computer)
{
    // §REVIEW-1213 H8：已刪除主機的事件（輪詢執行緒、PendingAddTask／PendingQuitTask 早就排進佇列的）到這裡就丟掉，
    // 不再往 ComputerModel／AppModel 送，也不再 saveHost
    if (computer == nullptr || !isKnownHost(computer)) {
        return;
    }

    emit computerStateChanged(computer);

    // §REVIEW-1215 R046：pendingQuit／currentGameId 由 PendingQuitTask 與輪詢在寫鎖下改；
    // 這裡要在同一次讀鎖內取值，清除時改用寫鎖並在鎖外 emit，避免資料競爭與提前完成訊號
    bool quitCompleted = false;
    {
        QReadLocker lock(&computer->lock);
        quitCompleted = computer->pendingQuit && computer->currentGameId == 0;
    }
    if (quitCompleted) {
        bool cleared = false;
        {
            QWriteLocker lock(&computer->lock);
            if (computer->pendingQuit && computer->currentGameId == 0) {
                computer->pendingQuit = false;
                cleared = true;
            }
        }
        if (cleared) {
            emit quitAppCompleted(QVariant());
        }
    }

    // Save updates to this host
    saveHost(computer);
}

bool ComputerManager::markHostUnreachable(NvComputer* computer)
{
    // 已刪除的主機不必處理（物件到 ~ComputerManager 才釋放）
    if (computer == nullptr || !isKnownHost(computer)) {
        return true;
    }
    {
        QWriteLocker lock(&computer->lock);
        if (computer->state == NvComputer::CS_ONLINE && computer->onlineViaRelay) {
            return false;
        }
        if (computer->state == NvComputer::CS_OFFLINE) {
            return true;
        }
        computer->state = NvComputer::CS_OFFLINE;
    }
    // 主機其實還在的話，下一輪輪詢（最多 3 秒）會把它標回上線
    handleComputerStateChanged(computer);
    return true;
}

bool ComputerManager::forgetPairing(NvComputer* computer)
{
    // 已刪除的主機不必處理（物件到 ~ComputerManager 才釋放）
    if (computer == nullptr || !isKnownHost(computer)) {
        return false;
    }
    QString uuid;
    {
        QWriteLocker lock(&computer->lock);
        uuid = computer->uuid;
        qInfo() << "[VIPLE-HTTP]" << computer->name << "- stored certificate removed at the user's request, pairing starts over";
        computer->serverCert = QSslCertificate();
        computer->pairState = NvComputer::PS_NOT_PAIRED;
        computer->certMismatch = false;
        computer->state = NvComputer::CS_UNKNOWN;
    }
    // 存檔並通知介面，再叫輪詢立刻查一次：沒有釘選憑證時走明文，查到就是「上線、沒有配對」
    handleComputerStateChanged(computer);
    notifyExplicitWake(uuid);
    return true;
}

void ComputerManager::setOpenHost(const QString& uuid)
{
    UiActivity::setOpenHost(uuid);
}

void ComputerManager::setVrAppLists(bool vr)
{
    if (m_VrAppLists.exchange(vr) == vr) {
        return;
    }
    m_AppListGeneration.fetch_add(1);

    // getActiveThread() 會順手回收已結束的執行緒（改 m_PollEntries 底下的清單），所以取寫鎖
    QWriteLocker lock(&m_Lock);
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        PcMonitorThread* monitor = qobject_cast<PcMonitorThread*>(entry->getActiveThread());
        if (monitor != nullptr) {
            monitor->requestAppListRefresh();
        }
    }
}

QVector<NvComputer*> ComputerManager::getComputers()
{
    QReadLocker lock(&m_Lock);

    // Return a sorted host list
    // §REVIEW-1104：name 會在電腦鎖下被換掉，先複製再排序，避免比較函式看到一半的 QString
    struct NamedHost {
        QString name;
        NvComputer* host;
    };
    QVector<NamedHost> entries;
    entries.reserve(m_KnownHosts.size());
    for (NvComputer* host : std::as_const(m_KnownHosts)) {
        QReadLocker computerLock(&host->lock);
        NamedHost entry;
        entry.name = host->name;
        entry.host = host;
        entries.append(entry);
    }
    std::stable_sort(entries.begin(), entries.end(), [](const NamedHost& a, const NamedHost& b) {
        return a.name.toLower() < b.name.toLower();
    });
    QVector<NvComputer*> hosts;
    hosts.reserve(entries.size());
    for (const NamedHost& entry : entries) {
        hosts.append(entry.host);
    }
    return hosts;
}

QSize ComputerManager::getMaxHostDisplayMode()
{
    QReadLocker lock(&m_Lock);
    int maxW = 0;
    int maxH = 0;
    for (NvComputer* host : std::as_const(m_KnownHosts)) {
        QVector<NvDisplayMode> modes;
        {
            // §REVIEW-1104：displayModes 會被 update() 整份換掉，不能在沒拿電腦鎖時走訪 QVector
            QReadLocker computerLock(&host->lock);
            if (host->isNvidiaServerSoftware) {
                continue;  // GFE/NV advertises encoder modes, not display modes
            }
            modes = host->displayModes;
        }
        for (const NvDisplayMode& mode : std::as_const(modes)) {
            // §REVIEW-1111：主機回報的值沒有範圍檢查；負值相乘是正的、太大的相乘會溢位
            if (mode.width <= 0 || mode.height <= 0 || mode.width > 16384 || mode.height > 16384) {
                continue;
            }
            if (mode.width * mode.height > maxW * maxH) {
                maxW = mode.width;
                maxH = mode.height;
            }
        }
    }
    return QSize(maxW, maxH);
}

QString ComputerManager::firstOnlineVipleServerVersion()
{
    QReadLocker lock(&m_Lock);
    QString fallback;
    for (NvComputer* host : std::as_const(m_KnownHosts)) {
        QReadLocker computerLock(&host->lock);
        if (!host->vipleStreamVersion.isEmpty()) {
            if (host->state == NvComputer::CS_ONLINE) {
                return host->vipleStreamVersion;
            }
            if (fallback.isEmpty()) {
                fallback = host->vipleStreamVersion;
            }
        }
    }
    return fallback;
}


class DeferredHostDeletionTask : public QRunnable
{
public:
    DeferredHostDeletionTask(ComputerManager* cm, NvComputer* computer, ComputerPollingEntry* pollingEntry)
        : m_Gate(cm->m_TaskGate),
          m_Computer(computer),
          m_ComputerManager(cm),
          m_PollingEntry(pollingEntry) {}

    void run()
    {
        // §CM-TASK-GATE：整段都在門裡。下面會等輪詢執行緒結束（最多等它手上那次網路逾時），但 manager 解構時本來就要
        // 等同一條執行緒（它握著主機物件），不是多等的
        const TaskGate::Scope scope(m_Gate);
        if (!scope) {
            return;  // 輪詢 entry 還在 m_DeletedPollEntries，由 ~ComputerManager 收
        }
        {
            QWriteLocker lock(&m_ComputerManager->m_Lock);
            m_ComputerManager->m_DeletedPollEntries.removeOne(m_PollingEntry);
        }

        // §REVIEW-1213 H8：m_KnownHosts 與 m_PollEntries 已經在 deleteHost()（GUI 執行緒）同步摘掉了，
        // 這裡只做會阻塞的部分：存檔、停輪詢執行緒、刪封面快取

        // Persist the new host list with this computer deleted
        m_ComputerManager->saveHosts();

        // Delete the polling entry first. This will stop all polling threads too.
        delete m_PollingEntry;

        // §REVIEW-1215 R046：刪除期間同一 UUID 可能已被重新加入（mDNS／手動），
        // 在 m_Lock 下確認沒有新主機再刪封面，避免把新抓好的封面刪掉或和寫入交錯
        QString uuid;
        {
            QReadLocker computerLock(&m_Computer->lock);
            uuid = m_Computer->uuid;
        }
        {
            QReadLocker hostsLock(&m_ComputerManager->m_Lock);
            if (!m_ComputerManager->m_KnownHosts.contains(uuid)) {
                BoxArtManager::deleteBoxArt(m_Computer);
            }
        }

        // §REVIEW-1213 H8：NvComputer 本身不在這裡 delete。輪詢執行緒已排進 GUI 佇列的 computerStateChanged、
        // 抓封面（NetworkBoxArtLoadTask）、配對／結束遊戲任務、AppModel 都還握著同一個裸指標；
        // 物件留在 m_DeletedHosts，到 ~ComputerManager 才釋放（每刪一台多留一個小物件）
    }

private:
    const std::shared_ptr<TaskGate> m_Gate;
    NvComputer* m_Computer;
    ComputerManager* m_ComputerManager;
    ComputerPollingEntry* m_PollingEntry;
};

void ComputerManager::deleteHost(NvComputer* computer)
{
    if (computer == nullptr) {
        return;
    }

    ComputerPollingEntry* pollingEntry = nullptr;
    {
        // §REVIEW-1213 H8：原本整段丟給 worker，worker 跑到之前這台還在 m_KnownHosts：輪詢事件會讓 ComputerModel
        // 把剛刪掉的列加回去，worker 之後 delete 物件，模型就留著懸空指標。改成在這裡（GUI 執行緒）同步摘掉，
        // m_PollEntries 也一起摘：刪掉後馬上重加同一個 uuid 時，新主機才會開自己的輪詢執行緒，不會沿用即將被刪的 entry
        QWriteLocker lock(&m_Lock);
        QString uuid;
        {
            QReadLocker computerLock(&computer->lock);
            uuid = computer->uuid;
        }
        if (m_KnownHosts.value(uuid) != computer) {
            // 已經刪過（雙擊刪除、或同一 uuid 已換成新物件）
            return;
        }
        m_KnownHosts.remove(uuid);
        pollingEntry = m_PollEntries.take(uuid);
        if (pollingEntry != nullptr) {
            // 先叫輪詢執行緒停手，worker 再等它結束
            pollingEntry->interrupt();
            m_DeletedPollEntries.append(pollingEntry);  // §CM-TASK-GATE
        }
        m_DeletedHosts.append(computer);
    }

    // Punt to a worker thread to avoid stalling the
    // UI while waiting for the polling thread to die
    QThreadPool::globalInstance()->start(new DeferredHostDeletionTask(this, computer, pollingEntry));
}

bool ComputerManager::isKnownHost(const NvComputer* computer)
{
    // §REVIEW-1213 H8：只比指標值、不解參考。被刪的物件到解構才釋放，所以指標值不會被新主機重用
    QReadLocker lock(&m_Lock);
    for (const NvComputer* known : std::as_const(m_KnownHosts)) {
        if (known == computer) {
            return true;
        }
    }
    return false;
}

void ComputerManager::renameHost(NvComputer* computer, QString name)
{
    {
        QWriteLocker lock(&computer->lock);

        computer->name = name;
        computer->hasCustomName = true;
    }

    // Notify the UI of the state change
    handleComputerStateChanged(computer);
}

void ComputerManager::clientSideAttributeUpdated(NvComputer* computer)
{
    // Notify the UI of the state change
    handleComputerStateChanged(computer);
}

void ComputerManager::handleAboutToQuit()
{
    // §REVIEW-1119：interrupt() 會改 m_ActiveThread 與 m_InactiveList。讀鎖擋不住另一條也在改這份清單的路徑。
    QWriteLocker lock(&m_Lock);

    // Interrupt polling threads immediately, so they
    // avoid making additional requests while quitting
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }
}

class PendingPairingTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingPairingTask(ComputerManager* computerManager, NvComputer* computer, QString pin, int token)
        : m_Gate(computerManager->m_TaskGate),
          m_ComputerManager(computerManager),
          m_Computer(computer),
          m_Pin(pin)
    {
        // §REVIEW-1213 U401#1：把這一次配對的 token 接在結果後面送出去
        connect(this, &PendingPairingTask::pairingCompleted,
                computerManager, [computerManager, token](NvComputer* computer, QString error) {
                    emit computerManager->pairingCompleted(computer, error, token);
                });
    }

signals:
    void pairingCompleted(NvComputer* computer, QString error);

private:
    void run()
    {
        std::unique_ptr<NvPairingManager> pairingManager;
        QString appVersion;
        {
            // §CM-TASK-GATE：需要的欄位在門裡一次拿完。配對本身（等使用者輸入 PIN）在門外，只用 pairingManager 自己的那份
            const TaskGate::Scope scope(m_Gate);
            if (!scope) {
                return;
            }
            // §REVIEW-1119：NvHTTP 建構時會複製 serverCert。和輪詢的寫入同時發生是資料競爭。
            QReadLocker initLock(&m_Computer->lock);
            pairingManager = std::make_unique<NvPairingManager>(m_Computer);
            appVersion = m_Computer->appVersion;
        }
        // §REVIEW-1119：沒有 <appversion> 時 parseQuad 回空的 QVector，pair() 的 .at(0) 會越界。
        if (NvHTTP::parseQuad(appVersion).isEmpty()) {
            emit pairingCompleted(m_Computer, tr("Pairing failed. Please try again."));
            return;
        }

        try {
           // §REVIEW-1119：pair() 成功時會在這條背景執行緒直接改傳入的憑證。輪詢同時拿讀鎖複製它。
           QSslCertificate serverCert;
           NvPairingManager::PairState result = pairingManager->pair(appVersion, m_Pin, serverCert);
           switch (result)
           {
           case NvPairingManager::PairState::PIN_WRONG:
               emit pairingCompleted(m_Computer, tr("The PIN from the PC didn't match. Please try again."));
               break;
           case NvPairingManager::PairState::FAILED:
               {
                   int runningGame = 0;
                   {
                       const TaskGate::Scope scope(m_Gate);
                       if (!scope) {
                           return;
                       }
                       QReadLocker lock(&m_Computer->lock);
                       runningGame = m_Computer->currentGameId;
                   }
                   if (runningGame != 0) {
                       emit pairingCompleted(m_Computer, tr("You cannot pair while a previous session is still running on the host PC. Quit any running games or reboot the host PC, then try pairing again."));
                   }
                   else {
                       emit pairingCompleted(m_Computer, tr("Pairing failed. Please try again."));
                   }
               }
               break;
           case NvPairingManager::PairState::ALREADY_IN_PROGRESS:
               emit pairingCompleted(m_Computer, tr("Another pairing attempt is already in progress."));
               break;
           case NvPairingManager::PairState::PAIRED:
               {
                   const TaskGate::Scope scope(m_Gate);
                   if (!scope) {
                       qWarning() << "[VIPLE-CM-TASK] pairing finished after the computer list was closed - the certificate is not saved";
                       return;
                   }
                   {
                       QWriteLocker lock(&m_Computer->lock);
                       m_Computer->serverCert = serverCert;
                   }
                   // Persist the newly pinned server certificate for this host
                   m_ComputerManager->saveHost(m_Computer);
               }

               emit pairingCompleted(m_Computer, nullptr);
               break;
           }
        } catch (const GfeHttpResponseException& e) {
            emit pairingCompleted(m_Computer, tr("GeForce Experience returned error: %1").arg(e.toQString()));
        } catch (const QtNetworkReplyException& e) {
            emit pairingCompleted(m_Computer, e.toQString());
        }
    }

    const std::shared_ptr<TaskGate> m_Gate;
    ComputerManager* m_ComputerManager;  // 這兩個只能在 TaskGate::Scope 裡解參考
    NvComputer* m_Computer;
    QString m_Pin;
};

void ComputerManager::pairHost(NvComputer* computer, QString pin, int token)
{
    // Punt to a worker thread to avoid stalling the
    // UI while waiting for pairing to complete
    PendingPairingTask* pairing = new PendingPairingTask(this, computer, pin, token);
    QThreadPool::globalInstance()->start(pairing);
}

class PendingQuitTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingQuitTask(ComputerManager* computerManager, NvComputer* computer)
        : m_Gate(computerManager->m_TaskGate),
          m_Computer(computer)
    {
        connect(this, &PendingQuitTask::quitAppFailed,
                computerManager, &ComputerManager::quitAppCompleted);
        connect(this, &PendingQuitTask::computerStateChanged,
                computerManager, &ComputerManager::handleComputerStateChanged);
    }

signals:
    void quitAppFailed(QString error);
    void computerStateChanged(NvComputer* computer);

private:
    void run()
    {
        // §REVIEW-1215 R046：NvHTTP(NvComputer*) 會直接讀 activeAddress／activeHttpsPort／serverCert，
        // 必須在電腦讀鎖下複製；name 也一併快照供 log 使用
        NvAddress address;
        uint16_t httpsPort = 0;
        QSslCertificate serverCert;
        int runningGame;
        bool viaRelay;
        QString hostUuid;
        QString hostName;
        {
            const TaskGate::Scope scope(m_Gate);  // §CM-TASK-GATE
            if (!scope) {
                return;
            }
            QReadLocker lock(&m_Computer->lock);
            address = m_Computer->activeAddress;
            httpsPort = m_Computer->activeHttpsPort;
            serverCert = m_Computer->serverCert;
            runningGame = m_Computer->currentGameId;
            viaRelay = m_Computer->onlineViaRelay;
            hostUuid = m_Computer->uuid;
            hostName = m_Computer->name;
        }
        NvHTTP http(address, httpsPort, serverCert);

        try {
            // §REVIEW-1213 RELAY-QUIT：只能經 relay 連到 host 時改走 relay（直連 HTTPS 必定失敗，命令列 quit 停在錯誤對話框、app 也沒關；見 RelayLookup::quitApp）
            StreamingPreferences* prefs = viaRelay ? StreamingPreferences::get(nullptr) : nullptr;
            const bool useRelay = prefs && !prefs->relayUrl.isEmpty() && !hostUuid.isEmpty();
            if (runningGame != 0 && useRelay) {
                qInfo() << "[VIPLE-QUIT]" << hostName << "is only reachable through the relay - quitting via relay";
                switch (RelayLookup::quitApp(prefs->relayUrl, prefs->relayPsk, hostUuid)) {
                case RelayLookup::QuitResult::Quit:
                    break;
                case RelayLookup::QuitResult::StillRunning:
                    throw GfeHttpResponseException(599, "");
                case RelayLookup::QuitResult::ProxyFailed:
                    throw GfeHttpResponseException(-1, "relay proxy request failed");
                }
            }
            else if (runningGame != 0) {
                // 成功回來＝host 已經回報沒有遊戲在跑（quitApp 內部查過 serverinfo，還在跑會丟 599）
                http.quitApp();
            }
            else {
                qInfo() << "[VIPLE-QUIT] nothing is running on" << hostName << "any more - quit finishes right away";
            }
            // §QUIT-HANG（2026-11-18）：完成要自己通知，不能只等輪詢發現「狀態變了」。
            // 串流結束時 client 已經送過一次 /cancel；清單還顯示「執行中」的那幾秒按「結束遊戲」，輪到這裡時
            // currentGameId 已經被輪詢更新成 0——原本什麼都不做，而 handleComputerStateChanged 只在狀態有變時才
            // 被呼叫，「結束 XXX...」就永遠轉下去（使用者只能關掉程式）。
            {
                const TaskGate::Scope scope(m_Gate);
                if (!scope) {
                    return;
                }
                QWriteLocker lock(&m_Computer->lock);
                m_Computer->currentGameId = 0;
            }
            emit computerStateChanged(m_Computer);
        } catch (const GfeHttpResponseException& e) {
            if (!clearPendingQuit()) {
                return;
            }
            if (e.getStatusCode() == 599) {
                // 599 is a special code we make a custom message for
                emit quitAppFailed(tr("The running game wasn't started by this PC. "
                                      "You must quit the game on the host PC manually or use the device that originally started the game."));
            }
            else {
                emit quitAppFailed(e.toQString());
            }
        } catch (const QtNetworkReplyException& e) {
            if (!clearPendingQuit()) {
                return;
            }
            emit quitAppFailed(e.toQString());
        }
    }

    // 回 false＝manager 已經收掉，主機物件跟著沒了（§CM-TASK-GATE）
    bool clearPendingQuit()
    {
        const TaskGate::Scope scope(m_Gate);
        if (!scope) {
            return false;
        }
        QWriteLocker lock(&m_Computer->lock);
        m_Computer->pendingQuit = false;
        return true;
    }

    const std::shared_ptr<TaskGate> m_Gate;
    NvComputer* m_Computer;  // 只能在 TaskGate::Scope 裡解參考
};

void ComputerManager::quitRunningApp(NvComputer* computer)
{
    QWriteLocker lock(&computer->lock);
    computer->pendingQuit = true;

    PendingQuitTask* quit = new PendingQuitTask(this, computer);
    QThreadPool::globalInstance()->start(quit);
}

void ComputerManager::stopPollingAsync()
{
    QWriteLocker lock(&m_Lock);

    Q_ASSERT(m_PollingRef > 0);
    if (--m_PollingRef > 0) {
        return;
    }

    // Delete machines that haven't been resolved yet
    while (!m_PendingResolution.isEmpty()) {
        MdnsPendingComputer* computer = m_PendingResolution.first();
        computer->deleteLater();
        m_PendingResolution.removeFirst();
    }

    // Delete the browser and server to stop discovery and refresh polling
    delete m_MdnsBrowser;
    m_MdnsBrowser = nullptr;
    m_MdnsServer.reset();

    // Interrupt all threads, but don't wait for them to terminate
    for (ComputerPollingEntry* entry : std::as_const(m_PollEntries)) {
        entry->interrupt();
    }
}

void ComputerManager::addNewHostManually(QString address)
{
    QUrl url = QUrl::fromUserInput("moonlight://" + address);
    if (url.isValid() && !url.host().isEmpty() && url.scheme() == "moonlight") {
        // If there wasn't a port specified, use the default
        addNewHost(NvAddress(url.host(), url.port(DEFAULT_HTTP_PORT)), false);
    }
    else if (QHostAddress(address).protocol() == QAbstractSocket::IPv6Protocol) {
        // The user specified an IPv6 literal without URL escaping, so use the default port
        addNewHost(NvAddress(address, DEFAULT_HTTP_PORT), false);
    }
    else {
        emit computerAddCompleted(false, false);
    }
}

namespace {
// §REVIEW-1119：mDNS 可以無限排 PendingAddTask，把全域執行緒池占滿。超過就先丟，等下一次宣告。
std::atomic<int> s_MdnsAddInFlight{0};
constexpr int kMaxMdnsAddInFlight = 16;

// §REVIEW-1119：16 筆上限仍大於常見的全域池執行緒數，探測又會卡住數秒。
// 專用池最多兩條，配對和結束遊戲繼續用全域池。
QThreadPool* mdnsAddPool()
{
    static QThreadPool* const pool = []() {
        auto* p = new QThreadPool();
        p->setMaxThreadCount(2);
        QCoreApplication* app = QCoreApplication::instance();
        if (app != nullptr && app->thread() == QThread::currentThread()) {
            p->setParent(app);
        }
        return p;
    }();
    return pool;
}
}

void ComputerManager::waitForMdnsTasks(int timeoutMs)
{
    mdnsAddPool()->waitForDone(timeoutMs);
}

class PendingAddTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    PendingAddTask(ComputerManager* computerManager, QString name, NvAddress address, NvAddress mdnsIpv6Address, bool mdns)
        : m_Gate(computerManager->m_TaskGate),
          m_ComputerManager(computerManager),
          m_Name(name),
          m_Address(address),
          m_MdnsIpv6Address(mdnsIpv6Address),
          m_Mdns(mdns)
    {
        connect(this, &PendingAddTask::computerAddCompleted,
                computerManager, &ComputerManager::computerAddCompleted);
        connect(this, &PendingAddTask::computerStateChanged,
                computerManager, &ComputerManager::handleComputerStateChanged);
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
                this, &PendingAddTask::handleAboutToQuit);
    }

    ~PendingAddTask()
    {
        if (m_Mdns) {
            s_MdnsAddInFlight.fetch_sub(1);
        }
    }

signals:
    void computerAddCompleted(QVariant success, QVariant detectedPortBlocking);

    void computerStateChanged(NvComputer* computer);

private:
    void handleAboutToQuit()
    {
        m_AboutToQuit.store(true);
    }

    QString fetchServerInfo(NvHTTP& http)
    {
        QString serverInfo;

        // Do nothing if we're quitting
        // §REVIEW-1215 R046：m_AboutToQuit 由 GUI 執行緒寫、池執行緒讀，改成 atomic
        if (m_AboutToQuit.load()) {
            return QString();
        }

        try {
            // There's a race condition between GameStream servers reporting presence over
            // mDNS and the HTTPS server being ready to respond to our queries. To work
            // around this issue, we will issue the request again after a few seconds if
            // we see a ServiceUnavailableError error.
            try {
                serverInfo = http.getServerInfo(NvHTTP::NVLL_VERBOSE);
            } catch (const QtNetworkReplyException& e) {
                if (e.getError() == QNetworkReply::ServiceUnavailableError && !m_Mdns) {
                    qWarning() << "Retrying request in 5 seconds after ServiceUnavailableError";
                    QThread::sleep(5);
                    if (m_AboutToQuit.load()) {
                        return QString();
                    }
                    serverInfo = http.getServerInfo(NvHTTP::NVLL_VERBOSE);
                    qInfo() << "Retry successful";
                }
                else {
                    // §REVIEW-1119：mDNS 的 503 若在全域執行緒池裡睡 5 秒，配對與結束遊戲會排不進去。這一輪放棄。
                    if (m_Mdns && e.getError() == QNetworkReply::ServiceUnavailableError) {
                        qWarning() << "mDNS host returned ServiceUnavailableError; not retrying on the thread pool";
                    }
                    throw e;
                }
            }
            return serverInfo;
        } catch (...) {
            if (!m_Mdns) {
                unsigned int portTestResult;
                bool detectNetworkBlocking;
                {
                    // §CM-TASK-GATE：連線逾時要好幾秒，等到的時候 manager 可能已經收掉（list 用名稱找主機時就是這樣）
                    const TaskGate::Scope scope(m_Gate);
                    if (!scope) {
                        logManagerGone();
                        return QString();
                    }
                    detectNetworkBlocking = m_ComputerManager->m_Prefs->detectNetworkBlocking;
                }

                if (detectNetworkBlocking) {
                    // We failed to connect to the specified PC. Let's test to make sure this network
                    // isn't blocking Moonlight, so we can tell the user about it.
                    portTestResult = LiTestClientConnectivity("qt.conntest.moonlight-stream.org", 443,
                                                              ML_PORT_FLAG_TCP_47984 | ML_PORT_FLAG_TCP_47989);
                }
                else {
                    portTestResult = 0;
                }

                emit computerAddCompleted(false, portTestResult != 0 && portTestResult != ML_TEST_RESULT_INCONCLUSIVE);
            }
            return QString();
        }
    }

    // §CM-TASK-GATE：結果沒有人要了，丟掉
    void logManagerGone()
    {
        qInfo() << "[VIPLE-CM-TASK] the computer list was closed, dropping the result for" << m_Address.toString();
    }

    void run()
    {
        if (m_Gate->closed()) {
            return;  // §CM-TASK-GATE：還在排隊時 manager 就收掉了，不必再連
        }

        NvHTTP http(m_Address, 0, QSslCertificate());

        if (m_Mdns) {
            if (m_MdnsIpv6Address.isNull()) {
                qInfo() << "Processing new PC" << m_Name << "from mDNS with local address" << m_Address.toString();
            }
            else {
                qInfo() << "Processing new PC" << m_Name << "from mDNS with local address" << m_Address.toString()
                        << "and IPv6 address" << m_MdnsIpv6Address.toString();
            }
        }
        else {
            qInfo() << "Processing new PC at" << m_Address.toString() << "from user";
        }

        // Perform initial serverinfo fetch over HTTP since we don't know which cert to use
        QString serverInfo = fetchServerInfo(http);
        if (serverInfo.isEmpty() && !m_MdnsIpv6Address.isNull()) {
            // Retry using the global IPv6 address if the IPv4 or link-local IPv6 address fails
            http.setAddress(m_MdnsIpv6Address);
            serverInfo = fetchServerInfo(http);
        }
        if (serverInfo.isEmpty()) {
            return;
        }

        // Create initial newComputer using HTTP serverinfo with no pinned cert
        NvComputer* newComputer = new NvComputer(http, serverInfo);

        // §REVIEW-1118：沒有 uniqueid（或 serverinfo 大到被丟棄）不能放進清單，否則每一筆都會共用同一個空鍵。
        if (newComputer->uuid.isEmpty()) {
            delete newComputer;
            if (!m_Mdns) {
                emit computerAddCompleted(false, false);
            }
            return;
        }

        // Check if we have a record of this host UUID to pull the pinned cert
        bool verifiedWithPinnedCert = false;
        NvComputer* existingComputer;
        {
            const TaskGate::Scope scope(m_Gate);  // §CM-TASK-GATE
            if (!scope) {
                logManagerGone();
                delete newComputer;
                return;
            }
            QReadLocker lock(&m_ComputerManager->m_Lock);
            existingComputer = m_ComputerManager->m_KnownHosts.value(newComputer->uuid);
            if (existingComputer != nullptr) {
                QReadLocker computerLock(&existingComputer->lock);
                http.setServerCert(existingComputer->serverCert);
            }
            // §REVIEW-1111（第二輪）：自動探索到的新主機最多收到 64 台（每台都會多一條輪詢執行緒、一筆設定）；手動加入不受限
            else if (m_Mdns && m_ComputerManager->m_KnownHosts.size() >= 64) {
                qWarning() << "Ignoring mDNS host" << newComputer->name << "- too many known hosts";
                delete newComputer;
                return;
            }
        }

        // Fetch serverinfo again over HTTPS with the pinned cert
        if (existingComputer != nullptr) {
            if (!http.serverCert().isNull()) {
                // §REVIEW-1119：getServerInfo 在憑證不符時會退回明文，明文再蓋掉已配對主機。
                // 已有釘選憑證就只收 HTTPS。失敗就丟掉這次，輪詢那條會另外處理降級。逾時比照原本的 5 秒。
                bool verified = false;
                try {
                    if (http.httpsPort() == 0) {
                        const QString probe = http.openConnectionToString(
                            http.m_BaseUrlHttp, QStringLiteral("serverinfo"), QString(), 5000, NvHTTP::NVLL_VERBOSE);

                        NvHTTP::verifyResponseStatus(probe);
                        const uint16_t learned = NvHTTP::getXmlString(probe, QStringLiteral("HttpsPort")).toUShort();
                        http.setHttpsPort(learned == 0 ? DEFAULT_HTTPS_PORT : learned);
                    }
                    serverInfo = http.openConnectionToString(
                        http.m_BaseUrlHttps, QStringLiteral("serverinfo"), QString(), 5000, NvHTTP::NVLL_VERBOSE);
                    if (serverInfo.size() > (1 << 20)) {
                        throw GfeHttpResponseException(-1, "serverinfo too large");
                    }
                    NvHTTP::verifyResponseStatus(serverInfo);
                    verified = true;
                } catch (...) {
                    verified = false;
                }
                if (!verified || serverInfo.isEmpty()) {
                    delete newComputer;
                    if (!m_Mdns) {
                        emit computerAddCompleted(false, false);
                    }
                    return;
                }
                verifiedWithPinnedCert = true;
            }
            else {
                Q_ASSERT(http.httpsPort() != 0);
                serverInfo = fetchServerInfo(http);
                if (serverInfo.isEmpty()) {
                    // §REVIEW-1104：已存在主機的 HTTPS serverinfo 失敗直接 return 會漏掉 newComputer
                    delete newComputer;
                    return;
                }
            }

            // Update the polled computer with the HTTPS information
            NvComputer httpsComputer(http, serverInfo);
            // §REVIEW-1118：uuid 對不上就不要 update。update() 在偵錯版會斷言；發行版會把空的欄位蓋上去
            // （serverinfo 超過長度上限時建構子會把 uuid 清掉）。
            if (httpsComputer.uuid != newComputer->uuid) {
                delete newComputer;
                if (!m_Mdns) {
                    emit computerAddCompleted(false, false);
                }
                return;
            }
            newComputer->update(httpsComputer);
        }

        // Update addresses depending on the context
        if (m_Mdns) {
            // Only update local address if we actually reached the PC via this address.
            // If we reached it via the IPv6 address after the local address failed,
            // don't store the non-working local address.
            if (http.address() == m_Address) {
                newComputer->localAddress = m_Address;
            }

            // Get the WAN IP address using STUN if we're on mDNS over IPv4
            if (QHostAddress(newComputer->localAddress.address()).protocol() == QAbstractSocket::IPv4Protocol) {
                quint32 addr;
                int err = LiFindExternalAddressIP4("stun.moonlight-stream.org", 3478, &addr);
                if (err == 0) {
                    newComputer->setRemoteAddress(QHostAddress(qFromBigEndian(addr)));
                }
                else {
                    qWarning() << "STUN failed to get WAN address:" << err;
                }
            }

            if (!m_MdnsIpv6Address.isNull()) {
                Q_ASSERT(QHostAddress(m_MdnsIpv6Address.address()).protocol() == QAbstractSocket::IPv6Protocol);
                newComputer->ipv6Address = m_MdnsIpv6Address;
            }
        }
        else {
            newComputer->manualAddress = m_Address;
        }

        QHostAddress hostAddress(m_Address.address());
        bool addressIsSiteLocalV4 =
                hostAddress.isInSubnet(QHostAddress("10.0.0.0"), 8) ||
                hostAddress.isInSubnet(QHostAddress("172.16.0.0"), 12) ||
                hostAddress.isInSubnet(QHostAddress("192.168.0.0"), 16);

        {
            // §CM-TASK-GATE：前面的 STUN 要好幾秒，manager 可能已經收掉
            TaskGate::Scope scope(m_Gate);
            if (!scope) {
                logManagerGone();
                delete newComputer;
                return;
            }

            // Check if this PC already exists using opportunistic read lock
            m_ComputerManager->m_Lock.lockForRead();
            NvComputer* existingComputer = m_ComputerManager->m_KnownHosts.value(newComputer->uuid);

            // If it doesn't already exist, convert to a write lock in preparation for updating.
            //
            // NB: ComputerManager's lock protects the host map itself, not the elements inside.
            // Those are protected by their individual locks. Since we only mutate the map itself
            // when the PC doesn't exist, we need the lock in write-mode for that case only.
            if (existingComputer == nullptr) {
                m_ComputerManager->m_Lock.unlock();
                m_ComputerManager->m_Lock.lockForWrite();

                // Since we had to unlock to lock for write, someone could have raced and added
                // this PC before us. We have to check again whether it already exists.
                existingComputer = m_ComputerManager->m_KnownHosts.value(newComputer->uuid);
            }

            if (existingComputer != nullptr) {
                bool rejectUnverified = false;
                {
                    QReadLocker computerLock(&existingComputer->lock);
                    // §REVIEW-1119：查表時還沒有這台（或還沒配對），明文查完才發現已經配對。不能把明文蓋上去。
                    // §REVIEW-1223 U1：查詢途中這台被刪掉又重新配對時，驗證用的憑證已經不是現在這一張，同樣不採用（上游 moonlight-qt 552bc3b5）
                    rejectUnverified = !existingComputer->serverCert.isNull() &&
                            (!verifiedWithPinnedCert || !NvHTTP::matchesPinnedCert(existingComputer->serverCert, newComputer->serverCert));
                }
                if (rejectUnverified) {
                    m_ComputerManager->m_Lock.unlock();
                    delete newComputer;
                    if (!m_Mdns) {
                        emit computerAddCompleted(false, false);
                    }
                    return;
                }
                // §LAN-PREF（2.1.240）：查詢途中輪詢可能已經改用區網位址。使用者給的是 VPN 位址時不可以再蓋回去：
                // 在家會整場繞 VPN、頭盔當成外地線路而選 AV1（12-28 四場裡兩場）。位址照樣存在 manualAddress
                if (TailscalePath::isTailscaleAddress(newComputer->activeAddress.address())) {
                    QReadLocker computerLock(&existingComputer->lock);
                    if (existingComputer->state == NvComputer::CS_ONLINE &&
                            existingComputer->lanAddresses.contains(existingComputer->activeAddress)) {
                        newComputer->activeAddress = existingComputer->activeAddress;
                        newComputer->activeHttpsPort = existingComputer->activeHttpsPort;
                    }
                }
                // Fold it into the existing PC
                bool changed = existingComputer->update(*newComputer);
                delete newComputer;

                // Drop the lock before notifying
                m_ComputerManager->m_Lock.unlock();

                // For non-mDNS clients, let them know it succeeded
                if (!m_Mdns) {
                    emit computerAddCompleted(true, false);
                }

                // Tell our client if something changed
                if (changed) {
                    // §REVIEW-1215 R046：解鎖後不能直接讀 name／activeAddress，先快照
                    QString existingName;
                    QString existingAddress;
                    {
                        QReadLocker computerLock(&existingComputer->lock);
                        existingName = existingComputer->name;
                        existingAddress = existingComputer->activeAddress.toString();
                    }
                    qInfo() << existingName << "is now at" << existingAddress;
                    emit computerStateChanged(existingComputer);
                }
            }
            else {
                if (m_Mdns && m_ComputerManager->m_KnownHosts.size() >= 64) {
                    // §REVIEW-1119：64 台的檢查在網路往返之前。兩筆同時通過就會一起寫進來，這裡再擋一次。
                    m_ComputerManager->m_Lock.unlock();
                    qWarning() << "Ignoring mDNS host" << newComputer->name << "- too many known hosts";
                    delete newComputer;
                    return;
                }
                // §CM-TASK-GATE：放進清單之後這個物件就歸 manager 管，manager 解構時會刪掉它。下面連外的檢查在門外做，用自己的這一份
                const NvComputer probe(*newComputer);

                // Store this in our active sets
                m_ComputerManager->m_KnownHosts[newComputer->uuid] = newComputer;

                // Start polling if enabled (write lock required)
                m_ComputerManager->startPollingComputer(newComputer);

                // Drop the lock before notifying
                m_ComputerManager->m_Lock.unlock();

                // §CM-TASK-GATE：離開門再連外，不要讓 manager 的解構等 STUN
                scope.leave();

                // If this wasn't added via mDNS but it is a RFC 1918 IPv4 address and not a VPN,
                // go ahead and do the STUN request now to populate an external address.
                if (!m_Mdns && addressIsSiteLocalV4 && probe.getActiveAddressReachability() != NvComputer::RI_VPN) {
                    quint32 addr;
                    int err = LiFindExternalAddressIP4("stun.moonlight-stream.org", 3478, &addr);
                    if (err == 0) {
                        const TaskGate::Scope again(m_Gate);
                        if (!again) {
                            logManagerGone();
                            return;
                        }
                        newComputer->setRemoteAddress(QHostAddress(qFromBigEndian(addr)));
                    }
                    else {
                        qWarning() << "STUN failed to get WAN address:" << err;
                    }
                }

                // For non-mDNS clients, let them know it succeeded
                if (!m_Mdns) {
                    emit computerAddCompleted(true, false);
                }

                // Tell our client about this new PC
                emit computerStateChanged(newComputer);
            }
        }
    }

    const std::shared_ptr<TaskGate> m_Gate;
    ComputerManager* m_ComputerManager;  // 只能在 TaskGate::Scope 裡解參考（訊號只用指標值，不受限）
    QString m_Name;
    NvAddress m_Address;
    NvAddress m_MdnsIpv6Address;
    bool m_Mdns;
    std::atomic<bool> m_AboutToQuit {false};
};

void ComputerManager::addNewHost(NvAddress address, bool mdns, QString name, NvAddress mdnsIpv6Address)
{
    if (mdns) {
        const int prev = s_MdnsAddInFlight.fetch_add(1);
        if (prev >= kMaxMdnsAddInFlight) {
            s_MdnsAddInFlight.fetch_sub(1);
            qWarning() << "Ignoring mDNS host" << name << "- too many pending probes";
            return;
        }
    }
    // Punt to a worker thread to avoid stalling the
    // UI while waiting for serverinfo query to complete
    PendingAddTask* addTask = new PendingAddTask(this, name, address, mdnsIpv6Address, mdns);
    if (mdns) {
        mdnsAddPool()->start(addTask);
    }
    else {
        QThreadPool::globalInstance()->start(addTask);
    }
}

QString ComputerManager::generatePinString()
{
    return QString::asprintf("%04u", QRandomGenerator::system()->bounded(10000));
}

#include "computermanager.moc"
