#pragma once

#include <QSemaphore>
#include <QQuickWindow>

#include <atomic>
#include <mutex>
#include <thread>
#include <functional>
#include <vector>

#include <Limelight.h>
#include <opus_multistream.h>
#include "settings/streamingpreferences.h"
#include "input/input.h"
#include "input/sc_hid.h"
#include "wifiscanblock.h"  // §WIFI-SCANBLOCK
#include "framehotspot.h"   // §FRAME-HOTSPOT-PAUSE
#include "frucsession.h"    // §FRUC-SESSION
#include "transfer/xfer_impact.h"  // §XFER-IMPACT：傳檔前／中／後 30 秒的 RTT 與碼率
#include "video/decoder.h"
#include "audio/renderers/renderer.h"
#include "audio/audioretrypolicy.h"  // §LOGFIX-1212
#include "audio/miccapture.h"  // §VR-MIC
#include "video/overlaymanager.h"
#include "vr/vrlaunchparams.h"
#include "vr/vrtracking.h"

namespace FlatMv {
struct FrameDecision;  // video/flatmvstore.h
}

class SupportedVideoFormatList : public QList<int>
{
public:
    operator int() const
    {
        int value = 0;

        for (const int v : *this) {
            value |= v;
        }

        return value;
    }

    void
    removeByMask(int mask)
    {
        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                this->removeAt(i);
            }
            else {
                i++;
            }
        }
    }

    void
    deprioritizeByMask(int mask)
    {
        QList<int> deprioritizedList;

        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                deprioritizedList.append(this->takeAt(i));
            }
            else {
                i++;
            }
        }

        this->append(std::move(deprioritizedList));
    }

    int maskByServerCodecModes(int serverCodecModes)
    {
        int mask = 0;

        const QMap<int, int> mapping = {
            {SCM_H264, VIDEO_FORMAT_H264},
            {SCM_H264_HIGH8_444, VIDEO_FORMAT_H264_HIGH8_444},
            {SCM_HEVC, VIDEO_FORMAT_H265},
            {SCM_HEVC_MAIN10, VIDEO_FORMAT_H265_MAIN10},
            {SCM_HEVC_REXT8_444, VIDEO_FORMAT_H265_REXT8_444},
            {SCM_HEVC_REXT10_444, VIDEO_FORMAT_H265_REXT10_444},
            {SCM_AV1_MAIN8, VIDEO_FORMAT_AV1_MAIN8},
            {SCM_AV1_MAIN10, VIDEO_FORMAT_AV1_MAIN10},
            {SCM_AV1_HIGH8_444, VIDEO_FORMAT_AV1_HIGH8_444},
            {SCM_AV1_HIGH10_444, VIDEO_FORMAT_AV1_HIGH10_444},
            {SCM_PYROWAVE_MAIN8, VIDEO_FORMAT_PYROWAVE_MAIN8},
            {SCM_PYROWAVE_MAIN10, VIDEO_FORMAT_PYROWAVE_MAIN10},
            {SCM_PYROWAVE_444_8, VIDEO_FORMAT_PYROWAVE_444_8},
            {SCM_PYROWAVE_444_10, VIDEO_FORMAT_PYROWAVE_444_10},
        };

        for (QMap<int, int>::const_iterator it = mapping.cbegin(); it != mapping.cend(); ++it) {
            if (serverCodecModes & it.key()) {
                mask |= it.value();
                serverCodecModes &= ~it.key();
            }
        }

        // Make sure nobody forgets to update this for new SCM values
        // §REVIEW-1103：原本是 SDL_assert——host 宣告了 client 不認識的位元時 debug 建置會中斷（release 是空的）。
        // 未知位元本來就被 mask 掉、行為正確，改成記一次 log。
        if (serverCodecModes != 0) {
            static bool s_Logged = false;
            if (!s_Logged) {
                s_Logged = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Host advertised unknown server codec mode bits: 0x%x (ignored)",
                            serverCodecModes);
            }
        }

        int val = *this;
        return val & mask;
    }
};

class XrContext;  // §VR M3a X1（streaming/xr/xrcontext.h，只在 HAVE_OPENXR 建置）

class Session : public QObject
{
    Q_OBJECT

    friend class SdlInputHandler;
    friend class DeferredSessionCleanupTask;
    friend class AsyncConnectionStartThread;
    friend class SessionReconnector;

public:
    explicit Session(NvComputer* computer, NvApp& app, StreamingPreferences *preferences = nullptr,
                     bool takeover = false);
    virtual ~Session();

    Q_INVOKABLE bool initialize(QQuickWindow* qtWindow);
    Q_INVOKABLE void start();
    // §RELEASE-GATE：串流頁在 start() 真正開始之前被離開時呼叫。回 true＝不會再開始、也不會有 readyForDeletion，
    // 呼叫端可以放掉這個物件；已經開始的場次不受影響、回 false
    Q_INVOKABLE bool cancelStart();
    Q_INVOKABLE void interrupt();
    // 這則啟動警告是不是第一次顯示；QML 只為第一次的警告多等
    Q_INVOKABLE bool noteLaunchWarningShown(QString text);
    // §AUTO-RECONNECT：這一場是不是因為網路斷掉而結束、可以等主機回來自動接回（sessionFinished 時由串流頁問；GUI 執行緒）
    Q_INVOKABLE bool canAutoReconnect() const;
    Q_PROPERTY(QStringList launchWarnings MEMBER m_LaunchWarnings NOTIFY launchWarningsChanged);

    static
    void getDecoderInfo(SDL_Window* window,
                        bool& isHardwareAccelerated, bool& isFullScreenOnly,
                        bool& isHdrSupported, QSize& maxResolution);

    static Session* get()
    {
        return s_ActiveSession;
    }

    // §FRUC-SESSION：補幀不能用（或停下來）的原因，任意執行緒；主迴圈顯示一次提示。同時有兩個就顯示後到的
    void notifyInterpolation(FrucSession::Reason reason) { m_InterpolationNotice.store(static_cast<int>(reason)); }
    // §FRUC-SESSION：把 FlatMv::evaluateFrame()／stopInterpolation() 的結果送出去（請主機改幀率、提示使用者）。任意執行緒，
    // 但要等串流開始之後：LiRequestFpsChange 在那之前不會送、也不會回報，而幀率已經記成改過了
    void applyFrucDecision(const FlatMv::FrameDecision& decision);

    // §DEC-NOMEM：解碼執行緒印第一筆 ENOMEM 時讀（1 起算）。成功解出任何一張時歸零。
    int hardwareDecoderNomemAttempt() const
    {
        return m_HwDecNomemFailedStarts.load(std::memory_order_acquire) + 1;
    }
    void clearHardwareDecoderNomemFailures()
    {
        m_HwDecNomemFailedStarts.store(0, std::memory_order_release);
    }

    // §VR-SHELL：同一個程式只能有一個 XR session。頭盔 VR 介面（backend/xrshell.cpp）設這個鉤子：串流第一次要開
    // XrContext 之前呼叫 hook(true)（同步，介面先關掉自己的 session），整場串流結束後呼叫 hook(false)。任何執行緒呼叫
    static void setXrOwnerHook(std::function<void(bool sessionWantsXr)> hook);

    Overlay::OverlayManager& getOverlayManager()
    {
        return m_OverlayManager;
    }

    // VipleStream: connection quality flag for renderer (atomic, thread-safe)
    bool isConnectionPoor() const { return m_ConnectionPoor.load(); }

    // VipleStream §LOGHYG-WARN: status overlay 警告的共用 gate——尊重使用者
    // 的 connectionWarnings 偏好、且不蓋掉 mouse emulation 的常駐提示（與
    // clConnectionStatusUpdate 同兩道檢查）。供 ffmpeg.cpp 等 decoder 端呼叫。
    bool shouldShowStatusOverlayWarning() const
    {
        return m_Preferences->connectionWarnings && m_MouseEmulationRefCount == 0;
    }

    // VipleStream: access computer info for overlay display
    NvComputer* getComputer() const { return m_Computer; }

    // VipleStream: original user-requested FPS (before FRUC halving)
    int getOriginalFps() const { return m_OriginalFps; }

    // VipleStream §ABR: expose stream config for overlay
    // §RELAY-WS-RATE：經中繼的 WebSocket 時 bitrate 只是起跑值，疊層要顯示使用者設定的碼率
    int getConfiguredBitrateKbps() const
    {
        return m_StreamConfig.tunnelMaxBitrateKbps > 0 ? m_StreamConfig.tunnelMaxBitrateKbps : m_StreamConfig.bitrate;
    }
    bool getAutoAdjustBitrate() const { return m_StreamConfig.autoAdjustBitrate != 0; }

    // §XFER-IMPACT：FFmpeg 每秒統計 tick 呼叫。沒有檔案傳輸 client 的場次直接跳過。
    bool fileTransferImpactEnabled() const { return m_XferImpactEnabled.load(std::memory_order_relaxed); }
    void sampleFileTransferImpact(uint64_t nowUs, double rttMs, double bitrateMbps);
    // 檔案傳輸 worker 執行緒在實際開始／結束傳輸時呼叫（true＝開始）
    void noteFileTransferActivity(bool active);
    // 收尾時把還沒滿 30 秒的視窗收成一行（每場最多一行）
    void flushFileTransferImpact();

    void flushWindowEvents();

    void setShouldExit(bool quitHostApp = false);

signals:
    void stageStarting(QString stage);

    void stageFailed(QString stage, int errorCode, QString failingPorts);

    void connectionStarted();

    void displayLaunchError(QString text);

    void quitStarting();

    void sessionFinished(int portTestResult);

    // Emitted after sessionFinished() when the session is ready to be destroyed
    void readyForDeletion();

    void launchWarningsChanged();

    // §RELEASE-GATE：start() 在等上一場清理。true＝已經等了一陣子（還可以離開）；false＝等完了，這一場馬上要開始。
    // 只在主執行緒發；false 是同步處理完才往下走（串流頁要先關掉介面的手把導覽，SDL 的手把才交給這一場）
    void previousSessionWait(bool waiting);

private:
    void exec();

    // §DEC-NOMEM：即將刪掉的解碼器若是「硬體、一張都沒解出、連續失敗、這一輪有 ENOMEM」，計一次。
    // 回傳 true＝已經連續兩次，呼叫端不要重建、結束這一場。
    bool hardwareDecoderNomemGiveUp(IVideoDecoder* decoder);

    void pollScHidHotplug();   // §SC-HOTPLUG

    bool startConnectionAsync();

    bool validateLaunch(SDL_Window* testWindow);

    void emitLaunchWarning(QString text);

    bool populateDecoderProperties(SDL_Window* window);

    IAudioRenderer* createAudioRenderer(const POPUS_MULTISTREAM_CONFIGURATION opusConfig);

    bool initializeAudioRenderer(bool logInitialOpen = false);

    bool testAudio(int audioConfiguration);

    int getAudioRendererCapabilities(int audioConfiguration);

    void getWindowDimensions(int& x, int& y,
                             int& width, int& height);

    // 串流視窗會開在哪個 SDL display（已有視窗用它所在的；否則跟 Qt UI 同一台）
    int getStreamDisplayIndex();

    // §H.4-AUTO：解析度／更新率「自動（本機螢幕最佳）」→ 本機值與 host 回報最高值取小
    void resolveAutoDisplayMode();
    // §H.4-AUTO：XR 桌面自動更新率＝XR runtime 實際顯示更新率（XrContext bring-up 後才量得到）
    void applyXrDesktopAutoFps();
    // §RES-BITRATE：由目前的 m_StreamConfig 寬高、m_OriginalFps、4:4:4、補幀推導這一場的碼率。
    // 每個會改寬高／fps／4:4:4／傳輸上限的地方改完都呼叫它；冪等。PCVR 的碼率（VR 預設）不重算，只套上限。
    void refreshSessionBitrate(const char* why);
    // §RES-BITRATE：開場判定一次「碼率跟著預設值」（initialize 開頭、任何改寫之前）
    void decideBitrateFollowsDefault();
    // §FRUC-SESSION：這一場不補幀，改向主機要完整幀率（連同預設碼率）。只在幀率送給主機（RTSP）之前呼叫；
    // 重複呼叫無害，以第一個原因為準。notify=false＝不提示使用者（手動幀率太低，不是頭盔面板的問題）
    void dropInterpolation(FrucSession::Reason reason, bool notify = true);
    // §FLAT-FRUC-SRV：/launch、/resume 怎麼談補幀，直連與中繼共用。要求：接在後面的參數，這一場不打算補就是空字串；
    // 回覆：主機沒回（舊主機）或不是 1 都是拒絕，改收完整幀率（實際幀率在 RTSP 才送，還來得及）
    QString interpolationLaunchQuery() const;
    // §VIEW-PHASE：這一場每個螢幕更新週期剛好顯示一張（Windows、開畫面同步與節拍、沒補幀、更新率等於張數）
    // → 請主機把螢幕開到兩倍，才有空間調擷取的時刻。start() 在主執行緒算好，連線執行緒只讀。
    void decideViewPhaseLocked();
    QString viewPhaseLockedQuery() const { return m_ViewPhaseLocked ? QStringLiteral("&viewPhaseLocked=1") : QString(); }
    bool m_ViewPhaseLocked = false;
    void applyInterpolationReply(const QString& response);
    // §FRUC-SESSION：主迴圈取走等著顯示的原因，換成要顯示的字（UTF-8）；沒有或不用講就是空的
    QByteArray takeInterpolationNotice();

    void toggleFullscreen();
    void toggleFRUC();

    // §VR M3a X3：XR 虛擬螢幕重新置中（熱鍵 Ctrl+Alt+Shift+R／SDL_CODE_XR_RECENTER）
    void xrRecenter();
    // §VR M3a：XR 虛擬鍵盤開關（熱鍵 Ctrl+Alt+Shift+K）
    void xrToggleKeyboard();
    // §VR M3a X4：XR FOCUSED 時平面視窗的滑鼠事件交給射線（鍵盤照常）
    bool xrOwnsMouse() const;
    // §XR-HOTKEYS／§XR-SCREEN-SIZE（2026-12-01）：XR 桌面的螢幕大小與快捷鍵說明面板（main thread；狀態在 session.cpp 的
    // s_XrHelp，不放成員：這個標頭被大量引用）
    void xrHotkeyAction(int action, int source);
    void xrHotkeyPrefix(bool held, int source);
    void xrHelpStart(bool isRebuild);
    void xrHelpTick();
    void xrHelpNoteEvent(const SDL_Event& ev);
    // §VR-HUD（2026-12-17）：VR 場次的「串流狀態」面板（main thread；狀態在 session.cpp 的 s_VrStatus，理由同上）
    void vrStatusReset();                    // 新的一場（/launch 之前）
    void vrStatusTick();                     // 主迴圈每圈：每秒收集一次、決定顯示與收起、每 10 秒一行 [VIPLE-VR-HUD]
    void vrStatusToggle(const char* source); // 快捷鍵：看得到就收起來，看不到就一直顯示（只管這一場）

    // §N.6 (v1.4.103) — in-session cancel current file transfer (Ctrl+Alt+Shift+T).
    // Web UI 重新整理 / 等 stream 結束已可中止 transfer; 本 method 提供 keystroke
    // shortcut 接口給 SdlInputHandler::performSpecialKeyCombo dispatch.
    void cancelFileTransfer();

    void notifyMouseEmulationMode(bool enabled);

    void updateOptimalWindowDisplayMode();

    enum class DecoderAvailability {
        None,
        Software,
        Hardware
    };

    // 不是 static：探測結果與真的建過解碼器時的屬性都記在這個 Session 上（見 m_ProbeCache、m_ProbedDecoderProps）
    DecoderAvailability getDecoderAvailability(SDL_Window* window,
                                               StreamingPreferences::VideoDecoderSelection vds,
                                               int videoFormat, int width, int height, int frameRate);

    // §REVIEW-1204 U015#1：getDecoderAvailability() 的結果只記在這個 Session 的這一次 initialize()（開頭清掉）。
    // 鍵是同一場裡各次探測之間會不同的 chooseDecoder() 參數：格式（已分出 codec、10-bit／HDR、4:4:4）、解碼器選擇、
    // 寬、高、fps。其他會影響結果的東西（偏好裡的 renderer、這一場打不打算補幀、測試視窗）在一次
    // initialize() 裡不變，但場與場之間會變，所以不能跨場。原本是行程層級的 static、鍵只有格式與解碼器選擇：同一個行程的
    // 下一場沿用上一場的結果——平面 1080p 探到的硬解被 VR 打包解析度的 AV1 閘門拿去用、一次暫時性的失敗留到程式結束、
    // 換過 renderer／補幀設定也照舊回答。同一場裡重複的探測仍然只建一次測試解碼器（§STARTUP-PERF 要省的是這個）；
    // 代價是同一個行程的第二場起要和第一場一樣重新探測
    struct ProbeCacheEntry {
        int videoFormat;
        int vds;
        int width;
        int height;
        int frameRate;
        DecoderAvailability result;
    };
    std::vector<ProbeCacheEntry> m_ProbeCache;

    // §PERF-1113 A5：這一次 initialize() 的探測真的建過解碼器時記下它的屬性，populateDecoderProperties() 的
    // 五項（格式、解碼器選擇、寬、高、fps）都相同就沿用，不再為了讀這四個值多建一次完整的測試解碼器。
    // 和 m_ProbeCache 一樣只活在這個 Session 的這一次 initialize()，不可以做成行程層級——同一個行程的下一場若換過
    // renderer 設定，會沿用上一場 renderer 的 RFI 能力與色彩範圍（破圖、黑位偏移）
    struct ProbedDecoderProps {
        int videoFormat;
        int vds;
        int width;
        int height;
        int frameRate;
        int capabilities;
        int colorSpace;
        int colorRange;
        bool alwaysFullScreen;
    };
    std::vector<ProbedDecoderProps> m_ProbedDecoderProps;

    // §DEC-PROBE-STORE（decprobestore.h）：頭盔上「硬體解碼成功」的探測結果跨場保存。上面兩個場內快取沒有的才問它；
    // 不能用（不是頭盔、有開發用的環境變數、這個行程的硬體解碼器配不到記憶體）時鍵是空字串
    std::string storedProbeKey(StreamingPreferences::VideoDecoderSelection vds,
                               int videoFormat, int width, int height, int frameRate) const;
    static void dropStoredProbes(const char* why);

    // §VR-DUAL-OFFER（2026-12-09）：VR 鎖定 AV1、又以 vrDualCodecs 提了 HEVC 的一幀兩張時，記下要換過去的 HEVC 格式與它的
    // 解碼器屬性（initialize() 在主執行緒探測時記；host 回 codec=hevc 時連線執行緒在 LiStartConnection 之前套用）。
    // 格式 0＝沒提；屬性沒探到時 m_VrDualHevcPropsValid 是 false，換格式時沿用 AV1 那一份
    // §VR-AV1-DEFAULT（2026-12-17）：host 在「AV1 這次不能用」時也會回 codec=hevc（沒有 dual=1），同一條路
    int m_VrDualHevcFormat = 0;
    // §VR-AV1-DEFAULT：使用者強制 AV1、而雙顯卡選「啟用」時，validateLaunch 把 HEVC 從清單拿掉之前先記下的 HEVC 格式
    // （host 編得出的第一個；0＝沒有或不適用）。只給 vrDualCodecs 用，不會讓單卡的場次改用 HEVC
    int m_VrForcedAv1HevcFormat = 0;
    ProbedDecoderProps m_VrDualHevcProps {};
    bool m_VrDualHevcPropsValid = false;

    static
    bool chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                       SDL_Window* window, int videoFormat, int width, int height,
                       int frameRate, bool enableVsync, bool enableFramePacing,
                       bool testOnly,
                       IVideoDecoder*& chosenDecoder,
                       XrContext* xr = nullptr,  // §VR M3a X2：真正串流的 decoder 才傳
                       bool viewPhase = false);  // §VIEW-PHASE：協商成功才傳

    static
    void clStageStarting(int stage);

    static
    void clStageFailed(int stage, int errorCode);

    static
    void clConnectionTerminated(int errorCode);

    static
    void clLogMessage(const char* format, ...);

    static
    void clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor);

    static
    void clConnectionStatusUpdate(int connectionStatus);

    // §REVIEW-1127 qt_stream #3：主執行緒處理 clConnectionStatusUpdate 推來的 overlay 更新
    void handleConnectionStatusOverlay(int connectionStatus);

    // §XFER-PICK：檔案傳輸的 client 端選檔視窗開／關（主執行緒；FileTransferClient 從 worker 推 SDL 事件過來）
    void handleXferPickerUi(bool open);

    static
    void clSetHdrMode(bool enabled);

    static
    void clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger);

    static
    void clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz);

    static
    void clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b);

    static
    void clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right);

    static
    void clScHidFeatureRequest(uint8_t reportId, uint8_t op, uint8_t seq,
                               const uint8_t* query, uint8_t queryLen);  // §SC-HID

    static
    void clVrMessage(const uint8_t* tlv, int length);  // §VR 0x5508

    static
    void clClientCursor(const VipleCcState* state, const VipleCcShapeChunk* chunk);  // §CLIENT-CURSOR 0x5516

    // §CLIENT-CURSOR：主執行緒處理轉送來的游標狀態／形狀（payload 由 clClientCursor 配置）
    void handleClientCursorEvent(bool isState, const VipleCcState& state, const VipleCcShapeChunk& chunk);

    // §VR：主執行緒處理 VR_S2C（由 clVrMessage 包成 SDL_USEREVENT 送來）
    void handleVrMessage(const uint8_t* tlv, int length);

    // §VR：決定這次要不要以 PCVR 啟動（server 能力＋client pose 來源）
    void decideVrRequest();

    // §VR-LAUNCHER：PCVR 而且沒有平面視窗可用（§VR-HEADLESS 清掉了 DISPLAY／WAYLAND_DISPLAY，或本來就沒有）。
    // 這時「退回平面串流（不變式 5）」等於看不見的串流——host 上的遊戲照跑、使用者什麼都看不到——改成啟動失敗。
    bool pcvrCannotFallBackToFlat() const;

    // 記下退回平面的原因：無頭時變成 m_VrNoFlatError（initialize() 以啟動錯誤結束）
    void vrFallBackToFlat(const QString& userMessage);

    // §VR-LAUNCHER：server 編排器回 STATE ERROR 時給使用者看的原因（依 VIPLE_VR_STATE_CODE_*）
    QString vrServerErrorText(unsigned code) const;

    static
    int arInit(int audioConfiguration,
               const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
               void* arContext, int arFlags);

    static
    void arCleanup();

    static
    void arDecodeAndPlaySample(char* sampleData, int sampleLength);

    static
    int drSetup(int videoFormat, int width, int height, int frameRate, void*, int);

    static
    void drCleanup();

    static
    int drSubmitDecodeUnit(PDECODE_UNIT du);

    StreamingPreferences* m_Preferences;
    bool m_IsFullScreen;
    SupportedVideoFormatList m_SupportedVideoFormats; // Sorted in order of descending priority
    STREAM_CONFIGURATION m_StreamConfig;
    DECODER_RENDERER_CALLBACKS m_VideoCallbacks;
    AUDIO_RENDERER_CALLBACKS m_AudioCallbacks;
    NvComputer* m_Computer;
    NvApp m_App;
    SDL_Window* m_Window;
    IVideoDecoder* m_VideoDecoder;
    // §DEC-NOMEM：連續「開不起來」的次數。解碼執行緒在第一張成功時歸零，主執行緒在重置時累加。
    std::atomic<int> m_HwDecNomemFailedStarts{0};
    SDL_mutex* m_DecoderLock;
    bool m_AudioDisabled;
    // 主執行緒（焦點變化）寫、音訊解碼執行緒每包讀（opt B042）
    std::atomic<bool> m_AudioMuted;
    Uint32 m_FullScreenFlag;
    QQuickWindow* m_QtWindow;
    std::atomic<bool> m_UnexpectedTermination;
    std::atomic<bool> m_FreshLaunch{false};  // §REVIEW-1223 R8：host 上的 app 是這一場用 /launch 新開的（不是 /resume 接回）
    std::atomic<bool> m_AutoReconnect {false};   // §AUTO-RECONNECT：斷線回呼時照規則判斷過
    std::atomic<bool> m_UnexpectedSeen {false};  // 斷線回呼來過（見 exec() 裡清旗標的地方）
    SdlInputHandler* m_InputHandler;
    // §VR M3a X1：--display-target xr-desktop 時在 startConnectionAsync 開頭建立；bring-up 失敗
    // 就是 nullptr（退回平面，不變式 5）。拆除在 decoder 刪除之後、SDL_DestroyWindow 之前。
    XrContext* m_XrContext = nullptr;
    // §VR-PADMODE／§VR-WHEEL：server 通知的 Xbox 手把模式狀態（只用來決定方向盤提示要不要補一句「手把模式時才有作用」）
    bool m_VrPadModeOn = false;
    bool m_XrPcvr = false;  // M4a R1：XrContext 是 PCVR 模式（projection＋XR tracking）
    void setupXrDesktop();
    void destroyXrContext();
    void releaseXrOwner();  // §VR-SHELL：整場結束，XR 還給 VR 介面
    bool m_XrOwnerHeld = false;
    bool setupXrPcvr();  // M4a R1
    // §VR M3a X5：XR 生命週期（LOSS 重建 ≤3 次、runtime EXITING 退回平面）
    bool createXrContext(bool isRebuild, QString* error);
    void handleXrEnded(int reason);
    void handleXrRebuild(uint32_t generation);
    void scheduleXrRebuild();
    void requestDecoderRecreate();
    int m_XrRebuildAttempt = 0;
    uint32_t m_XrRebuildGeneration = 0;
    SDL_TimerID m_XrRebuildTimer = 0;
    ScHidPassthrough m_ScHid;
    WifiScanBlock m_WifiScanBlock;  // §WIFI-SCANBLOCK：串流期間擋住 Frame 的 Wi-Fi 背景掃描
    FrameHotspot m_FrameHotspot;    // §FRAME-HOTSPOT-PAUSE：經 VPN 的場次暫停 Frame 沒人在用的串流轉接器熱點，結束時還原
    bool m_HotspotFlat = false;     // §HOTSPOT-FLAT：這一場（平面）也開頭盔熱點、把熱點資訊送給 host
    bool m_ViaVpn = false;          // 到 host 的路徑經 VPN（getActiveAddressReachability 回 RI_VPN）
    Uint32 m_ScHidHotplugTick = 0;   // §SC-HOTPLUG：pollScHidHotplug() 的節流
    std::atomic<int> m_MouseEmulationRefCount;  // §REVIEW-1103：主執行緒寫、解碼執行緒讀
    int m_FlushingWindowEventsRef;
    QStringList m_LaunchWarnings;
    bool m_ShouldExit;

    bool m_AsyncConnectionSuccess;
    int m_PortTestResults;

    // VipleStream: UDP tunnel for relay streaming. Lives from session
    // start through exec() teardown so video/audio can flow through
    // the relay for the entire streaming session.
    class RelayUdpTunnel* m_UdpTunnel = nullptr;

    // drSetup 之前 updateOptimalWindowDisplayMode() 就會讀到（opt B045）
    int m_ActiveVideoFormat = 0;
    int m_ActiveVideoWidth = 0;
    int m_ActiveVideoHeight = 0;
    int m_ActiveVideoFrameRate = 0;

    OpusMSDecoder* m_OpusDecoder;
    IAudioRenderer* m_AudioRenderer;
    OPUS_MULTISTREAM_CONFIGURATION m_ActiveAudioConfig;
    OPUS_MULTISTREAM_CONFIGURATION m_OriginalAudioConfig;
    // audio 解碼執行緒遞增、SDL 主迴圈（零音訊偵測）與 teardown 統計讀取，
    // 改 atomic 消除跨執行緒讀寫 race（relaxed 語意即可，僅計數用途）。
    std::atomic<int> m_AudioSampleCount;
    Uint32 m_DropAudioEndTime;
    // §LOGFIX-1212：音訊裝置開啟失敗的退避狀態（1→5→30 秒，原因只印一次）
    AudioRetryPolicy::Backoff m_AudioRetryBackoff;
    Uint32 m_AudioRetryAt = 0;  // 0＝尚未排定下一次重試
    // §AUDIO-OPEN-TIME：初始開啟只記一行；testAudio 的探測耗時累計在同一行
    std::atomic<bool> m_AudioOpenLogged{false};
    std::atomic<uint64_t> m_AudioProbeMs{0};

    Overlay::OverlayManager m_OverlayManager;

    std::atomic<int> m_InterpolationNotice{static_cast<int>(FrucSession::Reason::NoReason)};  // §FRUC-SESSION：等著顯示的原因
public:
    // §VR-LOWBATT：音訊回呼在下一批聲音裡混入「嘟嘟」兩聲（主迴圈要求、音訊執行緒播放）
    std::atomic<bool> m_BeepRequest{false};
    int m_BeepPos = -1;  // 音訊執行緒：目前播到第幾個取樣；-1＝沒在播
private:

    // VipleStream §N — in-stream 雙向檔案傳輸 client（OWNS：session 生命週期內活著）
    class FileTransferClient *m_FileTransferClient = nullptr;
    // §XFER-PICK：開選檔視窗時是我們放開了滑鼠擷取（關掉後要抓回來）
    bool m_XferPickReleasedCapture = false;

    // VipleStream: connection quality for FRUC adaptive behavior
    std::atomic<bool> m_ConnectionPoor{false};

    // VipleStream: 使用者已主動觸發退出（quit combo／關窗／interrupt／
    // setShouldExit）。clConnectionTerminated（common-c 執行緒）據此抑制
    // teardown 期間才到達的誤導性錯誤對話框，所以要 atomic。
    std::atomic<bool> m_UserInitiatedQuit{false};

    // VipleStream: original user-requested FPS (before FRUC halving)
    int m_OriginalFps = 0;

    // §RES-BITRATE：這一場的碼率怎麼決定（場次不再把解析結果寫回 m_Preferences）
    bool m_BitrateFollowsDefault = false;  // 一場判定一次：碼率跟著預設值（使用者沒自訂、CLI 沒帶 --bitrate）
    bool m_BitrateYuv444 = false;          // 預設碼率要不要算 4:4:4（這一場談不到 4:4:4 時改 false）
    bool m_BitrateFruc = false;            // 預設碼率要不要算補幀（initialize 的補幀分支定案；VR／4:4:4 全幀／補幀關閉＝false）
    bool m_InterpolationDropped = false;   // §FRUC-SESSION：dropInterpolation() 已經做過
    bool m_RelayOverWebSocket = false;     // §RELAY-WS-RATE：這一場 client 到中繼走 WebSocket（送起跑值＋上限）
    int m_BitrateVrKbps = 0;               // PCVR 自己決定的碼率（>0 時不重算；晚退回平面也沿用）

    // §M.2: 使用者確認接管被他人佔用的 session
    bool m_Takeover;

    // ── VipleStream 2.0 §VR（M1a）───────────────────────────────────
    // m_VrRequested：initialize() 決定要在 /launch 帶 vr=1；是否真的變成 VR session
    // 要看 server 有沒有回 <VipleStreamVRSession>（不變式 1），結果在 m_StreamConfig.vrFlags。
    bool m_VrRequested = false;
    QString m_VrNoFlatError;  // §VR-LAUNCHER：無頭 PCVR 不能退回平面時的錯誤訊息（給使用者看）
    bool m_VrServerErrorHandled = false;  // §VR-LAUNCHER：STATE ERROR 只處理一次
    // §VR-NETBENCH：網路測試的一階（--vr-netbench）。主迴圈第一次看到 XR 的時刻、結果寫了沒
    Uint32 m_NetBenchStartMs = 0;
    bool m_NetBenchDone = false;
    void netBenchTick();
    VrLaunchConfig m_VrLaunch;
    VrSessionInfo m_VrSession;
    VrTrackingSender m_VrTracking;
    // §VR-MIC：頭盔麥克風（server 宣告 CAP_MIC、設定開著才建立；LiStopConnection 之前停）
    std::unique_ptr<MicCapture> m_Mic;
    // §LAT-2D（dev，--input-test）：固定節奏送滑鼠移動的執行緒（LiStopConnection 之前停）
    std::thread m_InputTestThread;
    std::atomic<bool> m_InputTestStop{false};
    // server 每秒一筆 STATS（計數欄位是累計值）。主執行緒每 10 秒印一次
    // 「最新一筆 − 上次印 log 時的快照」
    VIPLE_VR_TLV_STATS m_VrServerStatsLatest {};
    VIPLE_VR_TLV_STATS m_VrServerStatsAtLog {};
    uint32_t m_VrServerStatsCount = 0;
    uint32_t m_VrServerStatsLastLogMs = 0;
    uint32_t m_VrRefreshStartRx = 0;
    // §VR-RSCALE-AUTO（2026-12-02）：server 最近一次送來的建議算圖比例與原因（顯示在提示與 VR 說明面板）
    uint16_t m_VrRscaleApplied = 100;
    uint16_t m_VrRscaleNext = 100;
    uint16_t m_VrRscaleBase = 100;
    uint8_t m_VrRscaleMode = 0;
    uint8_t m_VrRscaleReason = 0;
    bool m_VrRscaleToasted = false;
    uint16_t m_VrRscaleToastedNext = 0;  // §VR-RSCALE-RT：上一次提示講的「下一場」比例；場次中途改了要再講一次
    std::atomic<bool> m_VrDualUnavailableNoticed {false};  // §VR-DUALGPU：已顯示過「選用雙顯卡卻改用單卡」的提示（VR 訊息執行緒寫、串流迴圈讀）
    // M4a R2：HAPTIC 接收／交給 XrContext 的計數；--vr-test-haptic（dev）的注入計時器與序號
    uint32_t m_VrHapticRx = 0;
    uint32_t m_VrHapticQueued = 0;
    // §VR-HAPTIC-REDUNDANT（2026-10-31）：去重與過期丟棄計數，及左右手最後 eventId
    uint32_t m_VrHapticDroppedDup = 0;
    uint32_t m_VrHapticDroppedExpired = 0;
    uint32_t m_VrHapticLastEventId[2] { 0, 0 };
    bool m_VrHapticHaveEventId[2] { false, false };
    SDL_TimerID m_VrTestHapticTimer = 0;
    std::atomic<uint32_t> m_VrTestHapticSeq { 0 };

    // §VR-HOTSPOT-AUTO：讀取頭盔熱點資訊並以 reliable TLV 同步至 host
    void checkAndSendVrHotspotInfo();
public:
    static bool readVrHotspotCreds(std::string* ssid, std::string* key);  // §FRAME-HOTSPOT-AUTO；§FRAME-HOTSPOT-EARLY 從 VrLauncher 也會用
private:
    QByteArray m_LastVrHotspotPayload;

    // §XFER-IMPACT：檔案傳輸對串流 RTT／碼率的影響（§XFER-IMPACT，每場最多一行）
    std::atomic<bool> m_XferImpactEnabled{false};
    std::mutex m_XferImpactMutex;
    xferimpact::Tracker m_XferImpact;

    // §STREAM-ID：這一次連線的編號。startConnectionAsync 產生，不落地、不含身分。
    // 心跳用 SDL_GetTicks；主執行緒在連線執行緒結束後才進 SDL 迴圈。
    QString m_VipleStreamId;
    bool m_VipleStreamStarted = false;
    uint32_t m_VipleStreamStartTicks = 0;
    uint32_t m_VipleStreamNextAliveTicks = 0;

    static CONNECTION_LISTENER_CALLBACKS k_ConnCallbacks;
    static Session* s_ActiveSession;
    static QSemaphore s_ActiveSessionSemaphore;
    bool m_StartCancelled = false;           // §RELEASE-GATE：見 cancelStart()。以下幾個只在主執行緒用
    bool m_Started = false;
    bool m_PreviousSessionWaitNotified = false;  // §RELEASE-GATE：這次等待已經發過 previousSessionWait(true)
    long long m_PreviousSessionWaitMs = -1;  // §RELEASE-GATE：開始等上一場清理的時刻；-1＝沒在等。只在主執行緒用
};
