#pragma once

#include "nvhttp.h"
#include "nvaddress.h"

#include <QThread>
#include <QReadWriteLock>
#include <QSettings>
#include <QRunnable>

class CopySafeReadWriteLock : public QReadWriteLock
{
public:
    CopySafeReadWriteLock() = default;

    // Don't actually copy the QReadWriteLock
    CopySafeReadWriteLock(const CopySafeReadWriteLock&) : QReadWriteLock() {}
    CopySafeReadWriteLock& operator=(const CopySafeReadWriteLock &) { return *this; }
};

class NvComputer
{
    friend class PcMonitorThread;
    friend class ComputerManager;
    friend class PendingQuitTask;

private:
    void sortAppList();

    bool updateAppList(QVector<NvApp> newAppList);

    // §REVIEW-1104：呼叫端已持有 this->lock 寫鎖時使用，relay 還原才不會跟 update() 重入死鎖
    bool updateUnlocked(const NvComputer& that);

public:
    // VipleStream H Phase 2.2: shared app comparator — `true` iff `a`
    // should sort before `b` given the current StreamingPreferences
    // AppSortMode. Exposed so AppModel's insertion-sort can reuse it.
    static bool appLessThan(const NvApp& a, const NvApp& b);

    bool pendingQuit;

public:
    NvComputer() = default;

    // Caller is responsible for synchronizing read access to the other host
    NvComputer(const NvComputer&) = default;

    // Caller is responsible for synchronizing read access to the other host
    NvComputer& operator=(const NvComputer &) = default;

    explicit NvComputer(NvHTTP& http, QString serverInfo);

    explicit NvComputer(QSettings& settings);

    void
    setRemoteAddress(QHostAddress);

    bool
    update(const NvComputer& that);

    bool
    wake() const;

    enum ReachabilityType
    {
        RI_UNKNOWN,
        RI_LAN,
        RI_VPN,
    };

    // §PERF-1113 A22：mtuOut／peerOut 給串流端決定影像封包大小用。找到對應的本機介面時才填：
    // mtuOut＝那張介面的 MTU（0＝系統沒回報，當成不知道），peerOut＝實際連上的對端位址（主機名稱解析後的結果）。
    // 沒連上、找不到介面時維持 0 與空位址
    ReachabilityType
    getActiveAddressReachability(int* mtuOut = nullptr, QHostAddress* peerOut = nullptr) const;

    QVector<NvAddress>
    uniqueAddresses() const;

    void
    serialize(QSettings& settings, bool serializeApps) const;

    // Caller is responsible for synchronizing read access to both hosts
    bool
    isEqualSerialized(const NvComputer& that) const;

    enum PairState
    {
        PS_UNKNOWN,
        PS_PAIRED,
        PS_NOT_PAIRED
    };

    enum ComputerState
    {
        CS_UNKNOWN,
        CS_ONLINE,
        CS_OFFLINE
    };

    // Ephemeral traits
    ComputerState state;
    PairState pairState;
    NvAddress activeAddress;
    uint16_t activeHttpsPort;
    int currentGameId;
    QString sessionOwnerUuid;   // §M.2: who owns the running session (empty = orphan/free)
    QString sessionOwnerName;   // §M.2: display name of the session owner
    bool sessionOwnedByCaller = false;  // §M.2-SELF：host 依憑證認定這個 session 是我們自己開的（舊 host 沒有這一欄＝false）
    QString gfeVersion;
    QString appVersion;
    QVector<NvDisplayMode> displayModes;
    // §H.4-SWITCH：host 開了 display device 設定、串流前會把目標顯示器切到 client 要求的模式；
    // 此時 displayModes 是「可切換的最高模式」而不是目前模式。
    bool displayModeSwitchable = false;
    int maxLumaPixelsHEVC;
    int serverCodecModeSupport;
    QString gpuModel;
    bool isSupportedServerVersion;
    bool onlineViaRelay = false;  // VipleStream: true when current reachability is only via relay HTTP proxy
    // §REVIEW-1223 U1：這一輪連不上，而且有位址用別的憑證回應（主機重裝過，或位址被別台電腦拿走）。只給介面說明原因用
    bool certMismatch = false;

    // Persisted traits
    NvAddress localAddress;
    NvAddress remoteAddress;
    NvAddress ipv6Address;
    NvAddress manualAddress;
    NvAddress vpnAddress;       // §VPN-ADDR：host 廣告的 Tailscale 等 VPN 位址（100.64.0.0/10），最後才試
    // §LAN-PREF（2026-11-08）：host 廣告的區網位址（有線先）。平常從 Tailscale 連進來時 LocalIP 是 Tailscale 位址，client 原本
    // 不知道 host 在區網的位址；輪詢時目前位址是 VPN 就先探這幾個，通了就改走區網
    QVector<NvAddress> lanAddresses;
    NvAddress stunAddress;      // VipleStream: STUN-discovered public endpoint
    QString stunNatType;        // "punchable" or "symmetric"
    // §REVIEW-1104（使用者決策 B）：STUN 回報的公網「控制埠」（打洞目標）。NAT 會換埠時不等於 HTTP 埠＋10。
    // 0＝不知道（舊版 server／relay 沒給），打洞端退回 stunAddress.port()+10。只在執行期，不存檔
    uint16_t stunPunchPort = 0;
    QByteArray macAddress;
    QString name;
    bool hasCustomName;
    // VipleStream — per-host: 點該 host tile 直接串流 Desktop，跳過 applist
    bool directLaunchDesktop = false;
    QString uuid;
    QSslCertificate serverCert;
    QVector<NvApp> appList;
    bool isNvidiaServerSoftware;
    // VipleStream capability marker (v1.2.93). True when this host's
    // /serverinfo response carried a <VipleStreamProtocol> element —
    // i.e. it's a VipleStream-Server, not vanilla Sunshine / GFE.
    // Used purely for UI affordances; protocol-level traffic is
    // unaffected (we still happily talk to vanilla hosts).
    bool isVipleStreamPeer = false;
    QString vipleStreamProtocol;  // version string from the marker

    // VipleStream MP-QUIC multipath capability
    bool isMpQuicCapable = false;
    QString vipleStreamMPQUIC;

    // VipleStream server build version (e.g. "1.5.229")
    QString vipleStreamVersion;
    QString vipleStreamPlatform;  // §HOST-PLATFORM：windows／linux／macos，空＝2.1.140 以前的 server

    // VipleStream 2.0 §VR：/serverinfo 的 <VipleStreamVR>（VIPLE_VR_SERVER_CAP_* bitmask）
    // 與 <VipleStreamVRProto>。舊版或 vanilla server 沒有這兩個元素 → 0（只能平面）。
    // 跟其他 VipleStream 能力旗標一樣不序列化，每次 poll 由 update() 帶入。
    int vipleStreamVr = 0;
    int vipleStreamInput = 0;  // §LAT-2D：<VipleStreamInput>，bit 0＝收累計位移滑鼠
    int vipleStreamVrProto = 0;

    // §MP-ADV: 伺服器透過 /serverinfo 廣告的所有網路介面。
    // 客戶端用這些位址取代猜測式的 alt peer，實現伺服器驅動的多路徑探測。
    QVector<NvNetworkInterface> serverAdvertisedInterfaces;

    // Remember to update isEqualSerialized() when adding fields here!

    // Synchronization
    mutable CopySafeReadWriteLock lock;

private:
    uint16_t externalPort;
};
