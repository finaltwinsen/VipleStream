#include "listapps.h"

#include "backend/computermanager.h"
#include "backend/computerseeker.h"
#include "path.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTimer>
#include <QUrl>

#define COMPUTER_SEEK_TIMEOUT 30000

namespace CliListApps
{

// §REVIEW-1104：名稱含引號或換行會拆開 CSV 欄位，逐行模式也會被換行拆成多列
// §REVIEW-1215 R050：主機回傳名稱裡的 C0／DEL／C1 控制字元（例如 ESC 終端機逃逸序列）一律換成空格；
// CSV 模式另在 = + - @ 開頭的名稱前加單引號，避免被試算表當公式求值。
static QString sanitizeAppName(const QString& name, bool escapeQuotes)
{
    QString out;
    out.reserve(name.size());
    for (int i = 0; i < name.size(); i++) {
        const QChar ch = name.at(i);
        const uint u = ch.unicode();
        if (u <= 0x1F || u == 0x7F || (u >= 0x80 && u <= 0x9F)) {
            out.append(QLatin1Char(' '));
        }
        else {
            out.append(ch);
        }
    }
    if (escapeQuotes) {
        out.replace(QStringLiteral("\""), QStringLiteral("\"\""));
        if (!out.isEmpty()) {
            const QChar first = out.at(0);
            if (first == QLatin1Char('=') || first == QLatin1Char('+')
                    || first == QLatin1Char('-') || first == QLatin1Char('@')) {
                out.prepend(QLatin1Char('\''));
            }
        }
    }
    return out;
}

enum State {
    StateInit,
    StateSeekComputer,
    StateListApps,
    StateFailure,
};

class Event
{
public:
    enum Type {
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
        // Occurs when CLI main calls execute
        case Event::Executed:
            if (m_State == StateInit) {
                m_State = StateSeekComputer;
                m_ComputerManager = event.computerManager;

                m_ComputerSeeker = new ComputerSeeker(m_ComputerManager, m_ComputerName, q);
                q->connect(m_ComputerSeeker, &ComputerSeeker::computerFound,
                           q, &Launcher::onComputerFound);
                q->connect(m_ComputerSeeker, &ComputerSeeker::errorTimeout,
                           q, &Launcher::onComputerSeekTimeout);
                m_ComputerSeeker->start(COMPUTER_SEEK_TIMEOUT);

                if (m_Arguments.isVerbose()) {
                    fprintf(stdout, "Establishing connection to PC...\n");
                }
            }
            break;
        // Occurs when computer search timed out
        case Event::ComputerSeekTimedout:
            if (m_State == StateSeekComputer) {
                fprintf(stderr, "%s\n", qPrintable(QString("Failed to connect to %1").arg(m_ComputerName)));

                exitAfterFlush(-1);
            }
            break;
        // Occurs when searched computer is found
        case Event::ComputerFound:
            if (m_State == StateSeekComputer) {
                if (event.computer->pairState == NvComputer::PS_PAIRED) {
                    m_State = StateListApps;
                    m_Computer = event.computer;

                    if (m_Arguments.isVerbose()) {
                        fprintf(stdout, "Loading app list...\n");
                    }

                    // To avoid race conditions where ComputerSeeker stops async polling, but
                    // ComputerManager is yet to update the app list, we will explicitly fetch the latest app list.
                    // Otherwise, it becomes complicated as we would have to guess whether ComputerManager
                    // would emit 1 signal (the list did not change) or 2 signals (indicating that the list has changed)
                    try {
                        NvHTTP http{m_Computer};

                        const auto appList = http.getAppList();
                        m_Arguments.isPrintCSV() ? printAppsCSV(appList) : printApps(appList);

                        exitAfterFlush(0);
                    } catch (std::exception& exception) {
                        fprintf(stderr, "%s\n", exception.what());
                        exitAfterFlush(1);
                    }
                } else {
                    m_State = StateFailure;
                    fprintf(stderr, "%s\n", qPrintable(QObject::tr("Computer %1 has not been paired. "
                                            "Please open Moonlight to pair before retrieving games list.")
                                            .arg(event.computer->name)));

                    exitAfterFlush(-1);
                }
            }
            break;
        }
    }

    void printApps(QVector<NvApp> apps) {
        for (int i = 0; i < apps.length(); i++) {
            fprintf(stdout, "%s\n", qPrintable(sanitizeAppName(apps[i].name, false)));
        }
    }

    void printAppsCSV(QVector<NvApp> apps) {
        fprintf(stdout, "Name, ID, HDR Support, App Collection Game, Hidden, Direct Launch, Boxart URL\n");
        for (int i = 0; i < apps.length(); i++) {
            printAppCSV(apps[i]);
        }
    }

    void printAppCSV(NvApp app) const
    {
        // §REVIEW-1104：不要呼叫 loadBoxArt；沒快取時它會丟背景下載並立刻回 placeholder，行程還會等 thread pool
        QString boxArtUrl;
        QDir boxArtDir(Path::getBoxArtCacheDir());
        if (boxArtDir.cd(m_Computer->uuid)) {
            QFile cacheFile(boxArtDir.filePath(QString::number(app.id) + ".png"));
            if (cacheFile.exists() && cacheFile.size() > 0) {
                boxArtUrl = QUrl::fromLocalFile(cacheFile.fileName()).toDisplayString();
            }
        }

        fprintf(stdout, "\"%s\",%d,%s,%s,%s,%s,\"%s\"\n", qPrintable(sanitizeAppName(app.name, true)),
                                                          app.id,
                                                          app.hdrSupported ? "true" : "false",
                                                          app.isAppCollectorGame ? "true" : "false",
                                                          app.hidden ? "true" : "false",
                                                          app.directLaunch ? "true" : "false",
                                                          qPrintable(boxArtUrl));
    }

    // §REVIEW-1104：ComputerManager 沒有 parent，直接 exit 會在 DelayedFlushThread 寫入 QSettings 前結束
    // 這時背景可能還有加入電腦的工作在跑（§CM-TASK-GATE）：manager 解構時會把它們擋在外面，不必在這裡等
    void exitAfterFlush(int code)
    {
        ComputerManager* manager = m_ComputerManager;
        m_ComputerManager = nullptr;
        QTimer::singleShot(0, q_ptr, [manager, code]() {
            delete manager;
            QCoreApplication::exit(code);
        });
    }

    Launcher *q_ptr;
    ComputerManager *m_ComputerManager;
    QString m_ComputerName;
    ComputerSeeker *m_ComputerSeeker;
    NvComputer *m_Computer;
    State m_State;
    ListCommandLineParser m_Arguments;
};

Launcher::Launcher(QString computer, ListCommandLineParser arguments, QObject *parent)
    : QObject(parent),
      m_DPtr(new LauncherPrivate(this))
{
    Q_D(Launcher);
    d->m_ComputerName = computer;
    d->m_State = StateInit;
    d->m_Arguments = arguments;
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

}
