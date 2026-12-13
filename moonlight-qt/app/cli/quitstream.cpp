#include "quitstream.h"

#include "backend/computermanager.h"
#include "backend/computerseeker.h"
#include "streaming/session.h"

#include <QCoreApplication>
#include <QTimer>

#include <cstdio>

#define COMPUTER_SEEK_TIMEOUT 10000
// §REVIEW-1104：cancel 最長約 30 秒，還要再等一輪 poll 才看得到 currentGameId 為 0；逾時就以非 0 結束
#define QUIT_APP_TIMEOUT 60000

namespace CliQuitStream
{

enum State {
    StateInit,
    StateSeekComputer,
    StateQuitApp,
    StateFailure,
};

class Event
{
public:
    enum Type {
        AppQuitCompleted,
        ComputerFound,
        ComputerSeekTimedout,
        Executed,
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
        NvApp app;

        switch (event.type) {
        // Occurs when CliQuitStreamSegue becomes visible and the UI calls launcher's execute()
        case Event::Executed:
            if (m_State == StateInit) {
                m_State = StateSeekComputer;
                m_ComputerManager = event.computerManager;
                q->connect(m_ComputerManager, &ComputerManager::quitAppCompleted,
                           q, &Launcher::onQuitAppCompleted);

                m_ComputerSeeker = new ComputerSeeker(m_ComputerManager, m_ComputerName, q);
                q->connect(m_ComputerSeeker, &ComputerSeeker::computerFound,
                           q, &Launcher::onComputerFound);
                q->connect(m_ComputerSeeker, &ComputerSeeker::errorTimeout,
                           q, &Launcher::onComputerSeekTimeout);
                m_ComputerSeeker->start(COMPUTER_SEEK_TIMEOUT);

                emit q->searchingComputer();
            }
            break;
        // Occurs when computer search timed out
        case Event::ComputerSeekTimedout:
            if (m_State == StateSeekComputer) {
                fail(QObject::tr("Failed to connect to %1").arg(m_ComputerName));
            }
            // §REVIEW-1104：Quit 階段若一直等不到 quitAppCompleted，以非 0 結束，避免停在 Quitting app
            else if (m_State == StateQuitApp) {
                m_State = StateFailure;
                fprintf(stderr, "%s\n", qPrintable(QObject::tr("Quitting app timed out")));
                QCoreApplication::exit(1);
            }
            break;
        // Occurs when searched computer is found
        case Event::ComputerFound:
            if (m_State == StateSeekComputer) {
                if (event.computer->pairState == NvComputer::PS_PAIRED) {
                    m_State = StateQuitApp;
                    emit q->quittingApp();
                    m_ComputerManager->quitRunningApp(event.computer);
                    // §REVIEW-1104：ComputerSeeker 找到主機就 stopPolling，沒焦點時下一輪 poll 不會跑，quit 成功訊號永遠不來
                    m_ComputerManager->startPolling();
                    // §REVIEW-1104：Quit 階段原本只有建立 timer、從未 start，輪詢沒送結果時行程會一直等
                    m_TimeoutTimer->start(QUIT_APP_TIMEOUT);
                } else {
                    fail(QObject::tr("Computer %1 has not been paired. "
                                     "Please open Moonlight to pair before streaming.")
                                 .arg(event.computer->name));
                }
            }
            break;
        // Occurs when app quit completed (error message is set if failed)
        case Event::AppQuitCompleted:
            if (m_State == StateQuitApp) {
                // §REVIEW-1104：已收到 quit 結果就停掉逾時，避免成功之後又被逾時以非 0 結束
                m_TimeoutTimer->stop();
                if (event.errorMessage.isEmpty()) {
                    QCoreApplication::exit(0);
                } else {
                    fail(QObject::tr("Quitting app failed, reason: %1").arg(event.errorMessage));
                }
            }
            break;
        }
    }

    // §REVIEW-1214 U410#1／U414#1：三條失敗路徑原本只 emit failed、沒有結束行程。main.cpp 在 execute() 之前接上 failed
    // （印 stderr、以 1 結束）；萬一沒有任何接收者（例如別的進入點建了 Launcher），這裡自己印出原因並以 1 結束，
    // 不可停在轉圈，也不可讓失敗變成結束碼 0。
    void fail(const QString &msg)
    {
        Q_Q(Launcher);
        m_State = StateFailure;
        m_TimeoutTimer->stop();
        if (q->receivers(SIGNAL(failed(QString))) > 0) {
            emit q->failed(msg);
        }
        else {
            fprintf(stderr, "Quit failed: %s\n", qPrintable(msg));
            QCoreApplication::exit(1);
        }
    }

    Launcher *q_ptr;
    ComputerManager *m_ComputerManager;
    QString m_ComputerName;
    ComputerSeeker *m_ComputerSeeker;
    State m_State;
    QTimer *m_TimeoutTimer;
};

Launcher::Launcher(QString computer, QObject *parent)
    : QObject(parent),
      m_DPtr(new LauncherPrivate(this))
{
    Q_D(Launcher);
    d->m_ComputerName = computer;
    d->m_State = StateInit;
    d->m_TimeoutTimer = new QTimer(this);
    d->m_TimeoutTimer->setSingleShot(true);
    connect(d->m_TimeoutTimer, &QTimer::timeout,
            this, &Launcher::onComputerSeekTimeout);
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

bool Launcher::isExecuted() const
{
    Q_D(const Launcher);
    return d->m_State != StateInit;
}

void Launcher::onComputerFound(NvComputer *computer)
{
    Q_D(Launcher);
    Event event(Event::ComputerFound);
    event.computer = computer;
    d->handleEvent(event);
}

void Launcher::onComputerSeekTimeout()
{
    Q_D(Launcher);
    Event event(Event::ComputerSeekTimedout);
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
