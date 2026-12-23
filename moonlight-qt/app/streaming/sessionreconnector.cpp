#include "sessionreconnector.h"

#include "autoreconnect.h"
#include "session.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"

#include "SDL_compat.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QReadLocker>
#include <QRunnable>
#include <QThread>
#include <QThreadPool>
#include <QWriteLocker>

namespace {

class ReconnectProbeTask : public QObject, public QRunnable
{
    Q_OBJECT

public:
    ReconnectProbeTask(NvAddress address, uint16_t httpsPort, QSslCertificate cert, int appId,
                       std::shared_ptr<std::atomic<bool>> cancel)
        : m_Address(std::move(address)),
          m_HttpsPort(httpsPort),
          m_Cert(std::move(cert)),
          m_AppId(appId),
          m_Cancel(std::move(cancel))
    {
    }

signals:
    void finished(bool hostReady);

private:
    autoreconnect::Probe probe()
    {
        try {
            NvHTTP http(m_Address, m_HttpsPort, m_Cert);
            const QString info = http.getServerInfo(NvHTTP::NVLL_NONE, true);
            return NvHTTP::getCurrentGame(info) == m_AppId ? autoreconnect::Probe::SameApp : autoreconnect::Probe::Other;
        } catch (...) {
            return autoreconnect::Probe::Unreachable;
        }
    }

    void run() override
    {
        using namespace autoreconnect;
        QElapsedTimer waited;
        waited.start();
        Step step = Step::Wait;
        Probe result = Probe::Unreachable;
        while (step == Step::Wait) {
            QElapsedTimer round;
            round.start();
            result = probe();
            step = next(result, waited.elapsed());
            while (step == Step::Wait && round.elapsed() < kProbeIntervalMs && !m_Cancel->load()) {
                QThread::msleep(50);
            }
            if (m_Cancel->load()) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-AUTO-RECONNECT] cancelled after %lld ms",
                            (long long)waited.elapsed());
                return;
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-AUTO-RECONNECT] %s after %lld ms (host: %s)",
                    step == Step::Reconnect ? "host is back, resuming" : "giving up", (long long)waited.elapsed(),
                    result == Probe::Unreachable ? "UNREACHABLE" : result == Probe::Other ? "OTHER" : "SAME_APP");
        emit finished(step == Step::Reconnect);
    }

    NvAddress m_Address;
    uint16_t m_HttpsPort;
    QSslCertificate m_Cert;
    int m_AppId;
    std::shared_ptr<std::atomic<bool>> m_Cancel;
};

} // namespace

SessionReconnector::SessionReconnector(QObject* parent)
    : QObject(parent)
{
    // §REVIEW-1223 R7M1：直接關掉程式時沒有人按返回，main() 收尾又要等全域執行緒池做完。不在這裡取消，
    // 視窗關了行程還會留到等滿為止，期間重開程式會被當成已經在執行
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &SessionReconnector::cancel);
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
    uint16_t httpsPort;
    QSslCertificate cert;
    {
        QReadLocker lock(&m_Computer->lock);
        address = m_Computer->activeAddress;
        httpsPort = m_Computer->activeHttpsPort;
        cert = m_Computer->serverCert;
    }
    start(address, httpsPort, cert, m_App.id);
}

void SessionReconnector::begin(const NvAddress& address, int appId)
{
    cancel();
    m_Computer = nullptr;
    start(address, 0, QSslCertificate(), appId);
}

void SessionReconnector::start(const NvAddress& address, uint16_t httpsPort, const QSslCertificate& cert, int appId)
{
    m_Cancel = std::make_shared<std::atomic<bool>>(false);

    // 取消之後才到的回報不算：比對是不是目前這一輪
    auto cancelFlag = m_Cancel;
    auto task = new ReconnectProbeTask(address, httpsPort, cert, appId, cancelFlag);
    connect(task, &ReconnectProbeTask::finished, this, [this, cancelFlag](bool hostReady) {
        if (!cancelFlag->load()) {
            emit finished(hostReady);
        }
    }, Qt::QueuedConnection);
    QThreadPool::globalInstance()->start(task);
}

void SessionReconnector::cancel()
{
    if (m_Cancel) {
        m_Cancel->store(true);
    }
}

Session* SessionReconnector::createSession()
{
    if (m_Computer == nullptr) {
        return nullptr;
    }
    {
        // 剛問過主機，這個 app 還在跑。命令列串流沒有輪詢，這裡不寫回去的話會送 /launch 而不是 /resume
        QWriteLocker lock(&m_Computer->lock);
        m_Computer->currentGameId = m_App.id;
    }
    return new Session(m_Computer, m_App, m_Preferences);
}

#include "sessionreconnector.moc"
