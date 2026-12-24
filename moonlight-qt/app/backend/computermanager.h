#pragma once

#include "nvcomputer.h"
#include "taskgate.h"
#include "settings/streamingpreferences.h"
#include "settings/compatfetcher.h"

#include <qmdnsengine/server.h>
#include <qmdnsengine/cache.h>
#include <qmdnsengine/browser.h>
#include <qmdnsengine/service.h>
#include <qmdnsengine/resolver.h>

#include <QThread>
#include <QSize>
#include <QReadWriteLock>
#include <QSettings>
#include <QRunnable>
#include <QTimer>
#include <QMutex>
#include <QWaitCondition>

#include <atomic>
#include <memory>

class ComputerManager;

class DelayedFlushThread : public QThread
{
    Q_OBJECT

public:
    DelayedFlushThread(ComputerManager* cm)
        : m_ComputerManager(cm)
    {
        setObjectName("CM Delayed Flush Thread");
    }

    void run();

private:
    ComputerManager* m_ComputerManager;
};

class MdnsPendingComputer : public QObject
{
    Q_OBJECT

public:
    explicit MdnsPendingComputer(const QSharedPointer<QMdnsEngine::Server> server,
                                 const QMdnsEngine::Service& service)
        : m_Hostname(service.hostname()),
          m_Port(service.port()),
          m_ServerWeak(server),
          m_Resolver(nullptr)
    {
        // Start resolving
        resolve();
    }

    virtual ~MdnsPendingComputer()
    {
        delete m_Resolver;
    }

    QString hostname()
    {
        return m_Hostname;
    }

    uint16_t port()
    {
        return m_Port;
    }

    QByteArray rawHostname() const
    {
        return m_Hostname;
    }

private slots:
    void handleResolvedTimeout()
    {
        if (m_Addresses.isEmpty() || m_Emitted) {
            // 解析器自己會退避重問，這裡只負責收到位址後留一點時間收齊 A／AAAA 再送出。
            return;
        }
        m_Emitted = true;
        // 已經有位址就不必再等重問；先放掉解析器與伺服器的強引用。
        cleanup();
        emit resolvedHost(this, m_Addresses);
    }

    void handleResolvedAddress(const QHostAddress& address)
    {
        if (m_Emitted) {
            return;
        }
        m_Addresses.push_back(address);
        scheduleSettle();
    }

signals:
    void resolvedHost(MdnsPendingComputer*,QVector<QHostAddress>&);

private:
    // §REVIEW-1224 S3-4：第一次收到位址後等 2 秒，讓同一個解析器收齊 IPv4 與 IPv6；只排一次。
    void scheduleSettle()
    {
        if (m_SettleScheduled || m_Emitted) {
            return;
        }
        m_SettleScheduled = true;
        QTimer::singleShot(2000, this, [this]() {
            m_SettleScheduled = false;
            handleResolvedTimeout();
        });
    }

    void cleanup()
    {
        // Delete our resolver, so we're guaranteed that nothing is referencing m_Server.
        delete m_Resolver;
        m_Resolver = nullptr;

        // Now delete our strong reference that we held on behalf of m_Resolver.
        // The server may be destroyed after we make this call.
        m_Server.reset();
    }

    void resolve()
    {
        // Clean up any existing resolver object and server references
        cleanup();

        // Re-acquire a strong reference if the server still exists.
        m_Server = m_ServerWeak.toStrongRef();
        if (!m_Server) {
            return;
        }

        m_Resolver = new QMdnsEngine::Resolver(m_Server.data(), m_Hostname);
        connect(m_Resolver, &QMdnsEngine::Resolver::resolved,
                this, &MdnsPendingComputer::handleResolvedAddress);
        // 計時從收到第一個位址才開始：這裡就先排的話，第一次詢問掉了、重問才答的主機會少掉晚到的那個位址
    }

    QByteArray m_Hostname;
    uint16_t m_Port;
    QWeakPointer<QMdnsEngine::Server> m_ServerWeak;
    QSharedPointer<QMdnsEngine::Server> m_Server;
    QMdnsEngine::Resolver* m_Resolver;
    QVector<QHostAddress> m_Addresses;
    bool m_SettleScheduled = false;
    bool m_Emitted = false;
};

// §PERF-R3（2026-11-26）：叫醒正在等輪詢間隔的 PcMonitorThread（定義在 computermanager.cpp，
// 那裡才看得到 PcMonitorThread 的完整型別）。不是 PcMonitorThread 就什麼都不做
void computerPollingWakeThread(QThread* thread);

class ComputerPollingEntry
{
public:
    ComputerPollingEntry()
        : m_ActiveThread(nullptr)
    {

    }

    virtual ~ComputerPollingEntry()
    {
        interrupt();

        // interrupt() should have taken care of this
        Q_ASSERT(m_ActiveThread == nullptr);

        for (QThread* thread : std::as_const(m_InactiveList)) {
            thread->wait();
            delete thread;
        }
    }

    bool isActive()
    {
        cleanInactiveList();

        return m_ActiveThread != nullptr;
    }

    // VipleStream §K.X auto-wake fix — let ComputerManager fetch the live
    // PcMonitorThread* so it can call notifyExplicitWake() to interrupt
    // the offline-backoff sleep when the user explicitly clicks "Wake PC"
    // (or otherwise issues a user-initiated wake).  Returns nullptr when
    // no thread is active (e.g. polling stopped).
    QThread* getActiveThread()
    {
        cleanInactiveList();
        return m_ActiveThread;
    }

    void setActiveThread(QThread* thread)
    {
        cleanInactiveList();

        Q_ASSERT(!isActive());
        m_ActiveThread = thread;
    }

    void interrupt()
    {
        cleanInactiveList();

        if (m_ActiveThread != nullptr) {
            // Interrupt the active thread
            m_ActiveThread->requestInterruption();
            // §PERF-R3（2026-11-26）：輪詢執行緒的等待不再切 1 秒一段，要主動叫醒它才會馬上結束
            computerPollingWakeThread(m_ActiveThread);

            // Place it on the inactive list awaiting death
            m_InactiveList.append(m_ActiveThread);

            m_ActiveThread = nullptr;
        }
    }

private:
    void cleanInactiveList()
    {
        QMutableListIterator<QThread*> i(m_InactiveList);

        // Reap any threads that have finished
        while (i.hasNext()) {
            i.next();

            QThread* thread = i.value();
            if (thread->isFinished()) {
                delete thread;
                i.remove();
            }
        }
    }

    QThread* m_ActiveThread;
    QList<QThread*> m_InactiveList;
};

class ComputerManager : public QObject
{
    Q_OBJECT

    friend class DeferredHostDeletionTask;
    friend class PendingAddTask;
    friend class PendingQuitTask;
    friend class PendingPairingTask;
    friend class DelayedFlushThread;

public:
    explicit ComputerManager(StreamingPreferences* prefs);

    virtual ~ComputerManager();

    Q_INVOKABLE void startPolling();

    Q_INVOKABLE void stopPollingAsync();

    Q_INVOKABLE void addNewHostManually(QString address);

    void addNewHost(NvAddress address, bool mdns, QString name = QString(), NvAddress mdnsIpv6Address = NvAddress());

    // §CM-TASK-GATE：等 mDNS 找到的主機處理完，最多等 timeoutMs。main() 在 app.exec() 之後呼叫，理由寫在那裡
    static void waitForMdnsTasks(int timeoutMs);

    QString generatePinString();

    // §REVIEW-1213 U401#1：token 原樣帶回 pairingCompleted，讓 GUI 分得出是哪一次配對的結果
    void pairHost(NvComputer* computer, QString pin, int token = 0);

    void quitRunningApp(NvComputer* computer);

    QVector<NvComputer*> getComputers();

    // VipleStream 2.0 §VR-LAUNCHER：GUI 的 VR 模式改抓 /applist?vr=1（多出 SteamVR Home 這類 vr 類 app）。
    // 模式真的改變時才動作：不清空現有清單（hidden／directLaunch 這些 client 端屬性要靠舊清單依 id 合併），
    // 而是請各輪詢執行緒立刻重抓；世代號讓切換前已發出、切換後才回來的舊模式結果作廢。
    Q_INVOKABLE void setVrAppLists(bool vr);
    bool vrAppLists() const { return m_VrAppLists.load(std::memory_order_acquire); }
    uint32_t appListGeneration() const { return m_AppListGeneration.load(std::memory_order_acquire); }

    // VipleStream §H.4 — return the largest host display mode advertised by any
    // paired computer (Sunshine-based hosts only — NV/GFE servers advertise
    // encoder-capable modes rather than physical display modes).  Used by the
    // global SettingsView to filter the resolution dropdown so the user can't
    // pick a size no paired host can physically deliver.  Returns QSize(0, 0)
    // when no Sunshine host has advertised any DisplayMode yet (skip filter).
    Q_INVOKABLE QSize getMaxHostDisplayMode();

    // §VIPLE-REPORT：回傳第一台線上 VipleStream 主機的伺服器版號（不含主機名稱／IP／UUID）；沒有則空字串
    Q_INVOKABLE QString firstOnlineVipleServerVersion();

    // §REVIEW-1213 H8：呼叫後這台立刻從清單消失（GUI 執行緒同步），物件本身到 ~ComputerManager 才釋放
    void deleteHost(NvComputer* computer);

    void renameHost(NvComputer* computer, QString name);

    void clientSideAttributeUpdated(NvComputer* computer);

    // VipleStream §K.X auto-wake fix — when the user clicks "Wake PC" (or
    // any other explicit user-initiated wake path), ping the matching
    // host's polling thread so it switches back to fast cadence and
    // notices the host coming online quickly.  Without this, an offline
    // host being waked while autoWakeOnLan == false would stay 1-poll-
    // per-60s for up to a minute before showing as Online in the grid.
    // Safe to call with a uuid that has no active thread (no-op).
    void notifyExplicitWake(const QString& uuid);

    // §HOST-ASLEEP：開串流前的確認連不上這台（AppModel::checkHostResponding）。輪詢最多要再等十幾秒才會發現，這裡先標成
    // 離線並通知介面：不標的話，喚醒流程看到的還是「上線」，不送喚醒封包、馬上彈回遊戲清單。
    // 回傳 false＝這段時間已經改走 relay，不算連不上
    bool markHostUnreachable(NvComputer* computer);

    // §REVIEW-1223 U1：使用者確認要和這台重新配對——清掉釘選的憑證（存檔與輪詢中的都清），之後走第一次配對的流程。
    // 主機已經不在清單時回 false
    bool forgetPairing(NvComputer* computer);

    // §HOST-ASLEEP：目前打開的是這台主機的遊戲清單或影片頁（空字串＝沒有）。見 uiactivity.h
    Q_INVOKABLE void setOpenHost(const QString& uuid);

signals:
    void computerStateChanged(NvComputer* computer);

    void pairingCompleted(NvComputer* computer, QString error, int token);

    void computerAddCompleted(QVariant success, QVariant detectedPortBlocking);

    void quitAppCompleted(QVariant error);

private slots:
    void handleAboutToQuit();

    void handleComputerStateChanged(NvComputer* computer);

    void handleMdnsServiceResolved(MdnsPendingComputer* computer, QVector<QHostAddress>& addresses);

private:
    void saveHosts();

    void saveHost(NvComputer* computer);

    QHostAddress getBestGlobalAddressV6(QVector<QHostAddress>& addresses);

    void startPollingComputer(NvComputer* computer);

    // §REVIEW-1213 H8：computer 還在 m_KnownHosts 裡嗎（只比指標，不解參考）
    bool isKnownHost(const NvComputer* computer);

    StreamingPreferences* m_Prefs;
    std::atomic<bool> m_VrAppLists {false};             // §VR-LAUNCHER：GUI 執行緒寫、輪詢執行緒讀
    std::atomic<uint32_t> m_AppListGeneration {0};      // 每次切換模式 +1
    int m_PollingRef;
    QReadWriteLock m_Lock;
    QMap<QString, NvComputer*> m_KnownHosts;
    QVector<NvComputer*> m_DeletedHosts;  // §REVIEW-1213 H8：已刪除、等解構才釋放（m_Lock 保護）
    QMap<QString, ComputerPollingEntry*> m_PollEntries;
    // §CM-TASK-GATE：已刪除的主機留下的輪詢 entry（m_Lock 保護）。DeferredHostDeletionTask 開始時領走；解構時還沒被領走的由解構子收
    QVector<ComputerPollingEntry*> m_DeletedPollEntries;
    // §CM-TASK-GATE：執行緒池上的工作碰這個物件、或碰它管的 NvComputer 之前都要先過這道門，規則見 taskgate.h
    const std::shared_ptr<TaskGate> m_TaskGate = std::make_shared<TaskGate>();
    QHash<QString, NvComputer> m_LastSerializedHosts; // Protected by m_DelayedFlushMutex
    QSharedPointer<QMdnsEngine::Server> m_MdnsServer;
    QMdnsEngine::Browser* m_MdnsBrowser;
    QVector<MdnsPendingComputer*> m_PendingResolution;
    CompatFetcher m_CompatFetcher;
    DelayedFlushThread* m_DelayedFlushThread;
    QMutex m_DelayedFlushMutex; // Lock ordering: Must never be acquired while holding NvComputer lock
    QWaitCondition m_DelayedFlushCondition;
    bool m_NeedsDelayedFlush;
};
