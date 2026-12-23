#include "sessionreconnector.h"

#include "autoreconnect.h"
#include "session.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"

#include "SDL_compat.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QMutex>
#include <QNetworkProxy>
#include <QReadLocker>
#include <QRunnable>
#include <QSslCertificate>
#include <QTcpSocket>
#include <QThreadPool>
#include <QWriteLocker>

#include <atomic>
#include <vector>

// 背景工作與 SessionReconnector 共用。工作不碰 NvComputer：它要的東西由 GUI 執行緒抄進 host
struct ReconnectShared {
    struct Host {
        std::vector<NvAddress> candidates;  // autoreconnect::candidateOrder()
        std::vector<NvAddress> lan;
        uint16_t httpPort = 0;   // httpsPort 對應的 HTTP 埠；埠不同的位址（轉埠）要另外問
        uint16_t httpsPort = 0;
        QSslCertificate cert;    // 空的＝沒有釘選憑證可驗
        QString uuid;
    };

    std::atomic<bool> cancel{false};
    QMutex mutex;  // 保護以下
    Host host;
    NvAddress reached;
    uint16_t reachedHttpsPort = 0;
};

namespace {

bool isVpnAddress(const NvAddress& address)
{
    const QHostAddress host(address.address());
    return host.protocol() == QAbstractSocket::IPv4Protocol &&
            host.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10);
}

class ReconnectProbeTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    ReconnectProbeTask(int appId, std::shared_ptr<ReconnectShared> shared)
        : m_AppId(appId),
          m_Shared(std::move(shared))
    {
    }

    // autoreconnect::waitForHost() 的 Io
    using Address = NvAddress;

    int64_t elapsedMs() const { return m_Waited.elapsed(); }
    bool cancelled() const { return m_Shared->cancel.load(); }

    void idle(int ms)
    {
        // 跑事件迴圈而不是睡覺：連線中的 socket 屬於這條執行緒
        QEventLoop loop;
        QTimer::singleShot(ms, &loop, &QEventLoop::quit);
        loop.exec();
    }

    std::vector<NvAddress> candidates()
    {
        QMutexLocker lock(&m_Shared->mutex);
        m_Host = m_Shared->host;
        return m_Host.candidates;
    }

    std::vector<NvAddress> lanFor(const NvAddress& address) const
    {
        return isVpnAddress(address) ? m_Host.lan : std::vector<NvAddress>();
    }

    autoreconnect::Probe verify(const NvAddress& address, int budgetMs)
    {
        using autoreconnect::Probe;
        try {
            NvHTTP http(address, knownHttpsPort(address), m_Host.cert);
            QString info;
            if (m_Host.cert.isNull()) {
                info = http.getServerInfo(NvHTTP::NVLL_NONE, true);
            }
            else {
                // §REVIEW-1223 R7M2：每個位址都只認釘選憑證的 HTTPS，不用 getServerInfo()（憑證不符時它退回明文）：
                // 換了網路之後，原本那個區網位址也可能是別台機器。明文只拿來問 HTTPS 埠（同 ComputerManager 的輪詢）
                if (http.httpsPort() == 0) {
                    const QString plain = http.openConnectionToString(http.m_BaseUrlHttp, QStringLiteral("serverinfo"), QString(),
                                                                      budgetMs, NvHTTP::NVLL_NONE);
                    if (plain.size() > (1 << 20)) {
                        return Probe::Unreachable;
                    }
                    NvHTTP::verifyResponseStatus(plain);
                    const uint16_t learned = NvHTTP::getXmlString(plain, QStringLiteral("HttpsPort")).toUShort();
                    http.setHttpsPort(learned == 0 ? DEFAULT_HTTPS_PORT : learned);
                    budgetMs = autoreconnect::probeBudgetMs(elapsedMs());
                    if (budgetMs <= 0 || cancelled()) {
                        return Probe::Unreachable;  // 逾時 0 在 NvHTTP 是「不限時」
                    }
                }
                info = http.openConnectionToString(http.m_BaseUrlHttps, QStringLiteral("serverinfo"), QString(),
                                                   budgetMs, NvHTTP::NVLL_NONE);
                if (info.size() > (1 << 20)) {
                    return Probe::Unreachable;
                }
                NvHTTP::verifyResponseStatus(info);
                if (NvHTTP::getXmlString(info, QStringLiteral("uniqueid")) != m_Host.uuid) {
                    return Probe::Unreachable;
                }
            }
            m_VerifiedHttpsPort = http.httpsPort();
            return NvHTTP::getCurrentGame(info) == m_AppId ? Probe::SameApp : Probe::Other;
        } catch (...) {
            return Probe::Unreachable;
        }
    }

    void connectAll(const std::vector<NvAddress>& list)
    {
        m_Sockets.clear();
        for (const NvAddress& address : list) {
            auto attempt = std::make_unique<Attempt>();
            Attempt* raw = attempt.get();
            // 連上之後主機可能先關掉（還沒輪到它送請求）：連上過就算
            QObject::connect(&raw->socket, &QTcpSocket::connected, &raw->socket, [raw]() { raw->connected = true; });
            raw->socket.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));  // 同 NvHTTP
            const uint16_t httpsPort = knownHttpsPort(address);
            raw->socket.connectToHost(address.address(), httpsPort != 0 ? httpsPort : address.port());
            m_Sockets.push_back(std::move(attempt));
        }
    }
    bool connected(size_t i) const { return m_Sockets[i]->connected; }
    bool decided(size_t i) const
    {
        return m_Sockets[i]->connected || m_Sockets[i]->socket.state() == QAbstractSocket::UnconnectedState;
    }
    void closeAll() { m_Sockets.clear(); }

signals:
    void finished(bool hostReady);

private:
    struct Attempt {
        bool connected = false;  // 要比 socket 晚解構
        QTcpSocket socket;
    };

    uint16_t knownHttpsPort(const NvAddress& address) const
    {
        return address.port() == m_Host.httpPort ? m_Host.httpsPort : 0;
    }

    void run() override
    {
        using namespace autoreconnect;
        m_Waited.start();
        const WaitResult<NvAddress> result = waitForHost(*this);
        if (result.cancelled) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-AUTO-RECONNECT] cancelled after %lld ms",
                        (long long)m_Waited.elapsed());
            return;
        }
        // 位址不進 log，只寫是哪一類
        const char* via = "";
        if (result.probe != Probe::Unreachable) {
            bool isLan = false;
            for (const NvAddress& lan : m_Host.lan) {
                isLan = isLan || lan == result.address;
            }
            via = result.address == m_Host.candidates.front() ? ", same address" :
                  isLan ? ", another address: LAN" :
                  isVpnAddress(result.address) ? ", another address: VPN" : ", another address";
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-AUTO-RECONNECT] %s after %lld ms (host: %s%s)",
                    result.step == Step::Reconnect ? "host is back, resuming" : "giving up", (long long)m_Waited.elapsed(),
                    result.probe == Probe::Unreachable ? "UNREACHABLE" : result.probe == Probe::Other ? "OTHER" : "SAME_APP", via);
        {
            QMutexLocker lock(&m_Shared->mutex);
            m_Shared->reached = result.address;
            m_Shared->reachedHttpsPort = m_VerifiedHttpsPort;
        }
        emit finished(result.step == Step::Reconnect);
    }

    int m_AppId;
    std::shared_ptr<ReconnectShared> m_Shared;
    QElapsedTimer m_Waited;
    ReconnectShared::Host m_Host;  // 這一輪用的那一份
    uint16_t m_VerifiedHttpsPort = 0;  // 最近一次驗證成功用的埠
    std::vector<std::unique_ptr<Attempt>> m_Sockets;
};

} // namespace

SessionReconnector::SessionReconnector(QObject* parent)
    : QObject(parent)
{
    // §REVIEW-1223 R7M1：直接關掉程式時沒有人按返回，main() 收尾又要等全域執行緒池做完。不在這裡取消，
    // 視窗關了行程還會留到等滿為止，期間重開程式會被當成已經在執行
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &SessionReconnector::cancel);
    m_Refresh.setInterval(1000);
    connect(&m_Refresh, &QTimer::timeout, this, &SessionReconnector::refreshHost);
}

SessionReconnector::~SessionReconnector()
{
    cancel();
}

void SessionReconnector::begin(Session* session)
{
    cancel();

    m_Computer = session->m_Computer;
    m_App = session->m_App;
    m_Preferences = session->m_Preferences;

    NvAddress address;
    {
        QReadLocker lock(&m_Computer->lock);
        address = m_Computer->activeAddress;
    }
    start(address, m_App.id);
}

void SessionReconnector::begin(const NvAddress& address, int appId, NvComputer* computer)
{
    cancel();
    m_Computer = computer;
    start(address, appId);
}

void SessionReconnector::start(const NvAddress& address, int appId)
{
    m_Current = address;
    m_Shared = std::make_shared<ReconnectShared>();
    refreshHost();
    if (m_Computer != nullptr) {
        m_Refresh.start();
    }

    // 取消之後才到的回報不算：比對是不是目前這一輪
    auto shared = m_Shared;
    auto task = new ReconnectProbeTask(appId, shared);
    connect(task, &ReconnectProbeTask::finished, this, [this, shared](bool hostReady) {
        if (!shared->cancel.load()) {
            m_Refresh.stop();
            emit finished(hostReady);
        }
    }, Qt::QueuedConnection);
    QThreadPool::globalInstance()->start(task);
}

// GUI 執行緒。NvComputer 到 ComputerManager 解構才釋放，在這裡讀就不必管背景工作活得比它久的情況
void SessionReconnector::refreshHost()
{
    ReconnectShared::Host host;
    if (m_Computer == nullptr) {
        host.candidates = {m_Current};
    }
    else {
        const QVector<NvAddress> known = m_Computer->uniqueAddresses();  // 自己拿讀鎖
        QReadLocker lock(&m_Computer->lock);
        host.lan.assign(m_Computer->lanAddresses.cbegin(), m_Computer->lanAddresses.cend());
        host.candidates = autoreconnect::candidateOrder(m_Current, m_Computer->activeAddress, m_Computer->lanAddresses, known);
        host.httpPort = m_Computer->activeAddress.port();
        host.httpsPort = m_Computer->activeHttpsPort;
        host.cert = m_Computer->serverCert;
        host.uuid = m_Computer->uuid;
        if (host.cert.isNull() || host.uuid.isEmpty()) {
            // 驗不了是不是同一台：只問原本的位址
            host.candidates = {m_Current};
            host.lan.clear();
        }
    }
    QMutexLocker lock(&m_Shared->mutex);
    m_Shared->host = std::move(host);
}

void SessionReconnector::cancel()
{
    m_Refresh.stop();
    if (m_Shared) {
        m_Shared->cancel.store(true);
    }
}

NvAddress SessionReconnector::reachedAddress() const
{
    if (!m_Shared) {
        return NvAddress();
    }
    QMutexLocker lock(&m_Shared->mutex);
    return m_Shared->reached;
}

Session* SessionReconnector::createSession()
{
    if (m_Computer == nullptr) {
        return nullptr;
    }
    const NvAddress reached = reachedAddress();
    {
        // 剛問過主機，這個 app 還在跑。命令列串流沒有輪詢，這裡不寫回去的話會送 /launch 而不是 /resume
        QWriteLocker lock(&m_Computer->lock);
        m_Computer->currentGameId = m_App.id;
        if (!reached.isNull()) {
            // §REVIEW-1223 R7M2：Session 用的是 activeAddress，要換成剛剛回答的那個。能直接連到，也就不走中繼
            // （等待期間直連都不通時，輪詢可能把它標成只能走中繼）
            m_Computer->activeAddress = reached;
            m_Computer->activeHttpsPort = m_Shared->reachedHttpsPort;
            m_Computer->onlineViaRelay = false;
        }
    }
    return new Session(m_Computer, m_App, m_Preferences);
}

#include "sessionreconnector.moc"
