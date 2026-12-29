#include "appmodel.h"
#include "backend/appfilter.h"
#include "backend/identitymanager.h"
#include "backend/tailscalehostpunch.h"
#include "backend/vrhosthold.h"

#include <Limelight.h>  // VipleVr.h：§VR-LAUNCHER 的 PCVR 能力位元

// VipleStream H.4 v1.2.119: poll-loop in requestSteamSwitch needs these.
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMetaObject>
#include <QNetworkProxy>
#include <QPointer>
#include <QSettings>
#include <QTcpSocket>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#include <atomic>

AppModel::AppModel(QObject *parent)
    : QAbstractListModel(parent)
{
    connect(&m_BoxArtManager, &BoxArtManager::boxArtLoadComplete,
            this, &AppModel::handleBoxArtLoaded);
}

void AppModel::initialize(ComputerManager* computerManager, int computerIndex, bool showHiddenGames,
                          bool vrOnly, bool unifiedList, bool videoShortcut)
{
    m_ComputerManager = computerManager;
    connect(m_ComputerManager, &ComputerManager::computerStateChanged,
            this, &AppModel::handleComputerStateChanged);

    Q_ASSERT(computerIndex < m_ComputerManager->getComputers().count());
    m_Computer = m_ComputerManager->getComputers().at(computerIndex);
    m_ShowHiddenGames = showHiddenGames;
    // §VR-UNIFY：融合清單列出平面＋VR。vrOnly 留著是為了非頭盔的舊呼叫；兩邊同時為真時以融合為準
    m_Unified = unifiedList;
    m_ShowVideo = unifiedList && videoShortcut;
    m_VrOnly = vrOnly && !unifiedList;
    QVector<NvApp> appList;
    {
        // §REVIEW-1104：polling 會整份換掉 appList 與 currentGameId，複製時要拿 NvComputer::lock
        QReadLocker lock(&m_Computer->lock);
        m_CurrentGameId = m_Computer->currentGameId;
        m_LastKnownPeerIsViple = m_Computer->isVipleStreamPeer;
        appList = m_Computer->appList;
    }

    updateAppList(appList);
}

QVariantMap AppModel::vrLaunchTarget()
{
    // 先複製一份再放鎖（同 NvComputer::getActiveAddressReachability()）；不在線上時留著空的 NvAddress
    NvAddress active;
    QString uuid, name;
    uint16_t httpsPort = 0;
    QSslCertificate serverCert;
    {
        QReadLocker lock(&m_Computer->lock);
        if (m_Computer->state == NvComputer::CS_ONLINE) {
            active = m_Computer->activeAddress;
            httpsPort = m_Computer->activeHttpsPort;
            serverCert = m_Computer->serverCert;
        }
        uuid = m_Computer->uuid;
        name = m_Computer->name;
    }
    // §TS-RELAY：開場檢查發現 VPN 走中繼時，要請這台主機也對我們打洞（已配對才打得到的 HTTPS 端點）
    TailscaleHostPunch::setTarget(active, httpsPort, serverCert);
    // §VR-HOST-ACTION：VR 場次被主機上的 Steam 對話框擋住時，VR 介面拿這台主機查 /viplevrhold、取消
    VrHostHold::setTarget(active, httpsPort, serverCert);

    QVariantMap target;
    target[QStringLiteral("address")] = active.isNull() ? QString() : active.toString();
    target[QStringLiteral("host")] = active.isNull() ? QString() : active.address();
    target[QStringLiteral("port")] = active.isNull() ? 0 : static_cast<int>(active.port());
    // §VIDEO-HOST-SCOPE（2026-12-01）：從這台主機的 app 清單開影片頁時，影片頁用它直接鎖在這台主機
    target[QStringLiteral("uuid")] = uuid;
    target[QStringLiteral("name")] = name;
    return target;
}

QString AppModel::vrUnavailableReason()
{
    QReadLocker lock(&m_Computer->lock);
    if (!(m_Computer->vipleStreamVr & VIPLE_VR_SERVER_CAP_PCVR) ||
            m_Computer->vipleStreamVrProto < VIPLE_VR_PROTO_VERSION) {
        return tr("%1 doesn't offer VR streaming. It needs VipleStream Server 2.0 or later with PCVR enabled.")
                .arg(m_Computer->name);
    }
    if (m_Computer->onlineViaRelay) {
        return tr("%1 is only reachable through the relay. VR streaming needs a direct connection.")
                .arg(m_Computer->name);
    }
    if (m_Computer->state != NvComputer::CS_ONLINE || m_Computer->activeAddress.isNull()) {
        return tr("%1 is offline.").arg(m_Computer->name);
    }
    return QString();
}

int AppModel::appIdAt(int index) const
{
    return index >= 0 && index < m_VisibleApps.count() ? m_VisibleApps.at(index).id : 0;
}

QString AppModel::hostUuid() const
{
    QReadLocker lock(&m_Computer->lock);
    return m_Computer->uuid;
}

int AppModel::hostLostState() const
{
    QReadLocker lock(&m_Computer->lock);
    if (m_Computer->state == NvComputer::CS_OFFLINE) {
        return 1;
    }
    return m_Computer->pairState == NvComputer::PS_NOT_PAIRED ? 2 : 0;
}

int AppModel::checkHostResponding()
{
    NvAddress address;
    uint16_t port = 0;
    {
        QReadLocker lock(&m_Computer->lock);
        // 只能走 relay 的主機本來就直連不到
        if (m_Computer->onlineViaRelay || m_Computer->activeAddress.isNull()) {
            return 0;
        }
        address = m_Computer->activeAddress;
        port = m_Computer->activeHttpsPort != 0 ? m_Computer->activeHttpsPort : address.port();
    }

    static int s_LastToken = 0;
    const int token = ++s_LastToken;
    QPointer<AppModel> self(this);
    QThreadPool::globalInstance()->start([self, token, address, port]() {
        // 只做 TCP 連線，不做 TLS 與 /serverinfo：睡著的主機連 SYN 都不會回，這樣就分得出來，而且只花一趟往返
        QElapsedTimer total;
        total.start();
        bool ok = false;
        for (int attempt = 0; attempt < 2 && !ok; attempt++) {
            QElapsedTimer thisTry;
            thisTry.start();
            QTcpSocket socket;
            socket.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));  // 同 NvHTTP
            socket.connectToHost(address.address(), port);
            ok = socket.waitForConnected(2000);
            socket.abort();
            if (!ok && attempt == 0 && thisTry.elapsed() < 700) {
                // 馬上就失敗（換基地台的瞬間沒有路由）：隔一下再試，不要兩次都落在同一個空檔
                QThread::msleep(700);
            }
        }
        const qint64 elapsedMs = total.elapsed();
        QMetaObject::invokeMethod(qApp, [self, token, address, ok, elapsedMs]() {
            if (self) {
                self->hostCheckDone(token, address, ok, elapsedMs);
            }
        }, Qt::QueuedConnection);
    });
    return token;
}

void AppModel::hostCheckDone(int token, const NvAddress& checked, bool responding, qint64 elapsedMs)
{
    QString name;
    bool moved;
    {
        QReadLocker lock(&m_Computer->lock);
        name = m_Computer->name;
        // 確認的這幾秒裡輪詢換到別的位址（回到區網、離開區網）：剛剛試的已經不是要連的那一個
        moved = m_Computer->state == NvComputer::CS_ONLINE && !(m_Computer->activeAddress == checked);
    }
    qInfo().noquote() << "[VIPLE-UI-HOST] check before launch host=" + name << (responding ? "answered" : "no answer")
                      << "ms=" + QString::number(elapsedMs) << (!responding && moved ? "(address changed meanwhile)" : "");
    if (!responding && (moved || !m_ComputerManager->markHostUnreachable(m_Computer))) {
        responding = true;
    }
    emit hostCheckFinished(token, responding);
}

int AppModel::getRunningAppId()
{
    return m_CurrentGameId;
}

QString AppModel::getRunningAppName()
{
    if (m_CurrentGameId != 0) {
        for (int i = 0; i < m_AllApps.count(); i++) {
            if (m_AllApps[i].id == m_CurrentGameId) {
                return m_AllApps[i].name;
            }
        }
    }

    return nullptr;
}

Session* AppModel::createSessionForApp(int appIndex, bool takeover)
{
    Q_ASSERT(appIndex < m_VisibleApps.count());
    NvApp app = m_VisibleApps.at(appIndex);
    // §VR-UNIFY：Video 不走平面串流
    if (app.id == kVideoShortcutId) {
        return nullptr;
    }

    return new Session(m_Computer, app, nullptr, takeover);
}

QString AppModel::getSessionOwnerUuid()
{
    // §REVIEW-1104：sessionOwnerUuid 在 polling 寫鎖裡被換掉，不能在沒拿鎖時複製 QString
    QReadLocker lock(&m_Computer->lock);
    return m_Computer->sessionOwnerUuid;
}

QString AppModel::getSessionOwnerName()
{
    // §REVIEW-1104：sessionOwnerName 在 polling 寫鎖裡被換掉，不能在沒拿鎖時複製 QString
    QReadLocker lock(&m_Computer->lock);
    return m_Computer->sessionOwnerName;
}

bool AppModel::isSessionOwnedByCaller()
{
    QReadLocker lock(&m_Computer->lock);
    return m_Computer->sessionOwnedByCaller;
}

QString AppModel::getLocalUniqueId()
{
    return IdentityManager::get()->getUniqueId();
}

int AppModel::getDirectLaunchAppIndex()
{
    for (int i = 0; i < m_VisibleApps.count(); i++) {
        // §VR-UNIFY：Video 不是 host 的 app，不能當直接啟動
        if (m_VisibleApps[i].id == kVideoShortcutId) {
            continue;
        }
        if (m_VisibleApps[i].directLaunch) {
            return i;
        }
    }

    return -1;
}

int AppModel::desktopAppIndex() const
{
    int sameName = -1;
    for (int i = 0; i < m_VisibleApps.count(); i++) {
        const NvApp& app = m_VisibleApps[i];
        if (app.id == kVideoShortcutId || app.name != QLatin1String("Desktop")) {
            continue;
        }
        // 手寫的 Desktop（apps.json，source 是空的）優先；同名的 Steam 遊戲只在沒有手寫的時候才用
        if (app.source.isEmpty()) {
            return i;
        }
        if (sameName < 0) {
            sameName = i;
        }
    }
    return sameName;
}

int AppModel::indexForAppId(int appId) const
{
    if (appId == 0) {
        return -1;
    }
    for (int i = 0; i < m_VisibleApps.count(); i++) {
        if (m_VisibleApps[i].id == appId) {
            return i;
        }
    }
    return -1;
}

int AppModel::appCount() const
{
    return m_VisibleApps.count();
}

int AppModel::featuredAppIndex() const
{
    // Prefer a currently-running game — that's the one the user is
    // resuming / actively streaming.
    // §VR-UNIFY：Video 釘在前面，但不能變成 Hero（它沒在跑、也不是 direct launch）
    if (m_CurrentGameId != 0) {
        for (int i = 0; i < m_VisibleApps.count(); ++i) {
            if (m_VisibleApps[i].id != kVideoShortcutId && m_VisibleApps[i].id == m_CurrentGameId) {
                return i;
            }
        }
    }
    // Otherwise the direct-launch app if the user pinned one.
    for (int i = 0; i < m_VisibleApps.count(); ++i) {
        if (m_VisibleApps[i].id != kVideoShortcutId && m_VisibleApps[i].directLaunch) {
            return i;
        }
    }
    for (int i = 0; i < m_VisibleApps.count(); ++i) {
        if (m_VisibleApps[i].id != kVideoShortcutId) {
            return i;
        }
    }
    return -1;
}

QString AppModel::launchChoiceKey(int appId) const
{
    QString uuid;
    if (m_Computer != nullptr) {
        QReadLocker lock(&m_Computer->lock);
        uuid = m_Computer->uuid;
    }
    return QStringLiteral("vrUnifyLaunch/%1/%2").arg(uuid, QString::number(appId));
}

QString AppModel::launchChoice(int appId) const
{
    if (appId == 0 || appId == kVideoShortcutId) {
        return QString();
    }
    const QString choice = QSettings().value(launchChoiceKey(appId)).toString();
    if (choice == QLatin1String("vr") || choice == QLatin1String("desktop")) {
        return choice;
    }
    return QString();
}

void AppModel::setLaunchChoice(int appId, const QString& choice)
{
    if (appId == 0 || appId == kVideoShortcutId) {
        return;
    }
    if (choice != QLatin1String("vr") && choice != QLatin1String("desktop")) {
        return;
    }
    QSettings().setValue(launchChoiceKey(appId), choice);
}

void AppModel::noteRunningMode(int appId, bool vr)
{
    if (appId == 0 || appId == kVideoShortcutId) {
        return;
    }
    m_NotedAppId = appId;
    m_NotedVr = vr;
    m_NotedValid = true;
}

int AppModel::notedRunningMode(int appId) const
{
    // server 還沒把 currentGameId 報成這款時，分不出是不是我們開的那一場，請呼叫端再問
    if (!m_NotedValid || m_NotedAppId != appId || m_CurrentGameId != appId) {
        return -1;
    }
    return m_NotedVr ? 1 : 0;
}

// ── app 選單過濾器（規則見 docs/specs/app_filter.md，判斷在 backend/appfilter.h）──

int AppModel::shownCount() const
{
    int count = 0;
    for (const NvApp& app : std::as_const(m_VisibleApps)) {
        // Video 是頭盔融合清單的捷徑，不是主機上的 app，不算進「12／86」
        if (app.id != kVideoShortcutId) {
            count++;
        }
    }
    return count;
}

bool AppModel::filterActive() const
{
    return m_FilterTab != QLatin1String("all") || !AppFilter::normalize(m_FilterText).isEmpty();
}

void AppModel::setVrAvailable(bool available)
{
    if (m_VrAvailable == available) {
        return;
    }
    m_VrAvailable = available;
    refreshFilterMeta(poolApps(m_AllApps));
    emit filterChanged();
}

QString AppModel::filterTabKey() const
{
    QString uuid;
    if (m_Computer != nullptr) {
        QReadLocker lock(&m_Computer->lock);
        uuid = m_Computer->uuid;
    }
    return QStringLiteral("appFilterTab/%1").arg(uuid);
}

QString AppModel::rememberedFilterTab() const
{
    const QString stored = QSettings().value(filterTabKey()).toString();
    return AppFilter::isRememberedTab(stored) ? stored : QStringLiteral("all");
}

bool AppModel::passesFilter(const NvApp& app, int runningId, const QString& normalizedQuery, qint64 nowSecs) const
{
    // 執行中的 app 每個分頁都看得到（分頁這關放行）；有搜尋字時照名稱比對，不例外
    const bool tabPasses = (runningId != 0 && app.id == runningId) ||
        AppFilter::matchesTab(m_FilterTab,
                              AppFilter::Item{app.effectiveVrKind(), app.source, app.lastPlayed, app.playtimeMinutes},
                              nowSecs);
    if (!tabPasses) {
        return false;
    }
    // 名稱與每個別名各自比對（同一個欄位命中全部詞才算），正規化結果走快取
    return AppFilter::matchesNormalizedFields(searchFieldsFor(app).normalizedFields, normalizedQuery);
}

AppFilter::CachedSearchFields AppModel::searchFieldsFor(const NvApp& app) const
{
    const auto it = m_SearchCache.constFind(app.id);
    if (it != m_SearchCache.constEnd() && it.value().name == app.name && it.value().aliases == app.aliases) {
        return it.value();
    }
    AppFilter::CachedSearchFields entry = AppFilter::makeCachedSearchFields(app.name, app.aliases);
    m_SearchCache.insert(app.id, entry);
    return entry;
}

bool AppModel::showVideoShortcut() const
{
    // 融合清單的 Video 捷徑只在「全部」分頁、沒有搜尋字時出現（Desktop 照一般項目判斷）
    return m_ShowVideo && m_FilterTab == QLatin1String("all") && AppFilter::normalize(m_FilterText).isEmpty();
}

void AppModel::refreshFilterMeta(const QVector<NvApp>& pool)
{
    m_TotalCount = pool.size();
    if (pool.size() >= 12) {
        m_FilterBarSeen = true;
    }

    QVector<AppFilter::Item> items;
    items.reserve(pool.size());
    for (const NvApp& app : pool) {
        items.append(AppFilter::Item{app.effectiveVrKind(), app.source, app.lastPlayed, app.playtimeMinutes});
    }
    const QStringList current = AppFilter::visibleTabs(items, m_VrAvailable,
                                                       QDateTime::currentDateTimeUtc().toSecsSinceEpoch());
    // 頁面開著時分頁只增不減：舊的和這次算出來的一起留，以固定的分頁順序輸出
    QStringList merged;
    for (const QString& tab : AppFilter::allTabKeys()) {
        if (m_FilterTabs.contains(tab) || current.contains(tab)) {
            merged.append(tab);
        }
    }
    m_FilterTabs = merged;
    if (!m_FilterTabs.contains(m_FilterTab)) {
        m_FilterTab = QStringLiteral("all");
    }
}

void AppModel::applyFilter(const QString& tab, const QString& text, bool saveRemembered)
{
    const QVector<NvApp> pool = poolApps(m_AllApps);
    refreshFilterMeta(pool);

    const QString cleanTab = AppFilter::allTabKeys().contains(tab) && m_FilterTabs.contains(tab)
        ? tab : QStringLiteral("all");
    if (cleanTab == m_FilterTab && text == m_FilterText) {
        // 分頁或總數可能剛算過新的，通知一次讓畫面跟著更新（不重算清單）
        emit filterChanged();
        return;
    }
    m_FilterTab = cleanTab;
    m_FilterText = text;
    if (saveRemembered && AppFilter::isRememberedTab(cleanTab)) {
        QSettings().setValue(filterTabKey(), cleanTab);
    }

    QVector<NvApp> desired = selectFromPool(pool, false, m_CurrentGameId);
    applyPerHostDirectLaunchDesktop(desired);
    if (m_Unified) {
        pinUnifiedShortcuts(desired, showVideoShortcut());
    }
    beginResetModel();
    m_VisibleApps = desired;
    endResetModel();
    emit filterChanged();
}

void AppModel::setFilter(const QString& tab, const QString& text)
{
    applyFilter(tab, text, true);
}

void AppModel::clearFilter()
{
    applyFilter(QStringLiteral("all"), QString(), true);
}

void AppModel::applyRememberedTab()
{
    refreshFilterMeta(poolApps(m_AllApps));
    const QString tab = AppFilter::rememberedTabOrAll(rememberedFilterTab(), m_FilterTabs);
    // 套用記住的分頁不寫存檔：這次沒出現而改用 all 時，原本記住的值要留著
    applyFilter(tab, m_FilterText, false);
}

QString AppModel::nameAt(int index) const
{
    if (index < 0 || index >= m_VisibleApps.count()) {
        return QString();
    }
    return m_VisibleApps[index].name;
}

int AppModel::rowCount(const QModelIndex &parent) const
{
    // For list models only the root node (an invalid parent) should return the list's size. For all
    // other (valid) parents, rowCount() should return 0 so that it does not become a tree model.
    if (parent.isValid())
        return 0;

    return m_VisibleApps.count();
}

QVariant AppModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid())
        return QVariant();

    Q_ASSERT(index.row() < m_VisibleApps.count());
    NvApp app = m_VisibleApps.at(index.row());

    switch (role)
    {
    case NameRole:
        return app.name;
    case RunningRole:
        // §VR-UNIFY：Video 不會在 host 上「正在執行」
        if (app.id == kVideoShortcutId) {
            return false;
        }
        // §REVIEW-1215 R052：currentGameId 由輪詢執行緒在寫鎖內更新，在讀鎖內讀。不能改讀 m_CurrentGameId：
        // handleComputerStateChanged 是先發 dataChanged 才更新它，這裡會讀到舊值、「執行中」標記慢一拍
        {
            QReadLocker lock(&m_Computer->lock);
            return m_Computer->currentGameId == app.id;
        }
    case BoxArtRole:
        // §VR-UNIFY：Video 不是 host 的 app，不跟 host 要封面
        if (app.id == kVideoShortcutId) {
            return QUrl(QStringLiteral("qrc:/res/no_app_image.png"));
        }
        // FIXME: const-correctness
        return const_cast<BoxArtManager&>(m_BoxArtManager).loadBoxArt(m_Computer, app);
    case HiddenRole:
        return app.hidden;
    case AppIdRole:
        return app.id;
    case DirectLaunchRole:
        return app.directLaunch;
    case AppCollectorGameRole:
        return app.isAppCollectorGame;
    case VrKindRole:
        return app.effectiveVrKind();
    case VideoShortcutRole:
        return app.id == kVideoShortcutId;
    case SourceRole:
        return app.source;
    default:
        return QVariant();
    }
}

QHash<int, QByteArray> AppModel::roleNames() const
{
    QHash<int, QByteArray> names;

    names[NameRole] = "name";
    names[RunningRole] = "running";
    names[BoxArtRole] = "boxart";
    names[HiddenRole] = "hidden";
    names[AppIdRole] = "appid";
    names[DirectLaunchRole] = "directLaunch";
    names[AppCollectorGameRole] = "appCollectorGame";
    names[VrKindRole] = "vrKind";
    names[VideoShortcutRole] = "videoShortcut";
    names[SourceRole] = "source";

    return names;
}

void AppModel::quitRunningApp()
{
    m_ComputerManager->quitRunningApp(m_Computer);
}

bool AppModel::isAppCurrentlyVisible(const NvApp& app)
{
    for (const NvApp& visibleApp : std::as_const(m_VisibleApps)) {
        if (app.id == visibleApp.id) {
            return true;
        }
    }

    return false;
}

QVector<NvApp> AppModel::poolApps(const QVector<NvApp>& appList)
{
    QVector<NvApp> pool;

    for (const NvApp& app : appList) {
        // §VR-LAUNCHER：舊的 VR 模式只列 VR app。§VR-UNIFY 的融合清單 m_VrOnly 是 false，平面跟 VR 都留著
        if (m_VrOnly && !app.isVr) {
            continue;
        }

        // §VR-UNIFY（使用者 2026-11-28：「Network Test隱藏」）：融合清單不列「VR Network Test」。它是設定頁「測試網路」用的
        // 內部項目（host 播預錄片段，不是遊戲）；測試流程用名稱直接啟動（NetBench::appName()，vrnetbench.h），不靠這份清單。
        // 名稱與 server 的 process.cpp 是同一個字面值。舊的 VR 模式清單（非融合）照舊列出。
        if (m_Unified && app.isVr && app.name == QLatin1String("VR Network Test")) {
            continue;
        }

        // Don't immediately hide games that were previously visible. This
        // allows users to easily uncheck the "Hide App" checkbox if they
        // check it by mistake.
        if (m_ShowHiddenGames || !app.hidden || isAppCurrentlyVisible(app)) {
            pool.append(app);
        }
    }

    return pool;
}

QVector<NvApp> AppModel::selectFromPool(const QVector<NvApp>& pool, bool retainCurrentlyVisible, int runningId)
{
    const QString normalizedQuery = AppFilter::normalize(m_FilterText);
    const qint64 nowSecs = QDateTime::currentDateTimeUtc().toSecsSinceEpoch();
    QVector<NvApp> selected;
    for (const NvApp& app : pool) {
        // 背景更新時目前看得到的項目留著，不因為遊玩時間之類的欄位變了就從畫面上消失（選取與捲動不可以跳）；
        // 使用者改過濾時 retainCurrentlyVisible 是 false，照新條件整份重算
        if (passesFilter(app, runningId, normalizedQuery, nowSecs) ||
                (retainCurrentlyVisible && isAppCurrentlyVisible(app))) {
            selected.append(app);
        }
    }
    return selected;
}

QVector<NvApp> AppModel::getVisibleApps(const QVector<NvApp>& appList, int runningId)
{
    return selectFromPool(poolApps(appList), true, runningId);
}

void AppModel::applyPerHostDirectLaunchDesktop(QVector<NvApp>& apps) const
{
    bool perHostDirectLaunchDesktop;
    {
        QReadLocker lock(&m_Computer->lock);
        perHostDirectLaunchDesktop = m_Computer->directLaunchDesktop;
    }
    if (!perHostDirectLaunchDesktop) {
        return;
    }
    int desktopIndex = -1;
    for (int i = 0; i < apps.count(); i++) {
        if (apps[i].name == QStringLiteral("Desktop")) {
            desktopIndex = i;
            break;
        }
    }
    // §REVIEW-1104：找得到 Desktop 才只留它的 directLaunch，否則排在前面的其他 directLaunch 會先被啟動
    if (desktopIndex >= 0) {
        for (int i = 0; i < apps.count(); i++) {
            apps[i].directLaunch = (i == desktopIndex);
        }
    }
}

void AppModel::updateAppList(QVector<NvApp> newList, int runningId)
{
    if (runningId < 0) {
        runningId = m_CurrentGameId;
    }
    m_AllApps = newList;

    // 搜尋正規化快取只留目前清單裡的 app id（主機移除的遊戲不留殘影）
    {
        QSet<int> presentIds;
        presentIds.reserve(newList.size());
        for (const NvApp& app : newList) {
            presentIds.insert(app.id);
        }
        for (auto it = m_SearchCache.begin(); it != m_SearchCache.end();) {
            if (presentIds.contains(it.key())) {
                ++it;
            } else {
                it = m_SearchCache.erase(it);
            }
        }
    }

    // 分頁與數量先用套過隱藏的項目算（要趁 m_VisibleApps 還沒改，用它判斷「目前看得到」才準）
    refreshFilterMeta(poolApps(newList));
    // 背景更新：目前看得到的項目留著，只是不再符合過濾的不要移走；順序維持 pool 的順序，後面的 assert 才成立
    QVector<NvApp> newVisibleList = getVisibleApps(newList, runningId);

    // VipleStream — per-host「點 host tile 直接串流 Desktop，跳過 applist」開關。
    // 若該 host 啟用 directLaunchDesktop，將名為 "Desktop" 的 app（Sunshine/
    // VipleStream apps.json 固定英文字面）動態標成 directLaunch=true。
    // 套在 newVisibleList 上而非 m_VisibleApps，這樣後面的 diff loop 用同一份
    // 旗標狀態跑 equality check，不會誤觸 spurious dataChanged。
    // 設定為 OFF 時不套用，下次更新自動消失（不污染 NvApp 的持久化）。
    applyPerHostDirectLaunchDesktop(newVisibleList);

    // §VR-UNIFY：融合清單把 Desktop、Video 釘在最前面。插入排序不會重排既有項目，
    // 而且後面的 Q_ASSERT 要求順序跟 appLessThan 一樣，所以這條路不走那個迴圈。
    // 非頭盔（m_Unified 為假）維持下面的原路徑。
    if (m_Unified) {
        pinUnifiedShortcuts(newVisibleList, showVideoShortcut());
        applyUnifiedVisibleList(newVisibleList);
        emit filterChanged();
        return;
    }

    // Process removals and updates first
    for (int i = 0; i < m_VisibleApps.count(); i++) {
        const NvApp& existingApp = m_VisibleApps.at(i);

        bool found = false;
        for (const NvApp& newApp : std::as_const(newVisibleList)) {
            if (existingApp.id == newApp.id) {
                // If the data changed, update it in our list
                if (existingApp != newApp) {
                    m_VisibleApps.replace(i, newApp);
                    emit dataChanged(createIndex(i, 0), createIndex(i, 0));
                }

                found = true;
                break;
            }
        }

        if (!found) {
            beginRemoveRows(QModelIndex(), i, i);
            m_VisibleApps.removeAt(i);
            endRemoveRows();
            i--;
        }
    }

    // Process additions now.
    //
    // VipleStream H Phase 2: AppModel runs its own insertion-sort here
    // to build m_VisibleApps one app at a time. The comparator MUST
    // match NvComputer::sortAppList()'s — otherwise the "pre-sorted"
    // appList handed to us gets re-sorted back to the upstream
    // alphabetical-only order, defeating the source/playtime-based
    // ordering. Phase 2.2 centralises this as NvComputer::appLessThan
    // so both call sites use identical rules (including the current
    // AppSortMode preference at call time).
    for (const NvApp& newApp : std::as_const(newVisibleList)) {
        int insertionIndex = m_VisibleApps.size();
        bool found = false;

        for (int i = 0; i < m_VisibleApps.count(); i++) {
            const NvApp& existingApp = m_VisibleApps.at(i);

            if (existingApp.id == newApp.id) {
                found = true;
                break;
            }
            else if (NvComputer::appLessThan(newApp, existingApp)) {
                insertionIndex = i;
                break;
            }
        }

        if (!found) {
            beginInsertRows(QModelIndex(), insertionIndex, insertionIndex);
            m_VisibleApps.insert(insertionIndex, newApp);
            endInsertRows();
        }
    }

    Q_ASSERT(newVisibleList == m_VisibleApps);
    emit filterChanged();
}

void AppModel::pinUnifiedShortcuts(QVector<NvApp>& apps, bool showVideo)
{
    NvApp desktop;
    NvApp video;
    bool hasDesktop = false;
    bool hasVideo = false;
    QVector<NvApp> rest;
    rest.reserve(apps.size());
    for (const NvApp& app : apps) {
        if (app.id == kVideoShortcutId) {
            video = app;
            hasVideo = true;
            continue;
        }
        // 手寫的 Desktop（apps.json，source 是空的）才釘。同名的 Steam 遊戲留在原本的排序裡
        if (!hasDesktop && app.source.isEmpty() && app.name == QLatin1String("Desktop")) {
            desktop = app;
            hasDesktop = true;
            continue;
        }
        rest.append(app);
    }

    QVector<NvApp> pinned;
    pinned.reserve(apps.size() + 1);
    if (hasDesktop) {
        pinned.append(desktop);
    }
    if (showVideo) {
        if (!hasVideo) {
            video.id = kVideoShortcutId;
            video.name = QStringLiteral("Video");
        }
        pinned.append(video);
    }
    for (const NvApp& app : rest) {
        pinned.append(app);
    }
    apps = pinned;
}

void AppModel::applyUnifiedVisibleList(const QVector<NvApp>& desired)
{
    if (desired.size() == m_VisibleApps.size()) {
        bool sameOrder = true;
        for (int i = 0; i < desired.size(); ++i) {
            if (desired.at(i).id != m_VisibleApps.at(i).id) {
                sameOrder = false;
                break;
            }
        }
        if (sameOrder) {
            for (int i = 0; i < desired.size(); ++i) {
                if (m_VisibleApps.at(i) != desired.at(i)) {
                    m_VisibleApps.replace(i, desired.at(i));
                    emit dataChanged(createIndex(i, 0), createIndex(i, 0));
                }
            }
            return;
        }
    }

    beginResetModel();
    m_VisibleApps = desired;
    endResetModel();
}

void AppModel::setAppHidden(int appIndex, bool hidden)
{
    Q_ASSERT(appIndex < m_VisibleApps.count());
    int appId = m_VisibleApps.at(appIndex).id;
    // §VR-UNIFY：Video 不是 host 的 app，不能隱藏
    if (appId == kVideoShortcutId) {
        return;
    }

    {
        QWriteLocker lock(&m_Computer->lock);

        for (NvApp& app : m_Computer->appList) {
            if (app.id == appId) {
                app.hidden = hidden;
                break;
            }
        }
    }

    m_ComputerManager->clientSideAttributeUpdated(m_Computer);
}

void AppModel::setAppDirectLaunch(int appIndex, bool directLaunch)
{
    Q_ASSERT(appIndex < m_VisibleApps.count());
    int appId = m_VisibleApps.at(appIndex).id;
    // §VR-UNIFY：Video 不能設成直接啟動
    if (appId == kVideoShortcutId) {
        return;
    }

    {
        QWriteLocker lock(&m_Computer->lock);

        for (NvApp& app : m_Computer->appList) {
            if (directLaunch) {
                // We must clear direct launch from all other apps
                // to set it on the new app.
                app.directLaunch = app.id == appId;
            }
            else if (app.id == appId) {
                // If we're clearing direct launch, we're done once we
                // find our matching app ID.
                app.directLaunch = false;
                break;
            }
        }
    }

    m_ComputerManager->clientSideAttributeUpdated(m_Computer);
}

void AppModel::handleComputerStateChanged(NvComputer* computer)
{
    // Ignore updates for computers that aren't ours
    if (computer != m_Computer) {
        return;
    }

    // VipleStream H.4: detect isVipleStreamPeer flips so QML can re-run
    // its Steam-profile-dropdown populate when the first /serverinfo
    // poll arrives after AppView's initial Component.onCompleted has
    // already given up.  Read under the same lock the rest of the
    // ASSIGN_IF_CHANGED path uses inside NvComputer::update.
    // §REVIEW-1213 M19：原本在讀鎖內 emit。AppView 的 Connections 是直接連線，會同步跑 populate() →
    // peerSupportsSteamProfiles()（再拿同一把讀鎖）→ refreshSteamProfiles()（同步 HTTPS，最多 5 秒）。
    // 輪詢執行緒這時排隊等寫鎖，QReadWriteLock 會讓重入的讀鎖排到寫鎖後面＝GUI 永久死結。鎖內只複製，出鎖再 emit
    bool peerFlipped = false;
    {
        QReadLocker lock(&m_Computer->lock);
        bool nowIsViple = m_Computer->isVipleStreamPeer;
        if (nowIsViple != m_LastKnownPeerIsViple) {
            m_LastKnownPeerIsViple = nowIsViple;
            qInfo() << "[H.4] isVipleStreamPeer changed for"
                    << m_Computer->name << "→" << nowIsViple;
            peerFlipped = true;
        }
    }
    if (peerFlipped) {
        emit peerIsVipleChanged();
    }

    // §REVIEW-1104：appList、currentGameId、state、pairState 會被輪詢改掉，先在鎖內複製再比，避免隱式共享交錯
    NvComputer::ComputerState state;
    NvComputer::PairState pairState;
    QVector<NvApp> appList;
    int currentGameId;
    {
        QReadLocker lock(&m_Computer->lock);
        state = m_Computer->state;
        pairState = m_Computer->pairState;
        appList = m_Computer->appList;
        currentGameId = m_Computer->currentGameId;
    }

    // If the computer has gone offline or we've been unpaired,
    // signal the UI so we can go back to the PC view.
    if (state == NvComputer::CS_OFFLINE ||
            pairState == NvComputer::PS_NOT_PAIRED) {
        emit computerLost(state == NvComputer::CS_OFFLINE);
        return;
    }

    // First, process additions/removals from the app list. This
    // is required because the new game may now be running, so
    // we can't check that first.
    if (appList != m_AllApps) {
        updateAppList(appList, currentGameId);
    }
    else if (filterActive() && currentGameId != m_CurrentGameId) {
        // 過濾中執行中的 app 換了：清單沒變也要重算一次，把它補進來（分頁這關放行，搜尋字照樣比對）
        updateAppList(m_AllApps, currentGameId);
    }

    // Finally, process changes to the active app
    if (currentGameId != m_CurrentGameId) {
        // §VR-UNIFY：記下來的「這次用 VR 還是虛擬螢幕開」只在 currentGameId 離開那一款時清掉
        // （含變成 0）。啟動後 server 還沒回報、currentGameId 仍是 0 時不要清。
        if (m_NotedValid && m_CurrentGameId == m_NotedAppId && currentGameId != m_NotedAppId) {
            m_NotedValid = false;
        }

        // First, invalidate the running state of newly running game
        for (int i = 0; i < m_VisibleApps.count(); i++) {
            if (m_VisibleApps[i].id == currentGameId) {
                emit dataChanged(createIndex(i, 0),
                                 createIndex(i, 0),
                                 QVector<int>() << RunningRole);
                break;
            }
        }

        // Next, invalidate the running state of the old game (if it exists)
        if (m_CurrentGameId != 0) {
            for (int i = 0; i < m_VisibleApps.count(); i++) {
                if (m_VisibleApps[i].id == m_CurrentGameId) {
                    emit dataChanged(createIndex(i, 0),
                                     createIndex(i, 0),
                                     QVector<int>() << RunningRole);
                    break;
                }
            }
        }

        // Now update our internal state
        m_CurrentGameId = currentGameId;
    }
}

void AppModel::handleBoxArtLoaded(NvComputer* computer, NvApp app, QUrl /* image */)
{
    Q_ASSERT(computer == m_Computer);

    int index = m_VisibleApps.indexOf(app);

    // Make sure we're not delivering a callback to an app that's already been removed
    if (index >= 0) {
        // Let our view know the box art data has changed for this app
        emit dataChanged(createIndex(index, 0),
                         createIndex(index, 0),
                         QVector<int>() << BoxArtRole);
    }
    else {
        // 清單裡還有、只是現在被過濾掉的 app，封面晚到不是錯誤，不印警告
        bool inAllApps = false;
        for (const NvApp& known : std::as_const(m_AllApps)) {
            if (known.id == app.id) {
                inAllApps = true;
                break;
            }
        }
        if (!inAllApps) {
            qWarning() << "App not found for box art callback:" << app.name;
        }
    }
}

// ── VipleStream H.4: Steam profile dropdown helpers ─────────────────────

bool AppModel::peerSupportsSteamProfiles() const
{
    if (!m_Computer) return false;
    QReadLocker lock(&m_Computer->lock);
    return m_Computer->isVipleStreamPeer;
}

bool AppModel::refreshSteamProfiles()
{
    if (!m_Computer) return false;
    if (!peerSupportsSteamProfiles()) {
        m_SteamProfiles.clear();
        return false;
    }
    NvHTTP http(m_Computer);
    try {
        QList<SteamProfile> fresh = http.getSteamProfiles();
        bool changed = (fresh.size() != m_SteamProfiles.size());
        if (!changed) {
            for (int i = 0; i < fresh.size(); ++i) {
                if (fresh[i].steamId3 != m_SteamProfiles[i].steamId3 ||
                    fresh[i].current  != m_SteamProfiles[i].current) {
                    changed = true;
                    break;
                }
            }
        }
        m_SteamProfiles = fresh;
        return changed;
    } catch (const GfeHttpResponseException& e) {
        qWarning() << "[H.4] /steamprofiles failed:" << e.getStatusCode() << e.getStatusMessage();
        m_SteamProfiles.clear();
        return false;
    } catch (const QtNetworkReplyException& e) {
        qWarning() << "[H.4] /steamprofiles network error:" << e.toQString();
        m_SteamProfiles.clear();
        return false;
    }
}

int AppModel::steamProfileCount() const
{
    return m_SteamProfiles.size();
}

QString AppModel::steamProfilePersona(int index) const
{
    if (index < 0 || index >= m_SteamProfiles.size()) return {};
    return m_SteamProfiles[index].personaName;
}

QString AppModel::steamProfileAccount(int index) const
{
    if (index < 0 || index >= m_SteamProfiles.size()) return {};
    return m_SteamProfiles[index].accountName;
}

bool AppModel::steamProfileSwitchable(int index) const
{
    if (index < 0 || index >= m_SteamProfiles.size()) return false;
    return m_SteamProfiles[index].rememberPassword;
}

int AppModel::currentSteamProfileIndex() const
{
    for (int i = 0; i < m_SteamProfiles.size(); ++i) {
        if (m_SteamProfiles[i].current) return i;
    }
    return -1;
}

class SteamSwitchInputFilter : public QObject
{
public:
    QEventLoop* loop = nullptr;
    bool cancelRequested = false;

    bool eventFilter(QObject*, QEvent* event) override
    {
        const QEvent::Type type = event->type();
        if (type == QEvent::KeyPress) {
            const int key = static_cast<QKeyEvent*>(event)->key();
            if (key == Qt::Key_Escape || key == Qt::Key_Back) {
                cancelRequested = true;
                if (loop != nullptr) {
                    loop->quit();
                }
            }
            return true;
        }
        switch (type) {
        case QEvent::KeyRelease:
        case QEvent::ShortcutOverride:
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::MouseButtonDblClick:
        case QEvent::Wheel:
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TouchEnd:
            return true;
        default:
            return false;
        }
    }
};

// §REVIEW-1104：輪詢改在工作執行緒執行，透過 steamSwitchProgress 與 QThread::finished signal 把進度與最後成敗送回 GUI 執行緒
class SteamSwitchPollThread : public QThread
{
public:
    // §REVIEW-1215 R052：worker 不直接存取 AppModel；只把進度以 queued 方式交給 progressContext，
    // 由 GUI 執行緒透過 selfPtr 確認 AppModel 還活著才 emit
    QObject* progressContext = nullptr;
    const QPointer<AppModel>* selfPtr = nullptr;
    NvAddress address;
    uint16_t httpsPort = 0;
    QSslCertificate serverCert;
    QString taskId;
    std::atomic<bool> cancelRequested{false};
    bool succeeded = false;
    QString errorMessage;

    void cancel()
    {
        cancelRequested.store(true);
        quit();
    }

    bool waitPollInterval()
    {
        for (int i = 0; i < 20; ++i) {
            if (cancelRequested.load() || QCoreApplication::closingDown()) {
                return false;
            }
            QEventLoop loop;
            QTimer timer;
            timer.setSingleShot(true);
            QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
            timer.start(50);
            loop.exec();
        }
        return !cancelRequested.load() && !QCoreApplication::closingDown();
    }

    void run() override
    {
        NvHTTP http(address, httpsPort, serverCert);
        const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + 150000;
        int consecutiveErrors = 0;
        while (QDateTime::currentMSecsSinceEpoch() < deadline) {
            if (!waitPollInterval()) {
                errorMessage = AppModel::tr("Switch cancelled");
                return;
            }

            NvHTTP::SteamSwitchStatus status;
            try {
                status = http.pollSteamSwitchStatus(taskId);
                if (cancelRequested.load() || QCoreApplication::closingDown()) {
                    errorMessage = AppModel::tr("Switch cancelled");
                    return;
                }
                consecutiveErrors = 0;
            } catch (const GfeHttpResponseException& e) {
                // 404 means the task was GC'd (server restart, or finished
                // >60 s ago).  Anything else is transient — retry a few times
                // before giving up.
                if (cancelRequested.load() || QCoreApplication::closingDown()) {
                    errorMessage = AppModel::tr("Switch cancelled");
                    return;
                }
                if (e.getStatusCode() == 404) {
                    errorMessage = AppModel::tr("Switch task disappeared on host");
                    return;
                }
                if (++consecutiveErrors >= 5) {
                    errorMessage = QString::fromUtf8(e.getStatusMessage());
                    return;
                }
                continue;
            } catch (const QtNetworkReplyException& e) {
                if (cancelRequested.load() || QCoreApplication::closingDown()) {
                    errorMessage = AppModel::tr("Switch cancelled");
                    return;
                }
                if (++consecutiveErrors >= 5) {
                    errorMessage = e.toQString();
                    return;
                }
                continue;
            }

            if (progressContext != nullptr && selfPtr != nullptr && !cancelRequested.load()) {
                const QString state = status.state;
                const QString message = status.message;
                const QPointer<AppModel>* sp = selfPtr;  // 成員不能直接擷取，先複製成區域變數
                QMetaObject::invokeMethod(progressContext, [sp, state, message]() {
                    AppModel* model = sp->data();
                    if (model != nullptr) {
                        emit model->steamSwitchProgress(state, message);
                    }
                }, Qt::QueuedConnection);
            }

            if (status.isTerminal()) {
                if (status.state == QLatin1String("done")
                 || status.state == QLatin1String("already_active")) {
                    succeeded = true;
                    return;
                }
                errorMessage = !status.error.isEmpty() ? status.error : status.message;
                return;
            }
        }

        errorMessage = AppModel::tr("Switch timed out (>150s without server reaching a terminal state)");
    }
};

bool AppModel::requestSteamSwitch(QString accountName)
{
    m_LastSteamSwitchError.clear();
    if (!m_Computer) {
        m_LastSteamSwitchError = tr("No host selected");
        return false;
    }
    NvAddress activeAddress;
    uint16_t activeHttpsPort;
    QSslCertificate serverCert;
    {
        QReadLocker lock(&m_Computer->lock);
        activeAddress = m_Computer->activeAddress;
        activeHttpsPort = m_Computer->activeHttpsPort;
        serverCert = m_Computer->serverCert;
    }
    NvHTTP http(activeAddress, activeHttpsPort, serverCert);

    // 1. Kick off the async task on the host. Returns within ms.
    NvHTTP::SteamSwitchStatus status;
    try {
        status = http.startSteamSwitch(accountName);
    } catch (const GfeHttpResponseException& e) {
        m_LastSteamSwitchError = QString::fromUtf8(e.getStatusMessage());
        return false;
    } catch (const QtNetworkReplyException& e) {
        m_LastSteamSwitchError = e.toQString();
        return false;
    }

    emit steamSwitchProgress(status.state, status.message);

    // 2. Already-active short-circuit — nothing to wait for.
    if (status.state == QLatin1String("already_active")) {
        refreshSteamProfiles();
        return true;
    }

    // 3. Validate that we got a usable task id back.
    if (status.taskId.isEmpty()) {
        m_LastSteamSwitchError = tr("Server returned no task id");
        return false;
    }

    // 4. Poll loop.  150 s safety deadline matches the server's own
    //    15 s shutdown + 90 s login + slack budget.
    // §REVIEW-1104：輪詢移至工作執行緒，GUI 執行緒不 msleep 並吃掉按鍵，Escape／返回取消輪詢
    SteamSwitchPollThread pollThread;
    pollThread.address = activeAddress;
    pollThread.httpsPort = activeHttpsPort;
    pollThread.serverCert = serverCert;
    pollThread.taskId = status.taskId;

    QEventLoop loop;
    SteamSwitchInputFilter inputFilter;
    inputFilter.loop = &loop;
    struct FilterGuard {
        SteamSwitchInputFilter* filter;
        explicit FilterGuard(SteamSwitchInputFilter* f) : filter(f)
        {
            if (qGuiApp != nullptr) {
                qGuiApp->installEventFilter(filter);
            }
        }
        ~FilterGuard()
        {
            if (qGuiApp != nullptr) {
                qGuiApp->removeEventFilter(filter);
            }
        }
    } filterGuard(&inputFilter);
    Q_UNUSED(filterGuard);

    QPointer<AppModel> self(this);
    pollThread.progressContext = &loop;
    pollThread.selfPtr = &self;
    QObject::connect(&pollThread, &QThread::finished, &loop, &QEventLoop::quit);
    QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, &loop, &QEventLoop::quit);
    auto destroyedConn = QObject::connect(this, &QObject::destroyed, &loop, [&]() {
        // §REVIEW-1215 R052：解構路徑不再 wait()（worker 可能卡在一次 HTTPS 輪詢，GUI 會停數秒）；
        // worker 沒有存取 AppModel，cancel 後直接結束巢狀事件迴圈，join 留在下方正常返回路徑
        pollThread.cancel();
        loop.quit();
    });

    pollThread.start();
    if (!inputFilter.cancelRequested && !QCoreApplication::closingDown()) {
        loop.exec(QEventLoop::AllEvents);
    }
    inputFilter.loop = nullptr;
    if (!self.isNull()) {
        QObject::disconnect(destroyedConn);
    }

    if (inputFilter.cancelRequested || QCoreApplication::closingDown() || self.isNull()) {
        pollThread.cancel();
    }
    pollThread.wait();

    if (self.isNull()) {
        return false;
    }
    if (inputFilter.cancelRequested || QCoreApplication::closingDown()) {
        m_LastSteamSwitchError = tr("Switch cancelled");
        return false;
    }
    if (pollThread.succeeded) {
        refreshSteamProfiles();
        return true;
    }
    m_LastSteamSwitchError = pollThread.errorMessage;
    return false;
}

QString AppModel::lastSteamSwitchError() const
{
    return m_LastSteamSwitchError;
}
