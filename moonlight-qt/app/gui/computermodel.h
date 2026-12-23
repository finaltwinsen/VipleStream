#include "backend/computermanager.h"
#include "streaming/session.h"

#include <QAbstractListModel>
#include <QSet>

class ComputerModel : public QAbstractListModel
{
    Q_OBJECT

    enum Roles
    {
        NameRole = Qt::UserRole,
        OnlineRole,
        PairedRole,
        BusyRole,
        WakeableRole,
        StatusUnknownRole,
        ServerSupportedRole,
        // VipleStream H.5: peer is running VipleStream-Server (carries the
        // <VipleStreamProtocol> tag in /serverinfo).  Used by PcView.qml
        // to render a small VipleStream badge on the host card.
        IsVipleStreamPeerRole,
        // VipleStream — per-host toggle: 點該 host tile 跳過 applist 直接串流 Desktop
        DirectLaunchDesktopRole,
        DetailsRole,
        ServerVersionRole,
        // §UI-MULTILINK-BADGE（2026-10-29）：host 的 /serverinfo 宣告了 VR 多連線（<VipleStreamVR> 帶
        // VIPLE_VR_SERVER_CAP_MULTILINK，server 的 vr_multilink 沒關才會帶）。PcView 在主機卡片上多一個「多連線」標籤
        MultiLinkRole,
        // §REVIEW-1104：提供主機 UUID role，讓刪除與重新命名對話框確認時能依 UUID 重找列號
        UuidRole,
        // §REVIEW-1223 U1：連不上的原因是憑證和配對時的不同（NvComputer::certMismatch）
        CertMismatchRole,
        // §HOST-OUTDATED：在線上的 VipleStream 主機比這個 app 舊（規則在 backend/hostoutdated.h）
        HostOutdatedRole
    };

public:
    explicit ComputerModel(QObject* object = nullptr);

    // Must be called before any QAbstractListModel functions
    Q_INVOKABLE void initialize(ComputerManager* computerManager);

    QVariant data(const QModelIndex &index, int role) const override;

    int rowCount(const QModelIndex &parent) const override;

    virtual QHash<int, QByteArray> roleNames() const override;

    // §UI-HIDE-SELF：主機頁的序號（濾掉這台電腦自己）換成 ComputerManager::getComputers() 的序號（AppModel 用那一份）
    Q_INVOKABLE int managerIndex(int computerIndex) const;

    // §REVIEW-1104：依 UUID 查詢目前在主機頁列表中的列號，找不到回傳 -1
    Q_INVOKABLE int indexForUuid(QString uuid) const;

    Q_INVOKABLE void deleteComputer(int computerIndex);

    Q_INVOKABLE QString generatePinString();

    // §REVIEW-1213 U401#1：回傳這一次配對的序號，pairingCompleted 會帶同一個序號
    Q_INVOKABLE int pairComputer(int computerIndex, QString pin);

    // §REVIEW-1223 U1：清掉這台釘選的憑證，讓使用者重新配對（見 ComputerManager::forgetPairing）。找不到這台回 false
    Q_INVOKABLE bool forgetPairing(QString uuid);

    Q_INVOKABLE void testConnectionForComputer(int computerIndex);

    Q_INVOKABLE void wakeComputer(int computerIndex);

    // VipleStream §K.X auto-wake fix — batch-wake every paired+wakeable host
    // currently in CS_OFFLINE.  Used from PcView.qml when the user flips
    // the right-click "Auto Wake-on-LAN" toggle from OFF→ON, which restores
    // the legacy "entering the PCs grid wakes my offline hosts" behavior
    // without depending on NIC pattern-match WoL via TCP /serverinfo SYN.
    Q_INVOKABLE void wakeAllOfflineHosts();

    Q_INVOKABLE void renameComputer(int computerIndex, QString name);

    // VipleStream — per-host toggle: 點該 host tile 直接串流 Desktop（跳過 applist）。
    // PcView.qml 右鍵選單呼叫；持久化走 ComputerManager::saveHost()，UI 透過
    // DirectLaunchDesktopRole 反映現值。
    Q_INVOKABLE void setDirectLaunchDesktop(int computerIndex, bool enabled);

    Q_INVOKABLE Session* createSessionForCurrentGame(int computerIndex);

    // §UI-DESKTOP-MODE：依 UUID 查這台主機目前的狀態（found／index／managerIndex／name／online／statusUnknown／
    // paired／wakeable／serverSupported／directLaunchDesktop／appListCount／outdated／versionText）。找不到時只有
    // found=false。versionText 是檢查過格式的主機版號，沒有或看不懂時是 "?"（§HOST-OUTDATED）
    Q_INVOKABLE QVariantMap hostState(QString uuid) const;

    // VipleStream: decoration helpers for the §01 Bold "featured host"
    // hero on PcView.qml.  Both return -1 / empty string for an empty
    // grid so QML can guard on that.
    //
    // featuredComputerIndex() picks, in order of preference:
    //   1. the first online + paired host
    //   2. otherwise the first paired host
    //   3. otherwise 0 (the first row)
    //   4. -1 if the list is empty
    Q_INVOKABLE int featuredComputerIndex() const;
    Q_INVOKABLE QString nameAt(int index) const;

signals:
    void pairingCompleted(QVariant error, int token);
    void connectionTestCompleted(int result, QString blockedPorts);

private slots:
    void handleComputerStateChanged(NvComputer* computer);

    void handlePairingCompleted(NvComputer* computer, QString error, int token);

private:
    // §UI-HIDE-SELF：主機頁不列這台電腦自己的 server
    static bool isThisMachine(const NvComputer* computer);
    QVector<NvComputer*> visibleComputers() const;
    // §UI-MENU-1201：清單結構變動時逐列增刪（必要時才 reset）
    void applyStructuralChange(const QVector<NvComputer*>& newList);
    // §HOST-OUTDATED：主機比這個 app 舊時記一行 log，每台每次執行只記一次
    void logIfOutdated(NvComputer* computer);

    QSet<QString> m_OutdatedLogged;  // 記過的主機 UUID
    QVector<NvComputer*> m_Computers;
    ComputerManager* m_ComputerManager;
};
