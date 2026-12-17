// VipleStream 2.0 §VR-PLAYER — 頭盔影片模式的一場播放：XrContext（β 虛擬螢幕，不經串流 Session）＋MediaPipeline＋控制列。
//
// 流程（全部在自己的工作執行緒，GUI 執行緒只收 finished）：
//   1. 帶起 XR（Options.player：一律 quad、暫停不算 stale、有控制列）；XR 起不來就結束。
//   2. 開影片（網址要連線，這段時間頭盔裡是 loading 螢幕）；判斷畫面格式（playerformat.h）。
//   3. 呈現迴圈：照影音時鐘與 XR 的顯示格點（playersync.h）把每一張解好的幀交給 XrVideo；處理控制。
//   4. 播完、按「離開」、XR session 結束（使用者從 SteamVR 選單離開）、或發生錯誤就收尾：記下播到哪裡、關 XR。
//
// 控制：控制器的選單鍵切換控制列；扳機點螢幕也是；控制列上的按鈕與時間軸用射線點；搖桿左右＝後退／前進 10 秒
// （按住每 0.5 秒再跳一次）、上下＝音量。播放中 5 秒沒動控制列就自動收起，暫停時一直顯示。
//
// 連線比影片需要的慢時（§VR-PLAYER-BUF，playerbuffer.h）：停下來存，影像下緣顯示原因（需要與收到的速率）與進度。
//
// log：[VIPLE-PLAYER]（開檔、格式、每 10 秒一行：位置、交出／丟掉／晚了、每張佔幾格的分布、時鐘誤差、緩衝、解碼）、
// [VIPLE-PLAYER-BUF]（停下來存、續播、畫面上的說明、音軌的缺口）。

#pragma once

#include <QList>
#include <QObject>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "mediapipeline.h"
#include "formatprobe.h"  // §VR-PLAYER-DETECT
#include "playerformat.h"
#include "playerpanel.h"
#include "playersync.h"

class XrContext;

namespace player {

class PlayerSession : public QObject
{
    Q_OBJECT

public:
    struct Config {
        QString source;            // 本機路徑或網址
        QString audioSource;       // 另一條音訊網址（V4：網站的影像、音訊分開）
        QString title;             // 控制列上的名稱（空＝用中繼資料或檔名）
        QString format = QStringLiteral("auto");  // playerfmt 的名稱或 auto
        double startSec = 0.0;
        float volume = 1.0f;
        int screenPreset = 1;      // 0 小、1 中、2 大
        bool hwDecode = true;
        // dev
        int durationSec = 0;       // >0：播這麼多秒就結束（無人驗測）
        bool noXr = false;         // 不帶起 XR：用假的 120 Hz 格點跑整條管線（開發機／builder 驗測）
        QString testScript;        // "秒:指令,…"（見 .cpp 的 runTestScript）
        QString dumpPanelPath;     // 第一次畫控制列時存一張 PNG
        QString dumpFramePath;     // XrContext 的 --xr-dump-frame
        bool testPointer = false;  // XrContext 的合成射線
        int traceFrames = 0;       // >0：前 N 張交出的幀各印一行（時鐘、格點、鎖相）
        QString userAgent;
        QString httpHeaders;
        QString xrRuntimeJson;     // dev：只影響這個行程的 OpenXR runtime（同 stream 的 --xr-runtime-json）
        // §VR-SHELL（A2）：用頭盔 VR 介面（backend/xrshell.cpp）已經在跑的 XR session，不自己帶起、結束時不關（只把介面
        // 換回來）。這時控制器輸入由 VR 介面轉進下面的 input*()。nullptr＝自己開（viplestream play）
        XrContext* sharedXr = nullptr;
    };

    explicit PlayerSession(const Config& config, QObject* parent = nullptr);
    ~PlayerSession() override;

    void start();
    // 任何執行緒：要求結束（GUI 被關、收到 SIGTERM）
    void requestStop();

    // 控制器輸入（XR frame thread 呼叫；自己開 XR 時由自己的 inputSink 轉進來，共用 VR 介面的 session 時由 VR 介面轉進來）。
    // button 是 XrInputSink::PlayerButton 的值
    void inputButton(int button);
    void inputMenu();
    void inputStick(float x, float y);
    void inputPanel(float u, float v);
    void inputPanelClick(float u, float v);
    // §VR-SHELL：螢幕已經換成影像（之前控制器輸入還是給 VR 介面）。任何執行緒
    bool videoShown() const { return m_VideoShown.load(std::memory_order_acquire); }

signals:
    // exitCode：0 正常（播完、使用者離開）、2 XR 起不來、3 影片開不了或讀取失敗、4 XR session 中途結束
    void finished(int exitCode, const QString& error);

private:
    // §REVIEW-1215 R056：時間軸點擊改送比例（SeekFrac），由播放器執行緒用目前片長換算，XR 執行緒不再碰 m_Media.info()
    enum class Cmd { TogglePause, Seek, SeekRel, SeekFrac, Volume, VolumeRel, Format, Screen, Recenter, Exit, TogglePanel, ShowPanel,
                     DepthRel, Quality, Subtitle };
    struct Command {
        Cmd cmd;
        double value = 0.0;
    };

    void threadMain();
    int run(QString* error);
    void post(Cmd c, double v = 0.0);
    void handleCommands();
    void onPanelClick(float u, float v);
    void onStick(float x, float y);
    void updatePanel(bool force);
    void applyFormat();
    void applyScreen();
    // §VR-PLAYER-DETECT：畫面分析做完了就再判斷一次（播放器執行緒，每圈呼叫）
    void pollDetect();
    void logWindow(uint64_t nowNs, bool final);
    void runTestScript(double elapsedSec);

    Config m_Config;
    std::thread m_Thread;
    std::atomic<bool> m_Stop{false};
    XrContext* m_Xr = nullptr;
    bool m_OwnXr = true;        // §VR-SHELL：m_Xr 是自己帶起的（false＝VR 介面的，結束時不關）
    std::atomic<bool> m_VideoShown{false};  // §VR-SHELL：已經把螢幕從介面換成影像（第一張要交出去的時候才換，載入時介面還在）
    void showVideo();
    bool xrLayoutLive() const;
    MediaPipeline m_Media;

    std::mutex m_CmdMutex;
    std::deque<Command> m_Cmds;

    // 只在播放器執行緒
    playerfmt::Format m_Format;
    playerfmt::Source m_FormatSource = playerfmt::Source::Default;
    // §VR-PLAYER-DETECT（2026-12-01）：自動判斷。開片時先用中繼資料＋檔名＋資料夾判斷（m_DetectInputs），同時另一條執行緒解幾張
    // 畫面（m_ProbeThread）；分析完再判斷一次，結果不同而且有把握（或原本只是預設）就換。控制列的「格式」鈕在自動判斷之後
    // 先照判斷的名次換（m_FormatOrder），之後才是固定的清單
    playerdetect::Inputs m_DetectInputs;
    double m_DetectConf = 1.0;
    bool m_DetectPending = false;   // 播放器執行緒：在等畫面分析
    bool m_FormatTouched = false;   // 使用者在這一場換過格式（畫面分析的結果就不套用）
    std::vector<std::string> m_FormatOrder;
    void keepFormatInOrder();      // 目前套用的格式排到 m_FormatOrder 第 0 名（只在播放器執行緒）
    QString m_FolderKey;            // 同一個資料夾手動選過的格式存在這裡（設定的鍵）
    std::thread m_ProbeThread;
    std::mutex m_ProbeMutex;
    player::MediaPipeline* m_ProbeMedia = nullptr;  // m_ProbeMutex：結束時要 abort
    bool m_ProbeDone = false;                       // m_ProbeMutex
    bool m_ProbeOk = false;                         // m_ProbeMutex
    std::string m_ProbeErr;                         // m_ProbeMutex
    playerprobe::Result m_ProbeResult;              // m_ProbeMutex
    // §VR-PLAYER-BUF：抓畫面的連線等播放存夠了才開始（playerbuffer::linkToSpare），不跟剛開始播搶線路
    std::condition_variable m_ProbeCv;
    bool m_ProbeGo = false;                         // m_ProbeMutex
    bool m_ProbeCancel = false;                     // m_ProbeMutex
    uint64_t m_ProbeWaitNs = 0;                     // 播放器執行緒：從什麼時候開始等（0＝還沒、或已經開始抓了）
    std::atomic<bool> m_Playing{false};             // 進了呈現迴圈（之後由 pollDetect() 決定什麼時候抓）
    void stopProbe();
    bool m_PanelVisible = true;
    uint64_t m_PanelShownNs = 0;     // 最近一次互動（自動收起從這裡算）
    uint64_t m_PanelDrawnNs = 0;
    PlayerPanel::State m_PanelState;
    bool m_PanelDumped = false;
    bool m_Ended = false;
    std::atomic<int> m_Hover{PlayerPanel::None};
    std::atomic<float> m_HoverTimeline{-1.0f};
    std::atomic<uint64_t> m_LastInteractNs{0};
    // 搖桿：上一次觸發的時刻與方向（重複觸發用）
    int m_StickXDir = 0, m_StickYDir = 0;
    // 遠近（搖桿上下；-kDepthMax..kDepthMax，0＝預設）：平面螢幕每格遠 15%（張角不變），180°／360° 每格每眼往外 0.1°。每支片記住
    int m_Depth = 0;
    uint64_t m_StickXNs = 0, m_StickYNs = 0;
    // 測試腳本
    int m_TestStep = 0;
    uint64_t m_StartNs = 0;

    // 10 秒視窗統計
    uint64_t m_WinStartNs = 0;
    uint32_t m_Submitted = 0, m_Dropped = 0, m_Late = 0, m_Previews = 0;
    uint32_t m_SlotHist[8] = {};     // 相鄰兩張相差幾格：1..6、7＝更多、0＝同一格或倒退
    int64_t m_LastSlotAbs = INT64_MIN;  // 上一張交出的那一張排到的格點時刻（steady ns）
    float m_LeadMinMs = 1e9f;        // 交出時距離挑影像還有多久（最小）
    int m_Traced = 0;

    // ── 網站影片的畫質與字幕（2026-11-02 使用者要求 VR 播放時也能用 YouTube 的設定）──
    struct VideoChoice {
        QString label;
        QString url;
    };
    struct SubTrack {
        QString lang;
        QString name;
        QString url;
        bool automatic = false;
    };
    struct Cue {
        double startSec = 0.0;
        double endSec = 0.0;
        QString text;
    };
    QList<VideoChoice> m_WebVideo;   // 由高到低；空＝不能換
    int m_WebVideoIdx = -1;
    int m_ReopenTo = -1;             // >=0：呈現迴圈要換成這個畫質（重開影像，從目前位置接著播）
    QList<SubTrack> m_WebSubs;
    int m_SubIdx = -1;               // -1＝關
    void selectSubtitle(int idx);
    void updateSubtitle();
    // §VR-PLAYER-BUF：說明與進度畫在字幕的位置（停下來存的時候字幕不會動，不會打架）
    void showBufferNotice(const playerbuffer::Status& b, uint64_t nowNs);
    static QString bufferLabel(const playerbuffer::Status& b);
    QString m_NoticeText;            // 目前的說明；空＝沒有在顯示，或不是連線太慢
    uint64_t m_NoticeNs = 0;         // 上次換數字的時刻
    bool m_NoticeLogged = false;     // 這一次顯示記過 log 了
    void updateLabels();
    // §REVIEW-1215 R056：帶入取消旗標，requestStop() 時可中斷進行中的字幕下載（原本最多拖 10 秒）
    static std::vector<Cue> fetchCues(const QString& url, const std::atomic<bool>* cancel);
    std::thread m_SubThread;         // 下載字幕（json3）
    std::mutex m_SubMutex;
    std::vector<Cue> m_Cues;         // m_SubMutex
    int m_CuesGen = 0;               // m_SubMutex：下載完成時對得上才收
    int m_SubGen = 0;                // 播放器執行緒
    QString m_SubShown;              // 目前顯示的字幕文字（播放器執行緒）
    uint64_t m_SubCheckedNs = 0;
    bool m_SubDumped = false;
};

}  // namespace player
