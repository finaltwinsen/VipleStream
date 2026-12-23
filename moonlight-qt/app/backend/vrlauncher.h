#pragma once

#include <QByteArray>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QUrl>

#include <functional>

#include "vrhosthold.h"
#include "vrcompatretry.h"
#include "streaming/autoreconnect.h"

class SessionReconnector;
class VrPreflightCheck;

// VipleStream 2.0 §VR-LAUNCHER（2026-10-04）：在 Steam Frame 上從收藏庫開 VipleStream 時，可以選「桌面模式」
// 或「VR 模式」。VR 模式選主機後列出 host 的 VR app（/applist?vr=1、只列 `<IsVr>`），選好後 GUI 隱藏自己，另開
//   viplestream stream --display-target pcvr [--takeover] -- <host 位址> <app>
// 子行程跑 VR 串流（走 CLI 實測過的無頭路徑：§VR-HEADLESS 不開平面視窗，Frame 不會疊上平面遊戲介面），
// 子行程結束後 GUI 再出現。子行程只帶這幾個參數：CLI 覆寫會在 session 開始時被寫回偏好設定，
// 不能讓 VR 的參數污染桌面模式的設定（PCVR 不用 MP-QUIC 改在 session.cpp 執行期處理）。
//
// 只在 Linux＋OpenXR 建置、跑在 gamescope 裡（Frame）時提供。Flatpak 沙盒若有 PID 隔離（bwrap 是
// PID 1），OpenXR 連 Frame 的 SteamVR 會出事（曾讓 SteamVR 重啟），VR 選項停用並說明原因。
//
// §VR-PREFLIGHT（2026-10-11）：launch() 不直接開子行程，先量到主機的往返時間（規則與常數在 vrpreflight.h）。
// 夠快或量不到→照原本的方式開；太慢→不開，preflightWaiting 變成 true，gui/VrPreflightDialog.qml 顯示量到的值
// 並讓使用者選「仍要開始」或取消；這段期間繼續量，連續夠快就自己開。檢查還沒有結果時 launch() 不接第二次。
class VrLauncher : public QObject
{
    Q_OBJECT

    Q_PROPERTY(bool available READ available CONSTANT)
    Q_PROPERTY(QString blockedReason READ blockedReason CONSTANT)
    // §VR-UNIFY：不再代表頭盔上的「目前模式」（模式已經拿掉）。只代表這一次要開的是 VR 串流還是虛擬螢幕，
    // launch()／preflightPassed() 還看它。只活在記憶體裡；QSettings 本來就沒有存 GUI 模式的鍵。
    Q_PROPERTY(bool vrMode READ vrMode NOTIFY vrModeChanged)
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    // 串流子行程在跑（VR 串流或 XR 桌面；不含影片模式）
    Q_PROPERTY(bool streamRunning READ streamRunning NOTIFY runningChanged)
    // §VR-SHELL-LAUNCHING：按下 VR／桌面串流之後、子行程的 XR session 接手頭盔之前（含往返時間檢查）。
    // 頭盔 VR 介面用它馬上蓋上「啟動中」，不然要等好幾秒才知道有沒有按到，還會重複點
    Q_PROPERTY(bool launching READ launching NOTIFY launchingChanged)
    Q_PROPERTY(QString launchingApp READ launchingApp NOTIFY launchingChanged)
    // §VR-COMPAT-RETRY：這一次「啟動中」是主機回代碼 26 之後自動重開的（遮罩改說「改用較相容的方式重新開啟」）
    Q_PROPERTY(bool launchingRetry READ launchingRetry NOTIFY launchingChanged)
    Q_PROPERTY(QString launchTip READ launchTip NOTIFY launchingChanged)   // §TIPS：這次啟動隨機挑到的操作說明
    // §AUTO-RECONNECT：桌面串流因為網路斷掉而結束，正在等主機回來（遮罩換句子、給「取消」）
    Q_PROPERTY(bool launchingReconnect READ launchingReconnect NOTIFY launchingChanged)
    // §VR-PLAYER：這個建置有影片模式，而且在 Frame 上（available）
    Q_PROPERTY(bool playerAvailable READ playerAvailable CONSTANT)
    // §VR-SHELL：頭盔 VR 介面在跑（桌面模式也改開 XR 桌面子行程，不在這個程式裡開平面視窗串流）
    // 不能是 CONSTANT：XrShell 先建 QML、之後才 setChildHook()，CONSTANT 的綁定在載入時讀到 false 就再也不更新
    // （2026-10-22 頭盔實測：「正在啟動」遮罩因此從來沒出現）
    Q_PROPERTY(bool shellActive READ shellActive NOTIFY shellActiveChanged)
    // §PERF-1113：頭盔 VR 介面的 XR session 在前景（FOCUSED）。預設 true；§VR-SHELL-VIS（2026-12-18）起由 XrShell::setXrSessionState
    // 照 XR 那一側的狀態設（session 第一次顯示之前不回報，新的 session 先重設成 true）；
    // VrShell.qml 用它在頭盔取下／被儀表板蓋住一段時間後停主機輪詢
    Q_PROPERTY(bool shellFocused READ shellFocused NOTIFY shellFocusedChanged)
    // §VR-PLAYER：這個建置有內建瀏覽器（Qt WebEngine）
    Q_PROPERTY(bool browserAvailable READ browserAvailable CONSTANT)
    // §VR-PLAYER：這個建置要不要顯示 YouTube／連結分頁（Quest 沒有瀏覽器、也不做 YouTube 解析，固定 false）
    Q_PROPERTY(bool mediaWebAvailable READ mediaWebAvailable CONSTANT)
    // §VR-PLAYER（dev，--dev-video）：見 commandlineparser.h。devVideoTab＝-1＝沒帶
    Q_PROPERTY(int devVideoTab READ devVideoTab CONSTANT)
    Q_PROPERTY(QString devVideoUrl READ devVideoUrl CONSTANT)
    Q_PROPERTY(int devVideoGrabSec READ devVideoGrabSec CONSTANT)
    Q_PROPERTY(QString devVideoGrabPath READ devVideoGrabPath CONSTANT)
    Q_PROPERTY(int devVideoPlaySec READ devVideoPlaySec CONSTANT)
    Q_PROPERTY(QString devVideoHost READ devVideoHost CONSTANT)
    Q_PROPERTY(QString devVideoDir READ devVideoDir CONSTANT)
    // dev（--dev-video hide=…）：VR 子行程啟動時主視窗怎麼讓開（now＝馬上藏、focused＝子行程的 XR 拿到焦點才藏、
    // never＝不藏、minimize＝最小化）。空＝now
    Q_PROPERTY(QString devLaunchHide READ devLaunchHide CONSTANT)

    // §VR-PREFLIGHT：給 VrPreflightDialog.qml 顯示用
    Q_PROPERTY(bool preflightChecking READ preflightChecking NOTIFY preflightChanged)   // 開頭那幾次還在量（通常不到半秒）
    Q_PROPERTY(bool preflightWaiting READ preflightWaiting NOTIFY preflightChanged)     // 太慢：等使用者決定，同時繼續量
    Q_PROPERTY(int preflightMeasuredMs READ preflightMeasuredMs NOTIFY preflightChanged)   // 判定太慢時的往返時間（ms）；沒有＝-1
    Q_PROPERTY(int preflightRttMs READ preflightRttMs NOTIFY preflightChanged)             // 最近一次量到的（ms）；量不到或還沒量＝-1
    Q_PROPERTY(int preflightGoodStreak READ preflightGoodStreak NOTIFY preflightChanged)   // 目前連續幾次夠快
    // §TS-RELAY：0＝不知道路徑、1＝VPN 走中繼而且正在打洞（顯示「正在建立直接連線」）、2＝打了一陣子還是中繼、3＝已經直連
    Q_PROPERTY(int preflightPath READ preflightPath NOTIFY preflightChanged)
    Q_PROPERTY(int preflightThresholdMs READ preflightThresholdMs CONSTANT)
    Q_PROPERTY(int preflightGoodNeeded READ preflightGoodNeeded CONSTANT)                  // 連續幾次夠快就自己開
    Q_PROPERTY(int preflightIntervalSec READ preflightIntervalSec CONSTANT)                // 等待時多久量一次

public:
    explicit VrLauncher(QObject* parent = nullptr);
    ~VrLauncher() override;

    // 這個環境可以提供模式選擇（Frame 上）
    bool available() const;
    bool streamRunning() const;
    bool launching() const { return m_Launching; }
    QString launchingApp() const { return m_LaunchingApp; }
    bool launchingRetry() const { return m_Launching && m_CompatRetrying; }
    QString launchTip() const;
    bool launchingReconnect() const { return m_Launching && m_Reconnecting; }
    // §VR-SHELL：一般啟動時預設開頭盔 VR 介面（Frame 上、VR 沒有被 PID 沙盒停用）。main() 在建立 QML engine 之前呼叫
    static bool vrShellByDefault();

    // §VR-UNIFY：只有 `--vr-shell noxr` 的離屏測試。讓 available() 在 Windows 上也是真的，融合清單才截得到圖。
    // 必須在 QML 綁定 available（CONSTANT）之前設定。一般 Windows 啟動不呼叫。殼層起不來、退回平面視窗時要清掉。
    static void setNoxrShell(bool on);

    // 非空＝VR 模式不能用（原因給使用者看）
    QString blockedReason() const;

    bool vrMode() const { return m_VrMode; }
    bool running() const;
    bool playerAvailable() const;
    bool shellActive() const;
    bool shellFocused() const;
    // §PERF-1113：XrShell 轉進來（GUI 執行緒）
    static void setShellFocused(bool focused);
    bool browserAvailable() const
    {
#ifdef HAVE_WEBENGINE
        return true;
#else
        return false;
#endif
    }
    bool mediaWebAvailable() const
    {
#ifdef Q_OS_ANDROID
        // Quest：內建瀏覽器與 YouTube 解析都不做（使用者 12-11 定案），只留下本機與區網影片庫
        return false;
#else
        return true;
#endif
    }

    bool preflightChecking() const;
    bool preflightWaiting() const;
    int preflightMeasuredMs() const;
    int preflightRttMs() const;
    int preflightGoodStreak() const;
    int preflightPath() const;
    int preflightThresholdMs() const;
    int preflightGoodNeeded() const;
    int preflightIntervalSec() const;

    // dev（--vr-test-preflight）：往返時間檢查改用腳本給結果（格式見 vrpreflight.h 的 TestScript），不寫進設定。
    // 格式不對回 false、*error 是英文說明。main() 在建立 QML engine 之前呼叫
    static bool setTestPreflightScript(const QString& spec, QString* error = nullptr);
    // dev（--dev-video）：main() 在建立 QML engine 之前呼叫
    static void setDevVideo(const QString& spec);
    // §VR-SHELL：子行程的事件給頭盔 VR 介面。Starting＝開之前（同步）；HandBack＝子行程要結束 XR 了（stderr 的
    // "VIPLE-XR-STATE HANDBACK"，介面該開回它的 session）；Ended＝子行程結束了。設了鉤子時子行程帶 --xr-handback。
    // nullptr＝取消
    enum class ChildEvent { Starting, HandBack, Ended };
    static void setChildHook(std::function<void(ChildEvent)> hook);
    // §VR-SHELL：子行程在跑、或剛結束不到 3 秒（任何執行緒都可呼叫；main.cpp 的訊號處理用）。SteamVR 快速選單的
    // 「結束」會把 SIGINT 同時送給 VR 介面與子行程（頭盔 10-21：介面跟著結束、回到 SteamVR），這段期間介面不理會
    static bool childGuardActive();
    // §VR-SHELL（A2）：VR 介面在跑時，影片模式不開子行程，改交給這個 handler 在 VR 介面的 XR session 裡播。
    // handler 回 false＝沒接受；接受之後播完由 VR 介面呼叫 playerFinished()。nullptr＝取消（回到子行程）
    struct PlayRequest {
        QString source, format, title, audioSource;
    };
    static void setPlayerHandler(std::function<bool(const PlayRequest&)> handler);
    // §VR-SHELL：VR 介面裡的那一場播完（GUI 執行緒）。exitCode 同 viplestream play 的結束碼，error 是播放器給的說明
    static void playerFinished(int exitCode, const QString& error);

    // §VIPLE-QUEST-SHELL（P4）：Android 沒有子行程（同一個行程只有一個 Qt Activity），VR 介面點遊戲時改把
    // `stream …` 那一場交給這個 handler 在同一個行程裡開（desktop＝--display-target xr-desktop）。
    // handler 回 false＝沒接受；串流結束由 VR 介面呼叫 inProcessStreamEnded()。nullptr＝取消（走子行程）
    struct StreamRequest {
        QString hostAddress, appName;
        bool takeover = false;
        bool desktop = false;
    };
    static void setStreamHandler(std::function<bool(const StreamRequest&)> handler);
    // §VIPLE-QUEST-SHELL：同一個行程裡的那一場串流結束（GUI 執行緒）。exitCode 同子行程的結束碼
    static void inProcessStreamEnded(int exitCode, const QString& error);

    // §FRAME-HOTSPOT-EARLY：已配對、能跑 VR 的 host 在區網上線（介面執行緒呼叫）。這個行程第一次看到時先把頭盔的熱點開起來
    static void lanVrHostOnline();
    int devVideoTab() const;
    QString devVideoUrl() const;
    int devVideoGrabSec() const;
    QString devVideoGrabPath() const;
    int devVideoPlaySec() const;
    QString devVideoHost() const;
    QString devVideoDir() const;
    QString devLaunchHide() const;

    // §VR-PLAYER-ALLOW：影片模式內建瀏覽器的主框架網址要不要放行（VideoBrowser.qml 的網址列、
    // onNavigationRequested、onNewWindowRequested、onFullScreenRequested 呼叫）。名單與比對規則在
    // browserallowlist.h；--dev-video url= 指定的那一個來源也放行
    Q_INVOKABLE bool browserUrlAllowed(const QUrl& url) const;
    // 被擋時給介面與 log 用的 host（小寫 ACE）；沒有 host 時回 scheme。不回整個網址（可能帶登入參數）
    Q_INVOKABLE QString browserUrlHost(const QUrl& url) const;

    // 這一次啟動是 VR 還是虛擬螢幕。回傳值是否真的改變。
    // 頭盔的清單不再靠它重抓（融合清單固定 vr=1）。blockedReason 不空時設不了 true（launch() 也會拒絕）。
    Q_INVOKABLE bool setVrMode(bool on);

    // 開 VR 串流：先做往返時間檢查（§VR-PREFLIGHT），通過了才開子行程。hostAddress 是子行程拿來找主機的位址，
    // probeHost／probePort 是量往返時間用的同一組位址與埠（三個都來自 AppModel.vrLaunchTarget()）；
    // takeover＝使用者已在 GUI 確認接管別的裝置的 session。
    // 回傳 false＝沒有接受（不是 VR 模式、串流正在跑、上一次的檢查還沒有結果、參數不完整）
    // §VR-SHELL：VR 介面裡的桌面模式：另開 `stream --display-target xr-desktop --xr-handback` 子行程（XR 虛擬螢幕、
    // 無平面視窗、和 VR 串流一樣換手）。不做往返時間檢查（桌面串流不像 VR 那麼怕延遲）。回傳 false＝沒有接受
    // hostUuid＝主機清單裡的哪一台（AppModel.vrLaunchTarget() 的 uuid）：網路斷掉後等主機回來時，用它找其他位址
    Q_INVOKABLE bool launchDesktop(const QString& hostAddress, const QString& appName, bool takeover, const QString& hostUuid = QString());
    // §AUTO-RECONNECT：不等主機了（遮罩的「取消」、手把的返回鍵）。沒有在等時不做事
    Q_INVOKABLE void cancelReconnect();
    // 頭盔 VR 介面的返回鍵先問這裡（GUI 執行緒）：正在等主機的話取消並回 true
    static bool cancelReconnectOnBack();

    Q_INVOKABLE bool launch(const QString& hostAddress, const QString& probeHost, int probePort,
                            const QString& appName, bool takeover);

    // §VR-PLAYER（2026-10-19）：影片模式。另開子行程 `viplestream play [--vr-format F] [--title T] [--audio-url A] -- <來源>`，
    // 不需要主機、不做往返時間檢查、和 VR 模式的開關無關（在桌面模式也能用）。GUI 一樣先隱藏、子行程結束再出現。
    // 回傳 false＝沒有接受（已經有子行程在跑、來源空白、這個環境不能跑 XR）
    Q_INVOKABLE bool launchPlayer(const QString& source, const QString& format, const QString& title, const QString& audioSource);

    // §VR-NETBENCH（2026-11-09）：設定頁「測試網路」的一階。另開子行程
    //   stream --display-target pcvr --vr-eye WxW --vr-hz 144 --vr-netbench <resultPath> --vr-netbench-secs N -- <主機> "VR Network Test"
    // 不做往返時間檢查（測試本身就是在量網路）。子行程不寫回偏好設定、不碰網路狀態。回傳 false＝沒有接受
    bool launchNetBenchStep(const QString& hostAddress, int eye, int seconds, const QString& resultPath);
    // §VR-NETBENCH：網路測試的一階逾時（子行程沒有自己結束）時強制結束它；結束後照常發 finished()
    void killChild();

    // §VR-PREFLIGHT：對話框的兩個按鈕。不在檢查中時不做事
    Q_INVOKABLE void preflightStartAnyway();
    Q_INVOKABLE void preflightCancel();

signals:
    void vrModeChanged();
    void launchingChanged();
    void shellActiveChanged();
    void shellFocusedChanged();
    void runningChanged();
    void preflightChanged();
    // 子行程結束；error 非空＝異常結束（給 GUI 顯示）
    void finished(int exitCode, const QString& error);
    // 子行程的 XR session 第一次到 VISIBLE／FOCUSED（stderr 的 "VIPLE-XR-STATE <狀態>"）
    void childXrState(const QString& state);

private:
    void onStderr();
    void processEnded(int exitCode, QProcess::ExitStatus status);
    void preflightPassed();
    bool startProcess(const QString& hostAddress, const QString& appName, bool takeover);
    // §VR-HOST-ACTION：HostActionFlow 要開主機桌面／重開 VR（backend/hostactionflow.h）
    void hostActionOpenDesktop();
    void hostActionRelaunchVr(const QString& appName);
    // §VR-COMPAT-RETRY：主機回代碼 26 之後對同一台主機、同一款遊戲自動重開一次
    void compatRetryRelaunch(const QString& appName);
    // §AUTO-RECONNECT：桌面串流的子行程因為網路斷掉而結束：等主機回來再重開；等不到就顯示 error
    void beginReconnect(const autoreconnect::ChildTarget& target, const QString& error);
    void reconnectFinished(bool hostReady);
    // 開子行程（VR 串流與影片模式共用）；what 只給 log
    bool startChild(const QStringList& args, const QString& what);
    // 影片模式的結束碼 → 給使用者看的錯誤（空＝正常結束）
    QString playerError(int exitCode, bool crashed) const;
    void inProcessPlayerEnded(int exitCode, const QString& error);
    // §VR-SHELL-LAUNCHING：why 只給 log
    void setLaunching(bool on, const QString& app, const char* why);
    // §TIPS：替接下來這一場挑一條操作說明（在 setLaunching(true) 與 startChild 之前）。vr＝VR 串流，否則是 2D 串流
    void pickLaunchTip(bool vr);

    bool m_VrMode = false;
    QProcess* m_Proc = nullptr;
    QByteArray m_StderrPartial;   // 還沒湊成一整行的 stderr
    QString m_LastError;          // 子行程最後一行給使用者看的錯誤（"Stream failed:"／"Stream error:" 等）
    bool m_ChildIsPlayer = false; // 目前（或剛結束）的子行程是影片模式（結束碼的意思不同）
    bool m_ChildIsDesktop = false; // 目前（或剛結束）的子行程是 2D 串流的 XR 虛擬螢幕（錯誤訊息不寫「VR 串流」）
    bool m_InProcessPlayer = false; // §VR-SHELL：影片模式正在 VR 介面的 session 裡播（沒有子行程）
    bool m_InProcessStream = false; // §VIPLE-QUEST-SHELL：PCVR／XR 桌面串流在同一個行程裡跑（Android，沒有子行程）
    bool m_Launching = false;       // §VR-SHELL-LAUNCHING
    // §REVIEW-1119：start() 失敗時 errorOccurred(FailedToStart) 是同步進來的。用來讓 startChild 回 false。
    bool m_StartFailed = false;
    QString m_LaunchingApp;

    // §VR-HOST-ACTION：最近一次 VR 串流的主機（桌面與重開 VR 用）、子行程回報的記號
    QString m_LastVrAddress;
    QString m_LastVrProbeHost;
    int m_LastVrProbePort = 0;
    QString m_LastVrApp;
    VrHostHold::Target m_LastVrTarget;
    bool m_ChildHostAction = false;      // VR 子行程印了 kChildHostActionMarker
    bool m_ChildIsHostActionDesktop = false;  // 目前（或剛結束）的子行程是為了 HOLD 開的桌面
    bool m_NextVrHostAction = false;     // 下一個 VR 子行程帶 --vr-host-action（從 HOLD 回 VR）
    // §VR-COMPAT-RETRY：VR 子行程印了 vrcompatretry::kChildMarker（主機回代碼 26）；每次點遊戲最多自動重開一次
    bool m_ChildCompatNextMode = false;
    vrcompatretry::Gate m_CompatRetry;
    bool m_CompatRetrying = false;       // 正在自動重開（launch() 不重設閘門、遮罩換句子）

    // §AUTO-RECONNECT：最近一次桌面串流的主機與 app、子行程印的記號、正在等的那一次
    QString m_LastDesktopAddress;
    QString m_LastDesktopApp;
    QString m_LastDesktopUuid;
    autoreconnect::ChildTarget m_ChildNetLost;
    SessionReconnector* m_Reconnector = nullptr;
    bool m_Reconnecting = false;
    QString m_ReconnectError;

    // §VR-PREFLIGHT：檢查通過之後要開的那一場
    VrPreflightCheck* m_Preflight = nullptr;
    QString m_PendingAddress;
    QString m_PendingApp;
    bool m_PendingTakeover = false;
};

// main.cpp 實作（§SINGLE-INST）：Linux 的單一實例鎖。VR 子行程是同一支程式，GUI 開它之前先放鎖、它結束後再
// 拿回，否則子行程一定被自己的 GUI 擋下（"already running"）。拿不回來（別的實例趁隙拿走）回 false。
void singleInstanceReleaseForChild();
bool singleInstanceReacquire();
