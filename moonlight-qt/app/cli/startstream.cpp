#include "startstream.h"
#include "backend/computermanager.h"
#include "backend/computerseeker.h"
#include "backend/nvhttp.h"
#include "streaming/session.h"
#include "settings/streamingpreferences.h"

#include <QCoreApplication>
#include <QDebug>
#include <QReadWriteLock>
#include <QTimer>

#define COMPUTER_SEEK_TIMEOUT 30000
#define APP_SEEK_TIMEOUT 10000

namespace CliStartStream
{

enum State {
    StateInit,
    StateSeekComputer,
    StateSeekApp,
    StateStartSession,
    StateFailure,
};

class Event
{
public:
    enum Type {
        AppQuitCompleted,
        AppQuitRequested,
        ComputerFound,
        ComputerUpdated,
        Executed,
        Timedout,
    };

    Event(Type type)
        : type(type), computerManager(nullptr), computer(nullptr) {}

    Type type;
    ComputerManager *computerManager;
    NvComputer *computer;
    QString errorMessage;
};

class LauncherPrivate
{
    Q_DECLARE_PUBLIC(Launcher)

public:
    LauncherPrivate(Launcher *q) : q_ptr(q) {}

    void handleEvent(Event event)
    {
        Q_Q(Launcher);

        switch (event.type) {
        // Occurs when CliStartStreamSegue becomes visible and the UI calls launcher's execute()
        case Event::Executed:
            if (m_State == StateInit) {
                m_State = StateSeekComputer;
                m_ComputerManager = event.computerManager;

                m_ComputerSeeker = new ComputerSeeker(m_ComputerManager, m_ComputerName, q);
                q->connect(m_ComputerSeeker, &ComputerSeeker::computerFound,
                           q, &Launcher::onComputerFound);
                q->connect(m_ComputerSeeker, &ComputerSeeker::errorTimeout,
                           q, &Launcher::onTimeout);
                m_ComputerSeeker->start(COMPUTER_SEEK_TIMEOUT);

                q->connect(m_ComputerManager, &ComputerManager::computerStateChanged,
                           q, &Launcher::onComputerUpdated);
                q->connect(m_ComputerManager, &ComputerManager::quitAppCompleted,
                           q, &Launcher::onQuitAppCompleted);

                emit q->searchingComputer();
            }
            break;
        // Occurs when searched computer is found
        case Event::ComputerFound:
            if (m_State == StateSeekComputer) {
                // §REVIEW-1215 R050：pairState／name 也可能被輪詢執行緒在鎖內更新，先讀鎖快照
                NvComputer::PairState pairState;
                QString computerName;
                {
                    QReadLocker lock(&event.computer->lock);
                    pairState = event.computer->pairState;
                    computerName = event.computer->name;
                }
                if (pairState == NvComputer::PS_PAIRED) {
                    m_State = StateSeekApp;
                    m_Computer = event.computer;
                    m_TimeoutTimer->start(APP_SEEK_TIMEOUT);
                    emit q->searchingApp();
                    // PCVR 目標：快取的 app 清單常是平面清單（host 的 VR 能力位元還沒進這份物件時，
                    // 輪詢不會帶 vr=1），只在 /applist?vr=1 才有的 app（例如 Linux VR Capture）會一直找不到。
                    // 補抓一次 vr=1。不要在這則 signal 裡直接打（巢狀 QEventLoop 會得到 UnknownNetworkError），
                    // 等這輪事件結束再做。非 PCVR 目標完全照舊，只等 ComputerUpdated。
                    if (isPcvrTarget()) {
                        QTimer::singleShot(0, q, [this]() { seekVrApp(); });
                    }
                } else {
                    m_State = StateFailure;
                    QString msg = QObject::tr("Computer %1 has not been paired. "
                                              "Please open Moonlight to pair before streaming.")
                            .arg(computerName);
                    emit q->failed(msg);
                }
            }
            break;
        // Occurs when a computer is updated
        case Event::ComputerUpdated:
            // §REVIEW-1215 R050：只處理目標主機的更新；其他主機的輪詢更新不該驅動這裡的開流判斷。
            if (m_State == StateSeekApp && event.computer == m_Computer) {
                tryStartSession();
            }
            break;
        // Occurs when there was another app running on computer and user accepted quit
        // confirmation dialog
        case Event::AppQuitRequested:
            if (m_State == StateSeekApp) {
                m_ComputerManager->quitRunningApp(m_Computer);
            }
            break;
        // Occurs when the previous app quit has been completed, handles quitting errors if any
        // happened. ComputerUpdated event's handler handles session start when previous app has
        // quit.
        case Event::AppQuitCompleted:
            if (m_State == StateSeekApp && !event.errorMessage.isEmpty()) {
                m_State = StateFailure;
                emit q->failed(QObject::tr("Quitting app failed, reason: %1").arg(event.errorMessage));
            }
            break;
        // Occurs when computer or app search timed out
        case Event::Timedout:
            if (m_State == StateSeekComputer) {
                m_State = StateFailure;
                emit q->failed(QObject::tr("Failed to connect to %1").arg(m_ComputerName));
            }
            if (m_State == StateSeekApp) {
                m_State = StateFailure;
                qWarning() << "[VIPLE-APP-SEEK] gave up looking for the application";
                emit q->failed(QObject::tr("Failed to find application %1").arg(m_AppName));
            }
            break;
        }
    }

    bool isPcvrTarget() const
    {
        return m_Preferences != nullptr && m_Preferences->displayTarget == StreamingPreferences::DT_PCVR;
    }

    // 抓 /applist?vr=1 覆寫這台主機的 app 清單（updateAppList 是 private，這裡只寫公開的 appList）。
    // 抓不到或是空清單就不動快取，回傳 false。
    bool refreshVrAppList()
    {
        if (m_Computer == nullptr) {
            return false;
        }
        NvAddress addr;
        uint16_t httpsPort = 0;
        QSslCertificate cert;
        {
            QReadLocker lock(&m_Computer->lock);
            addr = m_Computer->activeAddress;
            httpsPort = m_Computer->activeHttpsPort;
            cert = m_Computer->serverCert;
        }
        try {
            NvHTTP http(addr, httpsPort, cert);
            QVector<NvApp> list = http.getAppList(true);
            if (list.isEmpty()) {
                return false;
            }
            QWriteLocker lock(&m_Computer->lock);
            // §REVIEW-1215 SV-R050：/applist 回來的 hidden／directLaunch 都是預設 false，直接蓋掉的話之後 saveHost 會把
            // 使用者在介面設的「隱藏」「直接啟動」寫掉。照 NvComputer::updateAppList 的做法，先用 id 沿用現有清單的這兩個旗標。
            // 不修的部分——筆數／字串上限與排序仍沒有套用：那要呼叫 private 的 updateAppList（得改 nvcomputer.h，不在這一組的範圍）。
            // 雙層比對每次 PCVR 啟動只跑一次（不是每輪輪詢），不另外建雜湊表
            for (NvApp& fresh : list) {
                for (const NvApp& existing : std::as_const(m_Computer->appList)) {
                    if (existing.id == fresh.id) {
                        fresh.hidden = existing.hidden;
                        fresh.directLaunch = existing.directLaunch;
                        break;
                    }
                }
            }
            m_Computer->appList = list;
            return true;
        } catch (...) {
            return false;
        }
    }

    // §VR-APPLIST-RETRY：連線斷一次就抓不到清單，而輪詢要隔好幾輪才會重抓，結果一直等到逾時、說找不到 app
    // （2026-12-25 頭盔經中繼連線時遇到）。所以逾時之前每秒再試；抓到了但裡面沒有這個 app 就不再試。
    void seekVrApp()
    {
        Q_Q(Launcher);
        if (m_State != StateSeekApp) {
            return;
        }
        const bool fetched = refreshVrAppList();
        if (!tryStartSession() && !fetched && m_State == StateSeekApp) {
            qWarning() << "[VIPLE-APP-SEEK] could not get the VR application list, trying again in 1 s";
            QTimer::singleShot(1000, q, [this]() { seekVrApp(); });
        }
    }

    bool tryStartSession()
    {
        Q_Q(Launcher);
        // refreshVrAppList 的網路請求會巢狀跑事件迴圈，期間 ComputerUpdated 可能已經把這場開起來：
        // 只在 StateSeekApp 才動作，避免同一個 app 開兩個 Session。
        if (m_State != StateSeekApp) {
            return m_State == StateStartSession;
        }
        // §REVIEW-1215 R050：appList／currentGameId 會被輪詢執行緒持 m_Computer->lock 寫入。
        // 在單次讀鎖內複製快照，之後的搜尋、取 app 與狀態判斷都只用快照，
        // 不再先取索引後無鎖回頭讀原容器（清單被替換或縮短時會 use-after-free／越界）。
        QVector<NvApp> appList;
        int currentGameId = 0;
        {
            QReadLocker lock(&m_Computer->lock);
            appList = m_Computer->appList;
            currentGameId = m_Computer->currentGameId;
        }
        int index = -1;
        for (int i = 0; i < appList.length(); i++) {
            if (appList[i].name.toLower() == m_AppName.toLower()) {
                index = i;
                break;
            }
        }
        if (index == -1) {
            return false;
        }
        NvApp app = appList[index];
        m_TimeoutTimer->stop();
        if (currentGameId == 0 || currentGameId == app.id || m_Takeover || m_IgnoreRunningApp) {
            m_State = StateStartSession;
            Session* session = new Session(m_Computer, app, m_Preferences, m_Takeover);
            emit q->sessionCreated(app.name, session);
        } else {
            QString currentAppName = QStringLiteral("<UNKNOWN>");
            for (const NvApp& runningApp : std::as_const(appList)) {
                if (currentGameId == runningApp.id) {
                    currentAppName = runningApp.name;
                    break;
                }
            }
            emit q->appQuitRequired(currentAppName);
        }
        return true;
    }

    Launcher *q_ptr;
    QString m_ComputerName;
    QString m_AppName;
    StreamingPreferences *m_Preferences;
    ComputerManager *m_ComputerManager;
    ComputerSeeker *m_ComputerSeeker;
    NvComputer *m_Computer;
    State m_State;
    QTimer *m_TimeoutTimer;
    bool m_Takeover = false;
    bool m_IgnoreRunningApp = false;  // §VR-HOST-ACTION
};

Launcher::Launcher(QString computer, QString app,
                   StreamingPreferences* preferences, QObject *parent)
    : QObject(parent),
      m_DPtr(new LauncherPrivate(this))
{
    Q_D(Launcher);
    d->m_ComputerName = computer;
    d->m_AppName = app;
    d->m_Preferences = preferences;
    d->m_State = StateInit;
    d->m_TimeoutTimer = new QTimer(this);
    d->m_TimeoutTimer->setSingleShot(true);
    connect(d->m_TimeoutTimer, &QTimer::timeout,
            this, &Launcher::onTimeout);
}

Launcher::~Launcher()
{
}

void Launcher::execute(ComputerManager *manager)
{
    Q_D(Launcher);
    Event event(Event::Executed);
    event.computerManager = manager;
    d->handleEvent(event);
}

void Launcher::quitRunningApp()
{
    Q_D(Launcher);
    Event event(Event::AppQuitRequested);
    d->handleEvent(event);
}

bool Launcher::isExecuted() const
{
    Q_D(const Launcher);
    return d->m_State != StateInit;
}

void Launcher::setTakeover(bool takeover)
{
    Q_D(Launcher);
    d->m_Takeover = takeover;
}

void Launcher::setIgnoreRunningApp(bool ignore)
{
    Q_D(Launcher);
    d->m_IgnoreRunningApp = ignore;
}

void Launcher::onComputerFound(NvComputer *computer)
{
    Q_D(Launcher);
    Event event(Event::ComputerFound);
    event.computer = computer;
    d->handleEvent(event);
}

void Launcher::onComputerUpdated(NvComputer *computer)
{
    Q_D(Launcher);
    Event event(Event::ComputerUpdated);
    event.computer = computer;
    d->handleEvent(event);
}

void Launcher::onTimeout()
{
    Q_D(Launcher);
    Event event(Event::Timedout);
    d->handleEvent(event);
}

void Launcher::onQuitAppCompleted(QVariant error)
{
    Q_D(Launcher);
    Event event(Event::AppQuitCompleted);
    event.errorMessage = error.toString();
    d->handleEvent(event);
}

}
