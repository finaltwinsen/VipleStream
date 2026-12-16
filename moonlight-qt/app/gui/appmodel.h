#pragma once

#include "backend/boxartmanager.h"
#include "backend/computermanager.h"
#include "backend/nvhttp.h"   // VipleStream H.4: SteamProfile struct
#include "streaming/session.h"

#include <QAbstractListModel>
#include <QList>
#include <QMap>
#include <QVariant>

class AppModel : public QAbstractListModel
{
    Q_OBJECT

    enum Roles
    {
        NameRole = Qt::UserRole,
        RunningRole,
        BoxArtRole,
        HiddenRole,
        AppIdRole,
        DirectLaunchRole,
        AppCollectorGameRole,
        VrKindRole,          // §VR-UNIFY："only"／"optional"／"flat"
        VideoShortcutRole,   // §VR-UNIFY：影片捷徑，不是 host 的 app
        SourceRole,
    };

    // §VR-UNIFY：影片磚的 id。負數，不會跟 host 的 app id（正數）或「沒在跑」（0）撞到
    static constexpr int kVideoShortcutId = -2100000001;

public:
    explicit AppModel(QObject *parent = nullptr);

    // Must be called before any QAbstractListModel functions
    // vrOnly（§VR-LAUNCHER）：舊的「VR 模式只列 IsVr」。unifiedList 為真時忽略，頭盔改列全部。
    // unifiedList（§VR-UNIFY）：頭盔的融合清單。videoShortcut：playerAvailable 時在 Desktop 旁邊加 Video 磚。
    Q_INVOKABLE void initialize(ComputerManager* computerManager, int computerIndex, bool showHiddenGames,
                                bool vrOnly = false, bool unifiedList = false, bool videoShortcut = false);

    // §VR-UNIFY：這款上次在對話框選的 "vr" 或 "desktop"。沒選過回空字串。鍵是 host uuid＋app id（QSettings）
    Q_INVOKABLE QString launchChoice(int appId) const;
    Q_INVOKABLE void setLaunchChoice(int appId, const QString& choice);

    // §VR-UNIFY：這次是我們開的、而且 server 已經回報這款正在跑時，1＝VR、0＝虛擬螢幕。分不出來回 -1。
    // 只放記憶體。preflight 取消之後這筆記住的可能還是上一次按下去的方式（見回報）。
    Q_INVOKABLE void noteRunningMode(int appId, bool vr);
    Q_INVOKABLE int notedRunningMode(int appId) const;

    // §VR-LAUNCHER／§VR-PREFLIGHT：開 VR 串流要用的主機位址，三個欄位一次讀出（同一把鎖），給 VrLauncher.launch()：
    //   address  子行程拿來找主機的字串（"位址:埠"；位址比名稱可靠：名稱可能重複，CLI 也會拿它去解析）
    //   host     同一個位址（不含埠），開子行程之前量往返時間用
    //   port     同一個埠（主機的 HTTP 埠，來自 NvComputer::activeAddress，不是寫死的）
    // 主機不在線上時 address、host 是空字串、port 是 0（launch() 會拒絕）
    Q_INVOKABLE QVariantMap vrLaunchTarget();

    // §VR-LAUNCHER：這台主機在 VR 模式不能用的原因（給使用者看）；可以用時回空字串
    Q_INVOKABLE QString vrUnavailableReason();

    Q_INVOKABLE Session* createSessionForApp(int appIndex, bool takeover = false);

    Q_INVOKABLE int getDirectLaunchAppIndex();

    // §UI-DESKTOP-MODE：清單裡名為 "Desktop" 的 app（優先 source 是空的、apps.json 手寫的那個）。沒有回 -1
    Q_INVOKABLE int desktopAppIndex() const;
    // §UI-DESKTOP-MODE：清單裡 app id 的列號。沒有回 -1
    Q_INVOKABLE int indexForAppId(int appId) const;
    // §HOST-ASLEEP：第幾列的 app id（indexForAppId 的反向）。超出範圍回 0
    Q_INVOKABLE int appIdAt(int index) const;
    // §UI-DESKTOP-MODE：目前清單有幾個 app（QML 端不經 rowCount 的預設參數）
    Q_INVOKABLE int appCount() const;

    Q_INVOKABLE int getRunningAppId();

    Q_INVOKABLE QString getRunningAppName();

    // §M.2: 查詢目前佔用 session 的 owner 資訊（供 QML takeover 對話框使用）
    Q_INVOKABLE QString getSessionOwnerUuid();
    Q_INVOKABLE QString getSessionOwnerName();
    // §M.2-SELF：host 認定目前的 session 是這台裝置自己開的（接管對話框不該出現）
    Q_INVOKABLE bool isSessionOwnedByCaller();
    Q_INVOKABLE QString getLocalUniqueId();

    Q_INVOKABLE void quitRunningApp();

    // ── §HOST-ASLEEP（2026-12-17）：主機會閒置睡著 ──
    Q_INVOKABLE QString hostUuid() const;
    // 這台主機現在還能不能用：0＝可以、1＝離線、2＝已經解除配對。頁面被別的頁蓋住時收不到 computerLost，回來要自己問
    Q_INVOKABLE int hostLostState() const;
    // 開串流前確認主機還有回應（主機剛睡著時輪詢還沒發現，/launch 會等 120 秒才失敗）。在背景執行緒做一次 TCP 連線，
    // 有回應時只多一趟往返；沒回應最多約 4 秒。結果經 hostCheckFinished(回傳的編號, …)。回傳 0＝不必確認，直接開
    Q_INVOKABLE int checkHostResponding();

    Q_INVOKABLE void setAppHidden(int appIndex, bool hidden);

    Q_INVOKABLE void setAppDirectLaunch(int appIndex, bool directLaunch);

    // VipleStream: §03 Bold library-hero helpers. Prefer the
    // currently-running app, fall back to the direct-launch app,
    // fall back to the first visible app, -1 if the list is empty.
    Q_INVOKABLE int featuredAppIndex() const;
    Q_INVOKABLE QString nameAt(int index) const;

    // VipleStream H.4: Steam profile dropdown helpers.  All Q_INVOKABLE
    // because AppView.qml drives them directly — there's no persistent
    // ProfileModel; the dropdown re-fetches each time the view opens.
    //
    // peerSupportsSteamProfiles() returns true only for VipleStream-Server
    // peers (cheap check, no network).  AppView uses it to decide whether
    // to show the dropdown at all.
    //
    // refreshSteamProfiles() does a /steamprofiles HTTPS call and stores
    // the result in m_SteamProfiles.  Returns true if the list changed.
    // Synchronous — keep the call site in a non-blocking Component.onCompleted
    // or behind a button press; the call is fast (cached server-side).
    //
    // The dropdown reads via steamProfileCount(), steamProfilePersona(idx),
    // steamProfileAccount(idx), steamProfileSwitchable(idx),
    // currentSteamProfileIndex() (-1 if no profile is "active" or peer
    // hasn't been refreshed yet).
    //
    // requestSteamSwitch(account) is the trigger.  v1.2.119 turned this
    // into an async-on-server poll loop: client calls /steamswitch which
    // returns within ms with a task id, then polls /steamswitch/status
    // every ~1 s (driving QCoreApplication::processEvents in between so
    // QML stays responsive and the steamSwitchProgress signal fires for
    // each state transition).  Returns true on success; on failure
    // caller should grab lastSteamSwitchError() for the toast.
    Q_INVOKABLE bool peerSupportsSteamProfiles() const;
    Q_INVOKABLE bool refreshSteamProfiles();
    Q_INVOKABLE int  steamProfileCount() const;
    Q_INVOKABLE QString steamProfilePersona(int index) const;
    Q_INVOKABLE QString steamProfileAccount(int index) const;
    Q_INVOKABLE bool steamProfileSwitchable(int index) const;
    Q_INVOKABLE int  currentSteamProfileIndex() const;
    Q_INVOKABLE bool requestSteamSwitch(QString accountName);
    Q_INVOKABLE QString lastSteamSwitchError() const;

    QVariant data(const QModelIndex &index, int role) const override;

    int rowCount(const QModelIndex &parent) const override;

    virtual QHash<int, QByteArray> roleNames() const override;

private slots:
    void handleComputerStateChanged(NvComputer* computer);

    void handleBoxArtLoaded(NvComputer* computer, NvApp app, QUrl image);

signals:
    // offline：true＝離線，false＝解除配對（§HOST-ASLEEP：解除配對不能說成離線）
    void computerLost(bool offline);

    // §HOST-ASLEEP：checkHostResponding() 的結果。responding＝false 時主機已經標成離線
    void hostCheckFinished(int token, bool responding);

    // VipleStream H.4: emitted when m_Computer->isVipleStreamPeer flips
    // (typically false → true after the first /serverinfo poll completes).
    // QML uses this to retry populating the Steam profile dropdown when
    // the AppView opened before the polling cycle finished.
    void peerIsVipleChanged();

    // VipleStream H.4 (v1.2.119): emitted on each /steamswitch/status
    // poll while requestSteamSwitch is in flight.  `state` is the raw
    // server state ("starting" / "shutting_down" / "logging_in" / etc),
    // `message` is a human-readable progress string the AppView busy
    // overlay can display unmodified.
    void steamSwitchProgress(const QString &state, const QString &message);

private:
    QString launchChoiceKey(int appId) const;

    void hostCheckDone(int token, const NvAddress& checked, bool responding, qint64 elapsedMs);  // §HOST-ASLEEP

    void updateAppList(QVector<NvApp> newList);

    // §VR-UNIFY：融合清單不走插入排序（那個迴圈不會把已經在清單裡的項目換位置，Q_ASSERT 也會對不上）。
    // Desktop、Video 釘在最前面，其餘保持 appLessThan 的相對順序。順序沒變就只發 dataChanged。
    void applyUnifiedVisibleList(const QVector<NvApp>& desired);
    static void pinUnifiedShortcuts(QVector<NvApp>& apps, bool showVideo);

    QVector<NvApp> getVisibleApps(const QVector<NvApp>& appList);

    bool isAppCurrentlyVisible(const NvApp& app);

    NvComputer* m_Computer;
    BoxArtManager m_BoxArtManager;
    ComputerManager* m_ComputerManager;
    QVector<NvApp> m_VisibleApps, m_AllApps;
    int m_CurrentGameId;
    bool m_ShowHiddenGames;
    bool m_VrOnly = false;
    bool m_Unified = false;     // §VR-UNIFY
    bool m_ShowVideo = false;   // §VR-UNIFY：VrLauncher.playerAvailable
    int m_NotedAppId = 0;
    bool m_NotedVr = false;
    bool m_NotedValid = false;

    // VipleStream H.4: Steam profile cache + last switch error string.
    QList<SteamProfile> m_SteamProfiles;
    QString m_LastSteamSwitchError;
    bool    m_LastKnownPeerIsViple = false;  // for change detection in
                                              // handleComputerStateChanged
};
