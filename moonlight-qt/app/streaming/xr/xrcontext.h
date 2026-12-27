// VipleStream 2.0 §VR M3a X1 — XrContext：OpenXR instance／system／Vulkan／session 與 XR frame thread。
// 只在 CONFIG+=openxr（HAVE_OPENXR）編譯。設計：vr_architecture.md §2.4（D4：Session 層
// XrContext 加 XrRenderer frontend）。
//
// X1 範圍：
//   - instance：擴充先列舉後啟用；XR_KHR_vulkan_enable2 必要（XR_KHR_vulkan_enable 備援尚未
//     實作，缺 enable2 時 bringUp 失敗並記原因）；cylinder／FB_display_refresh_rate／
//     EXT_local_floor 有就開。
//   - system（HMD）＋PRIMARY_STEREO；Vulkan instance／device 經 xrCreateVulkan*KHR 建立，保留
//     handle、graphics queue 與 queue mutex（X2 的 libplacebo pl_vulkan_import 用 lock_queue／
//     unlock_queue 共用這把鎖）。
//   - session 狀態機：READY→xrBeginSession、STOPPING→xrEndSession、EXITING／LOSS_PENDING 結束。
//   - XR frame thread（本類別擁有）：xrWaitFrame／BeginFrame／EndFrame；loading 環境＝world-locked
//     quad（前方 1.5 m、寬 60°）每幀以 vkCmdClearColorImage 清成深灰。每 10 s 印
//     `[VIPLE-XR] 10s` 彙總（frame 數、miss、shouldRender=false 數、session 狀態）。
//   - bringUp(timeoutMs)：instance→system→vulkan→session，等到 READY 並 xrBeginSession、frame
//     thread 起跑才回 true；shutdown() 可重入（destructor 也會呼叫）。
//
// X2（§VR M3a）：影像由 XrVideo（streaming/xr/xrvideo.*，HAVE_LIBPLACEBO_VULKAN 時）以 libplacebo
// pl_vulkan_import 共用本類別的 VkDevice；XrRenderer（ffmpeg frontend）只把幀放進 XrVideo 的
// mailbox，XR frame thread 取最新一幀畫進影像 quad swapchain。第一幀之前仍顯示 loading quad。
// runtime 在 xrBeginFrame／xrEndFrame／xrAcquire／ReleaseSwapchainImage 可能使用 queue，這些呼叫
// 一律持 queueMutex()（libplacebo 的 lock_queue 也是這把鎖）。
//
// 執行緒：bringUp／shutdown 在呼叫端執行緒（Session 的 AsyncConnectionStartThread 或 main）；
// frame thread 起跑後，xrPollEvent 與所有 frame 呼叫只在 frame thread 上。queue 的使用一律持
// queueMutex()。

#pragma once

#include <QImage>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include <vulkan/vulkan.h>
#ifdef Q_OS_ANDROID
#include <jni.h>
#endif
#ifndef XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_GRAPHICS_API_VULKAN
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "xrasynclog.h"    // §VR-LOGASYNC：10 s 彙總行交給另一條執行緒印（header-only）
#include "xrdisplayhz.h"   // §VR-LATCH-HZ：穩定的顯示更新率、延後挑影像照更新率換算（header-only，不依賴 OpenXR）
#include "xreyecentre.h"   // §VR-SYNTH-EYE-CENTRE：每眼投影的正前方在影像裡的位置（header-only，不依賴 OpenXR）
#include "xrshellvis.h"    // §VR-SHELL-VIS：頭盔 VR 介面看不看得到（header-only，不依賴 OpenXR）
#include "xrflight.h"      // §VR-LATCH-FLIGHT：等不等在途的幀（header-only，不依賴 OpenXR）
#include "xrfoveabounds.h"  // §VR-FOVEA-BOUNDS／FOCUS：注視點 quad 什麼時候不疊（header-only，不依賴 OpenXR）
#include "xrguard.h"       // §VR-LATCH-FLIGHT：runtime 防護的狀態機（header-only，不依賴 OpenXR）
#include "xrexit.h"        // §XR-EXIT-PREP：結束前空幀與逾時的判斷（header-only，不依賴 OpenXR）
#include "xrinput.h"
#include "streaming/transitiontips.h"  // §TIPS：LoadingGate（載入畫面的提示什麼時候收掉）
#include "streaming/video/flatmvstore.h"  // §FLAT-SYNTH：主機向量補幀的決定（FrameDecision）
#include "xrintro.h"       // §VR-DUAL-INTRO：一卡一眼的過場畫面（header-only，只用 QImage／QPainter）
#include "xrkbplace.h"     // §VR-KBD-REMEMBER：VR 串流虛擬鍵盤記住的位置（header-only，不依賴 OpenXR）
#include "xrlatchstats.h"  // §VR-LDIAG：xrlatch::Classifier（header-only，不依賴 OpenXR）
#include "xrphase.h"       // §VR-XRLOOP：相位換算、xrphase::RankScan（header-only，不依賴 OpenXR）
#include "xrrateauto.h"    // §VR-RATE-AUTO：網路不穩時自動半速（header-only，不依賴 OpenXR）
#include "xrpanelsetting.h"  // §VR-RATE-HZ-SETTING：用 SteamVR 的每個程式設定換面板更新率（header-only）
#include "xrmodes.h"       // §VR-MODES：自動場次在模式表上移動（header-only，不依賴 OpenXR）
#include "xrsynthguard.h"  // §VR-MODES：沒有補幀可顯示的格分原因（BareBy；header-only，只用標準函式庫）
#include "xrratehz.h"      // §VR-RATE-HZ：自動降頭盔面板的更新率（header-only，不依賴 OpenXR）
#include "xroff.h"        // §XR-OFF-TIME：拿下頭盔到停止全速送畫面的毫秒追蹤（header-only，不依賴 OpenXR）
#include "xrstatuslogic.h"  // §VR-HUD：「串流狀態」面板的版面與每秒快照（header-only，不依賴 OpenXR）
#include "xrvrcontrollers.h"

class XrVideo;
class XrDesktopScreen;
struct VrSyntheticHeadTrack;  // streaming/vr/vrsynthetic.h

class XrContext
{
public:
    // Options::preferredRefreshHz 的特殊值：要 runtime 列出的最高更新率
    static constexpr float kPreferHighestRefresh = -1.0f;
    struct Options {
        const char* applicationName = "VipleStream";
        uint32_t quadWidth = 1280;   // loading quad 的 swapchain 尺寸（X2 會依串流解析度重建）
        uint32_t quadHeight = 720;
        float quadDistanceM = 1.5f;  // world-locked，前方距離
        float quadFovDeg = 60.0f;    // 水平張角
        // X2：建立 XrVideo（libplacebo）。xr-probe --session 可關掉。
        bool enableVideo = true;
        // X2（dev）：影像 quad 第 N 幀讀回存 PNG（最長邊 ≤ 1280），空字串＝不存
        QString dumpFramePath;
        int dumpAfterFrames = 300;
        // X3（dev）：第一幀影像 20 s 後丟 testStallMs 毫秒的幀（驗 stale 1 s／5 s 轉換）；0＝不用
        int testStallMs = 0;
        // X3（dev）：bring-up 後第 N 秒自動 recenter 一次；0＝不用
        int testRecenterSec = 0;
        // §VR-LDIAG（dev）：--vr-test-jitter。影像 render thread 畫每一張串流影像之前照這個字串延後（xrlatch::Jitter
        // 的格式），模擬到達抖動；空字串＝不注入
        QString testJitter;
        float unwarpMax = 2.0f;  // §VR-UNWARP-MAX（dev）
        bool unwarpYuv = true;   // §VR-UNWARP-YUV（--vr-unwarp-rgb 關）
        bool fovLayers = true;   // §VR-FOVEA-LAYERS（--vr-fovea-single-layer 關）
        // X4：射線滑鼠事件的出口（Session 提供，從 XR frame thread 呼叫；推 SDL_USEREVENT 到 main thread）
        XrInputSink inputSink;
        // §VR-WHEEL：PCVR 方向盤模式的初始值（input[0].reserved：VIPLE_VR_WHEEL_ON | 轉向範圍/10，0＝關）
        uint8_t vrWheel = 0;
        // X4（dev）：合成射線（不讀控制器），驗證求交→濾波→事件→Li* 路徑
        bool testPointer = false;
        // 虛擬鍵盤（dev）：--xr-test-keyboard 的文字（合成射線逐鍵點擊）、--xr-dump-keyboard 的 PNG 路徑
        QString testKeyboardText;
        QString dumpKeyboardPath;
        // §VR-KBD-REMEMBER：VR 串流（PCVR）的鍵盤上次被拖到的位置（頭部 yaw 座標系，xrkbplace.h）。
        // vrKbPlaceSaved＝false：沒有記過（或存檔讀不懂），打開時用 §VR-KBD 原本的擺法
        xrkbplace::Offset vrKbPlace;
        bool vrKbPlaceSaved = false;
        // X5：session 不是因 shutdown() 而結束時，frame thread 結束前呼叫一次（只推事件，不可阻塞）。
        // reason：kEndedLoss（LOSS_PENDING／instance loss／SESSION_LOST／INSTANCE_LOST）或
        // kEndedExit（runtime 發起的 EXITING，例如使用者關掉 SteamVR）。
        std::function<void(int reason)> onEnded;
        // §VR-SHELL-VIS（2026-12-18）：頭盔 VR 介面（shellWidth > 0）看不看得到、session 在不在前景變了的時候，frame thread
        // 呼叫一次（只推事件，不可阻塞）。visible＝false：runtime 不要我們畫、或面板整個在視野外，持續 1 秒以上（見 xrshellvis.h）
        std::function<void(bool visible, bool focused)> onShellVisibility;
        // §VR-SHELL-SMOOTH：介面在顯示時，frame thread 每個顯示格呼叫一次，排在這一格的射線事件之後。介面捲動時照這個
        // 節拍重畫（只推事件，不可阻塞）。displayTimeNs＝這一格的顯示時間；shownScroll＝這一格顯示的圖帶的捲動位置（量測用）
        std::function<void(uint64_t periodNs, int64_t displayTimeNs, double shownScroll)> onShellTick;
        // X5（dev）失敗注入：testFailBringUp＝bringUp 直接失敗；testFailAfterSec>0＝bring-up 後 N 秒
        // 模擬 testFailKind（kEndedLoss：不經 runtime 直接當 LOSS_PENDING；kEndedExit：
        // xrRequestExitSession 後把 runtime 的正常結束當成 runtime 發起的 EXITING）
        bool testFailBringUp = false;
        int testFailAfterSec = 0;
        int testFailKind = 0;
        // M4a R1：PCVR 模式——影像以 projection layer 呈現（pose＝0x81 帶回的 renderPose∘eyeToHead），
        // 不建 β 的射線滑鼠／鍵盤；參考空間 STAGE→LOCAL_FLOOR→LOCAL；stale 500 ms 淡出、2000 ms loading。
        bool pcvr = false;
        // 2026-10-05（dev）：--vr-overscan。PCVR 每眼 FOV 四邊各放大這麼多度：/launch 的 vrFov 與 projection 用同一組
        // 放大後的值（vrOverscan 仍送 0），host 多畫一圈，轉頭時 Frame 端重投影不會露出沒畫面的邊。0＝不放大。
        float pcvrOverscanDeg = 0.0f;
        // §PYROWAVE-XR-ZC（2026-10-29）：這一場要求 PyroWave。VkDevice 改用 Vulkan 1.3 並開 PyroWave 解碼器要的功能，
        // 讓它直接解碼進 XR 的 device（XrVideo::pyroWaveInterop）。runtime 標的上限只有 1.2（OpenXR：那是「測過的」
        // 版本，不是禁止），1.3 建不起來就退回原本的 1.2 device、PyroWave 走拷貝版。
        bool pyroWaveInterop = false;
        // §VR-BUFFER（2026-10-29）：PCVR 頭盔端多緩衝幾格（0／1），見 XrVideo::Config::buffer
        int pcvrBufferFrames = 0;
        bool pcvrBufferAuto = false;  // §VR-BUFFER-AUTO：pcvrBufferFrames 是上限，深度在 1～上限之間自動切換
        bool pcvrRateAuto = false;    // §VR-RATE-AUTO：全速串流時網路不穩就要求 host 半速（xrrateauto.h）
        // §VR-RATE-HZ（2026-12-05）：「自動」的場次先降頭盔面板的更新率（144 → 120 → 90 → 72 Hz，host 的 SteamVR 與
        // 串流跟著換，每個顯示格仍是一張新影像），降到最低一階才輪到半速（xrratehz.h）。要 pcvrRateAuto；
        // runtime 不肯換面板、或 host 不支援時自己停用，行為和沒有這個功能時相同
        bool pcvrRateHz = false;
        // §VR-RATE-HZ-SETTING（dev，--vr-test-panel-hz）：照時間表切面板更新率，走和自動切換相同的路徑（面板 → host），
        // 自動的判斷這一場不作用。"90@30,72@70,floor@110,144@150"；要 pcvrRateHz
        QString pcvrTestPanelHz;
        // §VR-GPU-PRIO（2026-10-29，dev）：XR VkDevice 那條 queue 的全域優先權（0＝驅動預設、1＝high、2＝realtime）
        int gpuQueuePriority = 0;
        // 2026-10-08（§VR-LATE-LATCH）：PCVR 的 frame thread 在 xrWaitFrame 返回後先等這麼久，才挑最新的串流影像交給
        // runtime。我們的「算圖」只是把解碼好的影像貼上去，幾乎不花時間；runtime 卻在顯示前約 3 個週期就叫醒我們
        // （Frame 實測 predictAhead 約 26 ms）。晚一點挑，同一個顯示時刻就能用到更新的影像。0＝不等（舊行為）。
        // §VR-LATCH-HZ（2026-12-18）：這是 120 Hz 時的值；顯示更新率比 120 Hz 高時照週期等比縮短（m_LatchDelayEffUs）
        uint32_t pcvrLatchDelayUs = 0;
        // 2026-10-08（§VR-TRACK-LOCK）：追蹤樣本的送出時刻鎖到顯示的節拍，相位依 MTP 自動找（見 pcvrTrackPhaseStep）
        bool pcvrTrackLock = false;
        // 2026-10-08（§VR-TRACK-RELOCK）：鎖定之後有一部分的幀開始用到前一筆樣本（host 的相位移動了，樣本離邊界太近；
        // 中位數不會跳，原本的維持模式看不出來）就重新搜尋。只在 pcvrTrackLock 開著時有作用
        bool pcvrTrackRelock = false;
        // 2026-10-08（§VR-SYNTH）：PCVR 半速串流時，沒有新影像的那一格顯示合成影像（見 XrVideo::renderSynth）
        bool pcvrSynth = false;
        // §FLAT-SYNTH（2026-12-27）：頭盔虛擬螢幕（平面桌面）用主機向量補幀。非 PCVR／非播放器才成立（見 xrcontext.cpp）。
        // onFlatDecision：FlatMv 狀態機每張真實影像的決定（要求主機改幀率、提示等）交給 Session。
        bool flatSynth = false;
        std::function<void(const FlatMv::FrameDecision&)> onFlatDecision;
        // §VR-SYNTH-AUTO（2026-12-05）：備妥——這一場是「自動」（全速、網路不穩時降半速，pcvrRateAuto），降到半速的那一段
        // 自動補出中間那一格、升回全速就停（xrrate::SynthGate，frame thread 在 pcvrRateSlot 判斷）。全速時什麼都不多做：
        // 影像的配置、緩衝、relatch、等待都和沒有這個選項時一樣。pcvrSynth（開場就選半速並補幀）開著時不用它
        bool pcvrSynthAuto = false;
        // §VR-GAME-MV（M-MV2）：合成那一格改用 host 送來的遊戲內動態向量與深度（--vr-game-mv off 關掉）。
        // 只在補幀開著時（pcvrSynth，或 pcvrSynthAuto 正在補的那一段）生效；其餘時候整條路徑（ring 查詢、貼圖、shader）都不執行
        bool pcvrGameMv = false;
        // §VR-FRUC-SRV：--vr-synth-mode server 時停用耗電的本地 synthFlow 退回，若無 server MV 則僅靠 runtime ATW 重投影
        bool pcvrSynthServerOnly = false;
        // §VR-GAME-MV（M-MV3）：物體邊緣用遊戲的深度選前景／背景（--vr-game-mv nodepth 關掉，A/B 用）
        bool pcvrGameMvDepth = true;
        // §VR-GAMEMV-HOLD：重送的舊遊戲幀沿用上一筆外部遊戲 MV 續推（--vr-game-mv-hold off 關掉，A/B 用）
        bool pcvrGameMvHold = true;
        // 2026-10-08（§VR-LATCH-RELATCH）：xrEndFrame 之前再確認一次。frame thread 挑完影像之後、xrEndFrame 之前影像
        // render thread 又 release 了一張的話，runtime 顯示的是新的那一張、projection 的姿態卻是舊的（錯配一幀，
        // 原本只計數）；開著就把這一格的 projection 改用新影像自己的姿態。這個空窗只有幾十微秒，救的就是這幾次，
        // 不是把截止時間往後延。pcvrSynth 開著時不作用。
        bool pcvrLatchRelatch = false;
        // 2026-10-08（§VR-LATCH A/B）：> 0＝每這麼多秒把 pcvrLatchRelatch（與之後的等待）在「開／關」之間切換一次，
        // 同一場裡比對（10 s 行尾的 ab=<0|1> 標示那個視窗是哪一邊）。0＝不切換，一直照設定
        int pcvrLatchAbSec = 0;
        // 2026-10-08（§VR-LATCH-WAIT）：延後（pcvrLatchDelayUs）之後，這一格該有的新影像還沒到就再等它，最多這麼久。
        // 「延後＋等待」不超過 6.0 ms（量過沒事的最後一列；8 ms 時 runtime 把整幀往後排），超過的部分不等；
        // pcvrSynth 開著時不作用。0＝不等（舊行為）。實際生效的值見 pcvrLatchWaitEffUs()
        uint32_t pcvrLatchWaitUs = 0;
        // 2026-10-11（§VR-LATCH-FLIGHT）：延後（pcvrLatchDelayUs）之後，有一張串流影像已經送進 GPU、只差一點就做完的話
        // 多等它，最多這麼久（µs；0＝不等，預設）。和上面的等待不同：沒有東西在途就不等；上限是「xrWaitFrame 返回後
        // kLatchSpanMaxUs」而不是 6.0 ms；pcvrSynth 開著時也作用。設了它，上面的等待就不作用（兩種不疊加）。
        // 實際生效的值見 pcvrLatchFlightEffUs()
        uint32_t pcvrLatchFlightUs = 0;
        // §VR-LATCH-WAIT：串流一幀佔幾個顯示格（半速串流 2）。用協商出來的值——半速是量到更新率之後才決定的，
        // 所以 bring-up 之後由 setPcvrStreamDiv() 設；這裡只是起始值
        int pcvrStreamDiv = 1;
        // M4a R2（dev）：PCVR 控制器按鍵改用合成序列（pose 仍來自 runtime），驗 0x5506 打包
        bool testVrInput = false;
        // M4a 收尾（Frame 實測）：>0＝bring-up 時經 XR_FB_display_refresh_rate 列出可用更新率，要求最接近
        // 這個值的那個（PCVR 用 90；runtime 不支援擴充就沿用目前的）。waitViews 會等 predictedDisplayPeriod
        // 穩定、與要求一致後才回報（不一致時以量到的週期為準）。
        // kPreferHighestRefresh（<0）＝要列舉到的最高值，bring-up 時換成那個實際值；runtime 沒有擴充時維持 <0、不要求。
        float preferredRefreshHz = 0.0f;
        // §VR-PLAYER（2026-10-19）：頭盔影片模式。影像不是串流：暫停時同一張停很久是正常的，不顯示 stale／lost；
        // 螢幕一律用 quad（控制列與射線求交都照 quad 算）；畫面格式由 setPlayerLayout() 在執行期改
        bool player = false;
        // §VR-SHELL（2026-10-20，頭盔 VR 介面）：>0＝建一個這麼大的介面面板 swapchain（像素）。setShellActive(true) 時螢幕的
        // 位置改顯示 setShellImage() 給的介面畫面（不顯示影像、控制列），射線照一般射線滑鼠送進 inputSink。要搭配 player＝true
        // （之後影片模式直接用同一個 session）
        uint32_t shellWidth = 0;
        uint32_t shellHeight = 0;
    };

    // M4a R1：bring-up 後量到的顯示參數（/launch 的 vrFov、vrIpd、vrEyeToHead、vrHz、vrPeriodNs 來源）
    struct ViewInfo {
        bool valid = false;
        XrFovf fov[2] = {};
        XrPosef eyeToHead[2] = {};   // 每眼相對頭（VIEW space）的 pose
        float refreshHz = 0.0f;      // FB_display_refresh_rate 或由 period 推算
        uint64_t periodNs = 0;       // xrWaitFrame 的 predictedDisplayPeriod
        uint32_t recommendedWidth = 0, recommendedHeight = 0;
        QString trackingSpace;       // STAGE／LOCAL_FLOOR／LOCAL
        bool timeConversion = false; // 有 XrTime↔client 時鐘換算（tracking thread 模式）
    };

    static constexpr int kEndedLoss = 1;
    static constexpr int kEndedExit = 2;
    static constexpr int kTestGpuWedge = 100;  // dev：--xr-test-fail gpuwedge（只用在 testFailKind）

    struct Stats {
        uint64_t frames = 0;          // xrEndFrame 成功次數
        uint64_t missed = 0;          // 由 predictedDisplayTime 間隔推算的漏幀數（暖機期之後）
        uint64_t warmupMissed = 0;    // bring-up 後前 2 s 的漏幀（runtime 起步期，不計入 miss%）
        uint64_t notRendered = 0;     // shouldRender == false 的幀
        uint64_t endFrameErrors = 0;
        // xrBeginFrame 回 XR_FRAME_DISCARDED 的次數：前一格 begin 之後沒有 xrEndFrame 就又 begin，runtime 把前一格作廢。
        // 它是成功碼，流程照常，只計數（正常是 0）
        uint64_t discarded = 0;
        int highestState = 0;         // XrSessionState 的最大值（FOCUSED=5）
        int currentState = 0;
        double missPercent() const {
            const uint64_t total = frames + missed;
            return total == 0 ? 0.0 : 100.0 * static_cast<double>(missed) / static_cast<double>(total);
        }
    };

    XrContext();
    explicit XrContext(const Options& options);
    ~XrContext();

    XrContext(const XrContext&) = delete;
    XrContext& operator=(const XrContext&) = delete;

    // 成功回 true（session 已 begin、frame thread 已起跑）。失敗回 false，*error 帶原因，
    // 內部資源已全部釋放（可直接 delete，或再呼叫一次 bringUp）。
    bool bringUp(int timeoutMs, QString* error);

    // xrRequestExitSession → 等 STOPPING → xrEndSession → 停 frame thread → 釋放全部資源。
    // 可重入；沒 bringUp 過也安全。
    void shutdown();

    bool isRunning() const { return m_FrameThreadRunning.load(std::memory_order_acquire); }
    // §REVIEW-1207：shutdown 時 frame thread 卡在 XR 呼叫裡被 detach 了（或影像 render thread 有期限內停不下來
    // 被 detach）。那條執行緒之後可能從 runtime／GPU 呼叫回來、碰這個物件，擁有者不可以 delete（寧可留著）
    bool frameThreadDetached() const
    {
        return m_FrameThreadDetached.load(std::memory_order_acquire) || m_VideoThreadDetached.load(std::memory_order_acquire);
    }
    // §XR-OWNER：本行程已放生過執行緒的 XrContext 數量（只增不減）。>0 時 bringUp() 直接拒絕，
    // 不再把新場次交給同一個可能已卡住的 runtime；擁有者要靠它決定乾淨結束行程。
    static uint32_t detachedContextCount();

    // X3：任何執行緒呼叫；frame thread 下一幀依當下頭部水平朝向把螢幕重擺到正前方
    void requestRecenter();
    // 虛擬鍵盤：任何執行緒呼叫（熱鍵 Ctrl+Alt+Shift+K），frame thread 下一幀切換開關
    void requestKeyboardToggle();
    bool isLost() const { return m_Lost.load(std::memory_order_acquire); }
    // X4：XR session 持有輸入焦點（FOCUSED）時，平面視窗的滑鼠事件一律忽略（鍵盤照常）
    bool inputFocused() const { return m_Input != nullptr && m_State.load() == XR_SESSION_STATE_FOCUSED; }
    Stats stats() const;

    // 需要 session 的量測（xr-probe --session）：refresh rate、每眼 FOV、reference space 清單、
    // 啟用的擴充、swapchain 格式等。frame thread 起跑後才有 FOV。
    QJsonObject describe() const;

    // ── X2 給 libplacebo 的 handle ──
    VkInstance vkInstance() const { return m_VkInstance; }
    VkPhysicalDevice vkPhysicalDevice() const { return m_VkPhysicalDevice; }
    VkDevice vkDevice() const { return m_VkDevice; }
    uint32_t vkQueueFamily() const { return m_QueueFamily; }
    VkQueue vkQueue() const { return m_Queue; }
    uint32_t vkApiVersion() const { return m_VkApiVersion; }
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr() const { return m_Gipa; }
    std::mutex& queueMutex() { return m_QueueMutex; }
    // M4a 收尾：runtime 在串流中死掉時，已送出的 GPU 工作可能永遠等不到結果（R4 在 S1 卡了 7 分鐘）。
    // 所有 GPU 等待改成有上限；等不到就標記 wedged，拆除時跳過無限期等待並刻意洩漏 device／libplacebo 物件。
    // timeline semaphore 到 value 或逾時；true＝已到達
    bool waitSemaphoreBounded(VkSemaphore sem, uint64_t value, uint64_t timeoutNs);
    bool gpuWedged() const { return m_GpuWedged.load(std::memory_order_acquire); }
    void markGpuWedged(const char* why);
    const QStringList& enabledExtensions() const { return m_EnabledExtensions; }
    // pl_vulkan_import 要求：device 建立時實際啟用的 device 擴充與 features（required∪recommended∩支援）
    const std::vector<const char*>& vkEnabledDeviceExtensions() const { return m_DevExts; }
    const VkPhysicalDeviceFeatures2* vkEnabledFeatures() const { return m_HaveFeatureChain ? &m_EnFeat2 : nullptr; }
    // §PYROWAVE-XR-ZC：PyroWave 能不能直接解碼進這個 device（見 Options::pyroWaveInterop）
    bool pyroWaveReady() const { return m_PyroWaveVk13; }
    XrInstance xrInstance() const { return m_Instance; }
    XrSession xrSession() const { return m_Session; }

    // X2：影像路徑（沒有 libplacebo、或 pl_vulkan_import 失敗時為 nullptr）
    XrVideo* video() const { return m_Video; }

    // ── M4a R1（PCVR）──
    // 等 frame thread 量到每眼 FOV／eyeToHead／period（bring-up 後第一個 shouldRender 幀），最多 timeoutMs
    bool waitViews(ViewInfo* out, int timeoutMs);
    // §H.4-AUTO（XR 桌面）：等 predictedDisplayPeriod 穩定後回報實際顯示更新率（Hz；runtime 回報與量到的
    // 週期不一致時以週期為準，與 waitViews 同規則）。不需要 eyeToHead，XR 桌面模式也可用；拿不到回 0。
    float waitRefreshHz(int timeoutMs);
    // tracking 送出執行緒（任何執行緒）取 HMD 樣本：pose 在追蹤參考空間；predictNs＝目標顯示時間 − 取樣時間。
    // 有 XrTime 換算（Linux XR_KHR_convert_timespec_time／Windows XR_KHR_win32_convert_performance_counter_time）
    // 時當下直接 xrLocateSpace（thread 模式，2×Hz 都是新樣本）；沒有時沿用 frame loop 最近一次 locate
    // （frameloop 模式）。還沒有有效 pose 回 false。
    bool sampleHmd(float pos[3], float rot[4], float linVel[3], float angVel[3], uint32_t* predictNs);
    // M4a R2：tracking 送出執行緒填左右控制器（pose[LEFT/RIGHT]、input[0/1]、flags 的 LEFT/RIGHT）。
    // thread 模式當下 locate grip；frameloop 模式沿用 frame loop 最近一次的 grip pose。
    void sampleControllers(struct _VIPLE_VR_TRACKING* sample);
    bool sampleEyeGaze(struct _VIPLE_VR_TRACKING* sample);
    bool eyeGazeSupported() const { return m_EyeGazeSupported; }
    // M4a R2：main thread 放進 haptic 佇列，XR frame thread 呼叫 xrApplyHapticFeedback。
    // device 1＝左、2＝右（VIPLE_VR_POSE_LEFT/RIGHT）
    void queueHaptic(uint8_t device, uint32_t durationUs, float frequencyHz, float amplitude);
#ifdef Q_OS_ANDROID
    void noteQuestHapticRx() { m_QuestHapticRx.fetch_add(1, std::memory_order_relaxed); }
    // §VIPLE-QUEST-P3：使用者有沒有戴（XR_EXT_user_presence；-1＝runtime 沒回報過、0＝沒戴、1＝戴著）
    int questUserPresent() const { return m_UserPresent.load(std::memory_order_relaxed); }
    // §VIPLE-QUEST-P3：結束串流前請 frame thread 送一格全視野黑；ack 之後才可以關 session（shutdown 用）
    void requestQuestExitBlank() { m_ExitBlankRequested.store(true, std::memory_order_release); }
    bool questExitBlankShown() const { return m_ExitBlankShown.load(std::memory_order_acquire); }
#endif
    // §VR-FOVEA：server 在協商回應裡確認的注視點編碼強度（%，100＝關）。main thread 在 /launch 之後設，frame thread 讀
    void setPcvrFoveation(int pct) { m_PcvrFoveaPct.store(pct, std::memory_order_relaxed); }
    // §VR-FOVEA-INSET：server 回的 foveaInset（u0×10000，0＝三次曲線）
    void setPcvrFoveaInset(int u0x10000) { m_PcvrFoveaInsetU0.store(u0x10000, std::memory_order_relaxed); }
    void setPcvrGazeFovea(bool enabled) { m_PcvrGazeFovea.store(enabled, std::memory_order_relaxed); }
    bool pcvrGazeFovea() const { return m_PcvrGazeFovea.load(std::memory_order_relaxed); }
    // §VR-FRUC-SRV-COMPAT：host 在協商回應裡有沒有同意送協力向量（main thread 在 /launch 之後設；轉給 XrVideo）
    void setPcvrServerMvAgreed(bool agreed);
    // §VR-SYNTH-AUTO：開場選了「半速並補幀」（pcvrSynth），量到更新率才知道半速不成立（例如 90 Hz 的一半低於協定下限）時，
    // Session 用它把補幀關掉——每張只顯示一格，補出來的那一格不會被顯示（main thread；轉給 XrVideo，下一張影像起生效）
    void setPcvrSynthEnabled(bool on);
    // §VR-SYNTH-DUAL（main thread；轉給 XrVideo）：一卡一眼、指定「只用主機的向量」而主機沒有同意送
    void setPcvrHostVectorsMissing(bool missing);
    // §VR-SYNTH-AUTO（frame thread）：影像路徑此刻是不是補幀的配置（或正要換過去）。補幀的配置下不可以 relatch、
    // 不可以等這一格的影像（XrVideo 那一側的 atomicPublish／notifyPublish 是關的）。pcvrSynth 的場次整場是 true
    bool pcvrSynthNow() const;
    // §VR-FOVEA-TILES：server 回的 foveaTiles／foveaRender（每塊尺寸、每眼算圖尺寸；tw＝0＝沒有分塊）
    // §REVIEW-1215 R073：不修——四個值各自 relaxed 發布，frame thread 可能有一格讀到新舊混合的一組。一場只設一次
    //（/launch 回覆之後），frame thread 每格重讀、下一格就是一致的；要整組一致得連讀端（xrcontext.cpp 的 setTiles 呼叫）
    // 一起改成同一把鎖或單一快照，那個檔不在這一組，而且分塊的建立時機要頭盔實跑才驗得了
    void setPcvrFoveaTiles(int tw, int th, int rw, int rh)
    {
        m_PcvrTileH.store(th, std::memory_order_relaxed);
        m_PcvrTileRW.store(rw, std::memory_order_relaxed);
        m_PcvrTileRH.store(rh, std::memory_order_relaxed);
        m_PcvrTileW.store(tw, std::memory_order_relaxed);
    }
    // §VR-LATCH-WAIT：串流一幀佔幾個顯示格（半速串流 2）。main thread 在決定串流更新率之後設，frame thread 讀
    void setPcvrStreamDiv(int div) { m_PcvrStreamDiv.store(div >= 1 ? div : 1, std::memory_order_relaxed); }
    // §VR-RATE-AUTO：main thread 收到 host 的 S2C_RATE。accepted 時立刻換分頻（等待閘門、補包上限、緩衝），
    // 判斷器的狀態交給 frame thread 在下一格更新
    void onPcvrRateApplied(int div, bool accepted, uint16_t seq);
    void pcvrRateSlot(bool newFrame, uint64_t nowUs, uint32_t periodUs, uint32_t hostGapCum = 0);
    // §VR-SYNTH-DUAL／§VR-SYNTH-SLOTS（frame thread，每個顯示格一次，接在 pcvrRateSlot 後面）：手動「半速並補幀」的場次
    // 也要跑，所以不放在 pcvrRateSlot 裡（它只給自動的場次用）
    void pcvrSynthSlot(bool newFrame, uint64_t nowUs, uint32_t periodUs);
    // §VR-RATE-AUTO：新的一場從全速重新開始（main thread；判斷器由 frame thread 在下一格重設）
    // §VR-RATE-HZ：rateHzLaunch＞0＝這一場 /launch 協商的更新率（面板量到的值），啟用「降面板更新率」；0＝這一場不用
    void resetPcvrRate(float rateHzLaunch = 0.0f);
    // §VR-RATE-HZ：收到 host 的 S2C_HZ（要求的回覆，或每秒的狀態）。任何執行緒；frame thread 下一格處理
    void onPcvrHzStatus(uint16_t hzX10, uint16_t seq, uint8_t result, uint8_t flags, uint8_t div, uint16_t qpX10,
                        uint32_t targetKbps);
    bool trackingThreadMode() const { return m_TimeConv != nullptr; }
    // §VR-PLAYAREA（2026-10-30）：真實遊玩區範圍（公尺）；STAGE 且成功取得有效矩形（0.5～20 m）時回傳 true
    bool playAreaBounds(float* widthM, float* heightM) const {
        if (!m_HavePlayArea || widthM == nullptr || heightM == nullptr) {
            return false;
        }
        *widthM = m_PlayAreaWidthM;
        *heightM = m_PlayAreaHeightM;
        return true;
    }
    // §VR-PLAYAREA（2026-10-30）：坐姿零點（位置 x, y, z 公尺，以及繞 +Y 的 yaw 弧度）
    // 用現有的 sampleHmd 定位頭部姿態，拿不到有效姿態時回傳 false
    bool seatedPose(float pos[3], float* yawRad) const;
    // 2026-10-10（dev，--vr-synthetic-hmd）：§VR-POSEERR 的基準——「這一格顯示時刻的頭部姿態」——改用合成的頭部軌跡。
    // 送給 host 的頭部姿態是合成的，頭盔真的姿態（沒有人戴、放著不動）和算繪姿態沒有關係，拿來比量不到落後。
    // 換掉的只有姿態誤差與落後的統計（[VIPLE-VR-POSEERR]、CLIENT_TIMING 的 poseLag 兩個欄位）；projection 的姿態、
    // LATCH、MTP 都不看它。track 要和 tracking 來源用的是同一組值。顯示時刻得換成 client 單調時鐘才對得上軌跡：
    // 沒有 XrTime 換算（frameloop 模式）時只有估計值，不啟用、回 false。任何執行緒呼叫，frame thread 下一格生效。
    bool setPcvrSyntheticPoseRef(const VrSyntheticHeadTrack& track);

    // ── §VR-PLAYER（頭盔影片模式）──
    // 任何執行緒：畫面格式。projection 0 平面（1＝180°、2＝360°，V2）；stereo 0 單眼、1 左右、2 上下（每一眼取影像的
    // 哪一半）；frameAspect＝整張影像的顯示比例（含 SAR），0＝照影像尺寸
    void setPlayerLayout(int projection, int stereo, float frameAspect);
    // 任何執行緒：螢幕距離（公尺）與水平張角（度）；frame thread 下一格套用，朝向不變
    void setPlayerScreen(float distanceM, float fovDeg);
    // 任何執行緒：180°／360° 的遠近（每一眼往外轉的角度，弧度；正值＝左眼往左、右眼往右，景物往遠處退）
    void setPlayerEyeOffset(float rad) { m_PlayerEyeOffRad.store(rad, std::memory_order_relaxed); }
    // 任何執行緒：控制列貼圖（kPanelW×kPanelH）與顯不顯示；圖換了 frame thread 下一格上傳
    static constexpr int kPanelW = 1024;
    static constexpr int kPanelH = 192;
    void setPlayerPanel(const QImage& img, bool visible);
    // 任何執行緒：字幕貼圖（kSubW×kSubH，透明底）；空的 QImage＝不顯示。平面螢幕貼在螢幕下緣內側，180°／360° 擺在置中時的
    // 正前方偏下。不能點（射線不會跟它求交）
    static constexpr int kSubW = 1280;
    static constexpr int kSubH = 192;
    void setPlayerSubtitle(const QImage& img);

    // §XR-SCREEN-SIZE（2026-12-01）：XR 桌面（2D 串流）的螢幕大小，百分比＝寬度相對於 Options 的 quadFovDeg（距離不變）。
    // 任何執行緒；frame thread 下一格套用，朝向不變。影片模式另有 setPlayerScreen，這個只給非 PCVR、非影片模式
    void setDesktopScreenScale(int pct);
    // §XR-HOTKEYS（2026-12-01）：XR 桌面螢幕下方的快捷鍵說明面板（任何執行緒）。img＝xrhotkeys::renderPanel 的貼圖
    // （空的＝沿用上一張）；visible＝顯示與否。虛擬鍵盤開著時不畫（鍵盤就在那個位置）
    void setHelpPanel(const QImage& img, bool visible);
    // §XR-HOTKEYS：頭盔控制器最後一次有實際輸入（按鍵、扳機、握把、搖桿）的時刻（SDL_GetTicks 毫秒；0＝還沒有）。任何執行緒
    uint32_t controllerActivityMs() const;
    // §VR-PADMODE：PCVR 的短暫提示（任何執行緒）：在視野正前方偏下 1 m 顯示 durationMs，再呼叫就換掉
    std::atomic<uint64_t> m_PcvrNewFrames{0};  // §VR-NETSEL
    static constexpr int kToastW = 1280;
    static constexpr int kToastH = 160;
    void showToast(const QString& text, int durationMs);
    // §TIPS：頭盔載入畫面上的一條操作說明，和 showToast 同一個位置、同一塊貼圖（短暫提示優先，結束後換回這一條）。
    // setLoadingTip：bringUp 成功後呼叫一次，串流畫面出來之前一直顯示。2D 串流由 frame thread 自己看第一張影像；
    // PCVR 在遊戲接上之前主機送的是黑幀，由呼叫端在看得到遊戲時呼叫 endLoadingTip。規則見 transitiontips::LoadingGate。
    // endLoadingTip 任何執行緒可呼叫、可重複呼叫
    void setLoadingTip(const QString& text);
    void endLoadingTip();

    // §VR-DUAL-INTRO：一卡一眼場次的過場畫面（xrintro.h）。都是任何執行緒可呼叫；不是 PCVR、面板建不起來、或已經在播就不做事。
    // startDualIntro：協商成一卡一眼之後呼叫一次，面板固定在開始那一刻的正前方約 2.2 m。
    // dualIntroHostActive：host 回報遊戲接上了（STATE＝HMD_ACTIVE）→ 開眼、同調、淡出。
    // dualIntroDegraded：host 通知中途退成單卡 → 右眼闔上，不播同調。
    void startDualIntro(const QString& gpuName, int eyeWidth, int eyeHeight, int hz, bool chinese);
    void dualIntroHostActive();
    void dualIntroDegraded();
    // §VR-NETSEL：PCVR 顯示迴圈累計拿到新影像的格數（任何執行緒讀）
    uint64_t pcvrNewFrames() const { return m_PcvrNewFrames.load(std::memory_order_relaxed); }

    // §VR-LOWBATT：視野右上角的低電量圖示（任何執行緒）。pct < 0＝收起來
    static constexpr int kBattW = 256;
    static constexpr int kBattH = 112;
    void setBatteryIcon(int pct);

    // §VR-HUD：視野正中偏下的「串流狀態」面板（只有 PCVR；任何執行緒）。img＝xrstatus::renderPanel 的貼圖（空的＝沿用上一張）
    void setStatusPanel(const QImage& img, bool visible);
    // 這一刻面板畫得出來嗎：畫面渲染中、session 可見或有焦點、過場沒在播、虛擬鍵盤沒開（frame thread 每格更新，任何執行緒讀）
    bool statusPanelAllowed() const { return m_HudAllowed.load(std::memory_order_relaxed); }
    xrstatus::BlockReason statusPanelBlockReason() const
    {
        return static_cast<xrstatus::BlockReason>(m_HudBlockReason.load(std::memory_order_relaxed));
    }

    // ── §VR-SHELL（頭盔 VR 介面）──
    // 任何執行緒：介面畫面（Options.shellWidth×shellHeight；格式用 shellImageFormat() 才不會在 frame thread 轉換）。
    // 圖換了 frame thread 下一格上傳
    // §PERF-R3（2026-11-26）：bottomUp＝列是由下往上排的（glReadPixels 的原樣）。上傳時本來就逐列抄進 staging，
    // 在那裡倒著抄就好，呼叫端不必先整張翻一次（1280×800 每張省一趟 4 MB 的讀寫）；顯示的像素完全相同
    // scrollPos／queued（§VR-SHELL-SMOOTH）：捲動中的圖帶著捲動位置排隊，每個顯示格依序用一張；見 m_ShellQueue
    void setShellImage(const QImage& img, bool bottomUp = false, double scrollPos = 0.0, bool queued = false);
    // 任何執行緒：顯示介面（true）或影像（false，影片模式）
    void setShellActive(bool on) { m_ShellActive.store(on, std::memory_order_release); }
    bool shellActive() const { return m_ShellActive.load(std::memory_order_acquire); }
    // bring-up 之後：上傳不必轉換的 QImage 格式（swapchain 是 BGRA＝ARGB32，RGBA＝RGBA8888）
    QImage::Format shellImageFormat() const;
    // 任何執行緒：開／關虛擬鍵盤（介面的文字欄位拿到／失去焦點）
    void requestKeyboard(bool open);
    // §VR-KBD-REMEMBER：任何執行緒（Session 在拆 XrContext 之前、main thread 呼叫）。這一場使用者拖過 VR 串流的鍵盤
    // → 回 Save＋最後的位置；拖到不合理的地方（背後、太遠……）→ 回 Reset（存檔要刪掉、下次回預設）；沒拖過 → None。
    // 取一次就清掉
    enum class KbPlaceChange { None, Save, Reset };
    KbPlaceChange takeVrKeyboardPlacement(xrkbplace::Offset* out);
    // §VR-SHELL：任何執行緒：session 已在跑時換想要的顯示更新率（同 Options.preferredRefreshHz；影片模式依片子的 fps，
    // 回介面時 0＝不再要求）。frame thread 下一格經 XR_FB_display_refresh_rate 要求最接近的值
    void setPreferredRefreshHz(float hz) { m_PendingRefreshHz.store(hz, std::memory_order_release); }
    // §VR-SHELL：任何執行緒：true＝之後每一格都不送任何圖層（xrEndFrame 的 layerCount＝0）。結束之前先清空畫面，讓 SteamVR
    // 在我們還活著的時候拆掉它替 quad 圖層建的覆蓋層（openxr_quadlayer_*）；見 xrshell.cpp 的 shutdownXrForExit
    void setBlank(bool on) { m_Blank.store(on, std::memory_order_release); }
    // 最近一格 xrWaitFrame 返回的時刻、那一格的預測顯示時刻（steady ns；沒有時間換算時是「返回後兩個週期」的估計值）
    // 與週期。播放器照它決定每一張影片幀什麼時候交出去（playersync.h）。還沒有＝全部 0
    struct DisplayTiming {
        uint64_t wakeNs = 0;
        uint64_t displayNs = 0;
        uint64_t periodNs = 0;
        bool exact = false;
    };
    DisplayTiming displayTiming() const;

    // §VR-SHELL：這個行程是頭盔 VR 介面開的子行程（stream／play 的 --xr-handback）。shutdown() 時先在 stderr 印
    // "VIPLE-XR-STATE HANDBACK"，最多等 6 秒讓介面開回它的 session（SteamVR 直接把這邊的 session 結束掉，中間不會沒有
    // XR 程式而叫出儀表板），等不到才自己結束。main() 在建立 XrContext 之前設
    static void setHandBackOnShutdown(bool on);

    // 執行期載入 Vulkan loader（Linux：libvulkan.so.1；Windows：vulkan-1.dll），app 不連 -lvulkan。
    static PFN_vkGetInstanceProcAddr loadVulkanLoader(QString* error);

    static const char* sessionStateName(int state);

private:
    bool createInstance(QString* error);
    // waitBudgetMs：頭盔還沒準備好（XR_ERROR_FORM_FACTOR_UNAVAILABLE）時最多重試多久（上限 10 s）
    bool createSystem(int waitBudgetMs, QString* error);
    bool createVulkan(QString* error);
    bool createVulkanAt(QString* error, bool pyroWave13);  // §PYROWAVE-XR-ZC：createVulkan 的本體
    void destroyVulkanObjects();                           // 建到一半失敗時清掉（不碰 XrInstance）
    bool createSession(QString* error);
    bool createQuadSwapchain(QString* error);
    bool createActions(QString* error);
    bool waitForReadyAndBegin(int timeoutMs, QString* error);
    void destroyAll();
    // §XR-EXIT-PREP：有上限的 queue idle（空 submit＋fence）。回 0＝沒測（沒有 device／queue、GPU 已標卡住或建 fence 失敗）、
    // 1＝已閒置（順便把 upload pending 清掉）、2＝等 fence 逾時、3＝送出或等待失敗。不標 GPU wedged，呼叫端決定。
    int probeQueueIdle(uint64_t timeoutNs, uint64_t* waitedNs);
    // §XR-EXIT-LOG：frame thread 每送出一格 xrEndFrame 記下 layer 數與時刻（收尾摘要用；只在 frame thread 寫）
    void noteExitFrame(uint32_t layerCount, bool ok, uint64_t endNs);
    void logExitSummary();  // 一場一行 [VIPLE-XR-EXIT]，shutdown() 收完後呼叫

    // 回傳 false 表示 instance 已失效（LOSS_PENDING／EXITING）
    bool pollEvents();
    void handleStateChange(XrSessionState state);
    void frameThreadMain();
    bool clearImage(VkImage img, float r, float g, float b, float a = 1.0f);
    // §VRDUAL-2B：兩組上傳槽有一組沒在 GPU 上就回 true（不佔用）。兩組都還 pending 才回 false。
    bool cmdIdle(uint64_t timeoutNs);
    void cmdSubmitted();
    // §VRDUAL-11A：xrWaitFrame／xrBeginFrame／xrEndFrame 的相位。卡住時看門狗只記 log 並走 onEnded。
    void watchdogThreadMain();
    void noteXrPhase(int phase, uint32_t epoch);
    void clearXrPhase();
    // §VRDUAL-2B：挑一個沒在用的上傳槽（輪替）。沒有就回 -1，並設 m_ActiveUpload。
    int acquireUploadSlot(uint64_t timeoutNs);
    bool peekUploadSlot(uint64_t timeoutNs);
    bool ensureUploadStaging(int slot, VkDeviceSize bytes);
    // §VRDUAL-5A：kind 0＝整張、1＝部分列、2＝沒變。約 10 秒印一次 [VIPLE-XR-SHELLUP]。
    void noteShellUpload(int kind, uint32_t rows);
    // X3：loading／狀態 quad 只清一次色，之後的幀重用最後 release 的影像（a<1 時 rgb 應為預乘值）
    bool ensureSolidQuad(XrSwapchain sc, VkImage* images, uint32_t count, bool* ready, float r, float g, float b,
                         float a = 1.0f);
    // 虛擬鍵盤：把 QImage 經 staging buffer 複製進 swapchain 影像（格式需為 8-bit RGBA／BGRA）
    // §PERF-R3（2026-11-26）：bottomUp＝來源列由下往上（見 setShellImage），抄進 staging 時倒過來
    // §VRDUAL-5A：shellIncremental 只給 VR Shell。依「這一張 swapchain image 上次的像素」只上傳有變的列。
    bool uploadImage(XrSwapchain sc, VkImage* images, uint32_t count, const QImage& img, bool bottomUp = false,
                     bool shellIncremental = false);
    bool createSolidSwapchain(uint32_t w, uint32_t h, XrSwapchain* sc, VkImage** images, uint32_t* count, const char* what);
    // 每一格呼叫一次；視窗滿了就印 10 s 行並回 true。deferPrint＝這一格已經印過 [VIPLE-VR-LDIAG] 那一組：滿了也先不印，
    // 留到下一格（兩組錯開，見 frameThreadMain 的 §VR-LOGSPLIT）
    bool maybeLogStats(uint64_t nowNs, bool deferPrint = false);
    // §XR-REFRESH-LATE：session 已在跑、量到的幀週期不是想要的更新率時，重新列舉並再要求一次（frame thread）
    void requestRefreshLate(double measuredHz);
    // §VR-RATE-HZ（frame thread）：每個顯示格一次，在 AutoRate 送出決定之前（「該降半速」先改成降面板更新率）
    void pcvrRateHzSlot(uint64_t nowUs, uint32_t periodUs);
    bool pcvrRequestPanelHz(float hz, const char* why, xrrate::HzLadder::PanelPath path);
    // §VR-RATE-HZ（frame thread）：向 runtime 要求面板更新率（XR_FB_display_refresh_rate）；回傳 runtime 有沒有接受
    bool pcvrRequestPanelHz(float hz, const char* why);

    Options m_Options;

    XrInstance m_Instance = XR_NULL_HANDLE;
    XrSystemId m_SystemId = XR_NULL_SYSTEM_ID;
    XrSession m_Session = XR_NULL_HANDLE;
    XrSpace m_LocalSpace = XR_NULL_HANDLE;
    XrSpace m_ViewSpace = XR_NULL_HANDLE;
    XrSwapchain m_QuadSwapchain = XR_NULL_HANDLE;
    // action set：SteamVR 要 app 掛上 action set 並每幀 xrSyncActions 才給 FOCUSED。
    // X4：XrInput 擁有 action set／actions／aim space（射線滑鼠）；m_ActionSet 只是它的 handle 副本。
    XrActionSet m_ActionSet = XR_NULL_HANDLE;
    XrInput* m_Input = nullptr;
    // M4a R2：PCVR 模式的控制器（取代 XrInput；一個 session 只能 attach 一組 action set）
    XrVrControllers* m_VrCtl = nullptr;
    // X4：指標 quad（白色小方塊，畫在命中點）
    XrSwapchain m_PointerSwapchain = XR_NULL_HANDLE;
    uint32_t m_PointerImageCount = 0;
    VkImage* m_PointerImages = nullptr;
    bool m_PointerReady = false;
    static constexpr uint32_t kPointerPx = 16;
    // 虛擬鍵盤：整塊貼圖＋hover／按下高亮（半透明，預乘 alpha）
    XrSwapchain m_KbSwapchain = XR_NULL_HANDLE;
    uint32_t m_KbImageCount = 0;
    VkImage* m_KbImages = nullptr;
    bool m_KbUploaded = false;
    bool m_KbUnsupportedLogged = false;
    uint64_t m_KbDumpedMask = 0;  // dev --xr-dump-keyboard：已經存過檔的狀態（bit＝鍵盤狀態位元組）
    XrSwapchain m_KbHoverSwapchain = XR_NULL_HANDLE;
    uint32_t m_KbHoverImageCount = 0;
    VkImage* m_KbHoverImages = nullptr;
    bool m_KbHoverReady = false;
    XrSwapchain m_KbPressSwapchain = XR_NULL_HANDLE;
    uint32_t m_KbPressImageCount = 0;
    VkImage* m_KbPressImages = nullptr;
    bool m_KbPressReady = false;
    // 貼圖由背景執行緒畫：第一次 QPainter 畫字要初始化字型系統，Windows 上約 3 s，放在 XR thread
    // 會整段漏幀。bring-up 後先畫無修飾鍵版本（順便暖字型），其餘組合（黏滯修飾鍵變色／大寫）第一次
    // 用到時才畫；畫好之前沿用舊貼圖，基本貼圖好之前不顯示鍵盤。
    void keyboardRenderThreadMain();
    std::thread m_KbRenderThread;
    std::mutex m_KbRenderMutex;
    std::condition_variable m_KbRenderCv;
    // 索引＝鍵盤狀態位元組（黏滯修飾鍵 4 bit｜Caps｜頁面，見 XrKeyboard::kState*）；只有用到的組合才會畫
    int m_KbRenderRequest = -1;               // 要畫的狀態（-1＝沒有）；受 m_KbRenderMutex 保護
    bool m_KbRenderCancel = false;            // 受 m_KbRenderMutex 保護
    std::atomic<uint64_t> m_KbReadyMask{0};   // bit m＝m_KbCache[m] 已畫好
    QImage m_KbCache[XrKeyboard::kStateCount];
    int m_KbUploadedMods = -1;                // 目前 swapchain 裡是哪一種組合
    // §VRDUAL-2B：staging 跟 command buffer 一組，見 m_Upload。不再使用單一 m_Staging。
    int64_t m_QuadFormat = 0;
    uint32_t m_QuadImageCount = 0;
    VkImage* m_QuadImages = nullptr;  // new[]，m_QuadImageCount 個
    bool m_QuadReady = false;         // loading quad 已清色並 release 過（frame thread）
    // X3：stale 狀態 quad（影像超過 1 s 沒更新時疊在螢幕上緣之上）
    XrSwapchain m_StatusSwapchain = XR_NULL_HANDLE;
    uint32_t m_StatusImageCount = 0;
    VkImage* m_StatusImages = nullptr;
    bool m_StatusReady = false;
    static constexpr uint32_t kStatusW = 768;   // 2026-11-12：原本是 256x32 的純色條，使用者看不懂（「黃底通知但看不到字」）→ 加字
    static constexpr uint32_t kStatusH = 96;
    bool ensureStatusLabel();
    // §VR-PLAYER
    std::atomic<int> m_PlayerProj{0};
    std::atomic<int> m_PlayerStereo{0};
    std::atomic<float> m_PlayerEyeOffRad{0.0f};
    std::atomic<float> m_PlayerAspect{0.0f};
    std::atomic<float> m_PlayerDistM{0.0f};     // 0＝沒要求
    std::atomic<float> m_PlayerFovDeg{0.0f};
    std::atomic<bool> m_PlayerScreenDirty{false};
    std::mutex m_PanelMutex;
    QImage m_PanelImg;                          // m_PanelMutex
    bool m_PanelDirty = false;                  // m_PanelMutex
    std::atomic<bool> m_PanelVisible{false};
    XrSwapchain m_PanelSwapchain = XR_NULL_HANDLE;
    uint32_t m_PanelImageCount = 0;
    VkImage* m_PanelImages = nullptr;
    bool m_PanelUploaded = false;               // frame thread
    std::mutex m_SubMutex;
    QImage m_SubImg;                            // m_SubMutex
    bool m_SubDirty = false;                    // m_SubMutex
    std::atomic<bool> m_SubVisible{false};
    XrSwapchain m_SubSwapchain = XR_NULL_HANDLE;
    uint32_t m_SubImageCount = 0;
    VkImage* m_SubImages = nullptr;
    bool m_SubUploaded = false;                 // frame thread
    // §XR-HOTKEYS：說明面板
    std::mutex m_HelpMutex;
    QImage m_HelpImg;                           // m_HelpMutex
    bool m_HelpDirty = false;                   // m_HelpMutex
    std::atomic<bool> m_HelpVisible{false};
    XrSwapchain m_HelpSwapchain = XR_NULL_HANDLE;
    uint32_t m_HelpImageCount = 0;
    VkImage* m_HelpImages = nullptr;
    bool m_HelpUploaded = false;                // frame thread
    int m_HelpUploadRetries = 0;                // frame thread
    bool m_HelpLogged = false;                  // frame thread
    float m_BaseScreenW = 0.0f;                 // §XR-SCREEN-SIZE：100% 時的螢幕寬（虛擬鍵盤不跟著放大）
    // §VR-PADMODE：PCVR 提示
    std::mutex m_ToastMutex;
    QImage m_ToastImg;                          // m_ToastMutex
    bool m_ToastDirty = false;                  // m_ToastMutex
    std::atomic<int64_t> m_ToastUntilMs{0};     // steady_clock 毫秒；0＝不顯示
    XrSwapchain m_ToastSwapchain = XR_NULL_HANDLE;
    uint32_t m_ToastImageCount = 0;
    VkImage* m_ToastImages = nullptr;
    bool m_ToastUploaded = false;               // frame thread
    // §TIPS
    enum : int { kTipOff = 0, kTipWaiting = 1, kTipContentUp = 2 };
    std::atomic<int> m_TipState{0};
    QImage m_TipImg;                            // setLoadingTip 設好才把 m_TipState 改成 kTipWaiting，之後不再改；frame thread 讀
    QString m_TipText;                          // 同上；startDualIntro 把它畫進過場面板
    transitiontips::LoadingGate m_TipGate;      // frame thread
    bool m_ToastTexIsTip = false;               // frame thread：提示的 swapchain 現在放的是這一條（不是 showToast 的圖）
    int m_TipUploadRetries = 0;                 // frame thread

    // §VR-DUAL-INTRO
    void introThreadMain();
    void stopIntroThread();
    XrSwapchain m_IntroSwapchain = XR_NULL_HANDLE;
    VkImage* m_IntroImages = nullptr;
    uint32_t m_IntroImageCount = 0;
    std::thread m_IntroThread;                  // 每 33 ms 畫一張
    std::mutex m_IntroMutex;
    QImage m_IntroImg;                          // m_IntroMutex
    bool m_IntroDirty = false;                  // m_IntroMutex
    XrIntro::Info m_IntroInfo;                  // 開始前設好，之後只有畫圖的執行緒讀
    std::atomic<bool> m_IntroRunning{false};    // 畫圖的執行緒還在跑（frame thread 看它決定要不要疊面板）
    std::atomic<bool> m_IntroStop{false};
    std::atomic<int64_t> m_IntroStartMs{0};
    std::atomic<int64_t> m_IntroActiveAtMs{-1};   // host 進 ACTIVE 的時刻（steady clock 毫秒）；-1＝還沒
    std::atomic<int64_t> m_IntroDegradedAtMs{-1};
    bool m_IntroUploaded = false;               // frame thread
    bool m_IntroPlaced = false;                 // frame thread
    XrPosef m_IntroPose = {};                   // frame thread：面板在 m_TrackSpace 的位置
    // §VR-LOWBATT
    std::mutex m_BattMutex;
    QImage m_BattImg;                           // m_BattMutex
    // frame thread only: consecutive failed uploads of the current image (retry is bounded)
    int m_BattUploadRetries = 0;
    int m_ToastUploadRetries = 0;
    int m_SubUploadRetries = 0;    // §REVIEW-1119：字幕、控制列上傳失敗時下一格再試（同 toast，最多 30 次）
    int m_PanelUploadRetries = 0;
    int m_ShellUploadRetries = 0;
    bool m_BattDirty = false;                   // m_BattMutex
    std::atomic<bool> m_BattVisible{false};
    XrSwapchain m_BattSwapchain = XR_NULL_HANDLE;
    uint32_t m_BattImageCount = 0;
    VkImage* m_BattImages = nullptr;
    bool m_BattUploaded = false;                // frame thread
    // §VR-HUD
    std::mutex m_HudMutex;
    QImage m_HudImg;                            // m_HudMutex
    bool m_HudDirty = false;                    // m_HudMutex
    std::atomic<bool> m_HudVisible{false};
    std::atomic<bool> m_HudAllowed{false};      // 見 statusPanelAllowed()
    std::atomic<uint8_t> m_HudBlockReason{static_cast<uint8_t>(xrstatus::BlockReason::NotRendering)};
    XrSwapchain m_HudSwapchain = XR_NULL_HANDLE;
    uint32_t m_HudImageCount = 0;
    VkImage* m_HudImages = nullptr;
    bool m_HudUploaded = false;                 // frame thread
    void saveStatusShot(const QImage& leftEye, const QString& path);  // dev（.shot）
    int m_HudUploadRetries = 0;                 // frame thread
    // §VR-SHELL
    std::mutex m_ShellMutex;
    // 還沒上傳的介面圖（m_ShellMutex）。平常只留最新的一張；捲動中（queued）依序排隊、每個顯示格用一張：GUI 執行緒偶爾
    // 晚一格時，補上來的兩張分給兩格顯示，不會停一格再跳兩步。這一段捲動之後就多那一格的緩衝，停下來就用完
    struct ShellPic {
        QImage img;
        bool bottomUp = false;                  // §PERF-R3（2026-11-26）：列由下往上
        double scroll = 0.0;
    };
    static constexpr size_t kShellQueueMax = 3;
    std::deque<ShellPic> m_ShellQueue;
    double m_ShellShownScroll = 0.0;            // frame thread：目前顯示的那張的捲動位置
    std::atomic<bool> m_ShellActive{false};
    std::atomic<float> m_PendingRefreshHz{-1.0f};  // -1＝沒有新要求
    std::atomic<bool> m_Blank{false};
    XrSwapchain m_ShellSwapchain = XR_NULL_HANDLE;
    uint32_t m_ShellImageCount = 0;
    VkImage* m_ShellImages = nullptr;
    bool m_ShellUploaded = false;               // frame thread
    bool m_ShellLogged = false;                 // frame thread
    // §VRDUAL-5A：每張 swapchain image 上次寫入的像素（由上往下、每列 w*4、無 padding）。超過 4 張就每次整張複製。
    static constexpr uint32_t kShellSnapImages = 4;
    static constexpr uint32_t kShellStripRows = 32;
    XrSwapchain m_ShellSnapSc = XR_NULL_HANDLE;
    uint32_t m_ShellSnapW = 0;
    uint32_t m_ShellSnapH = 0;
    std::vector<uint64_t> m_ShellSnap[kShellSnapImages];  // 8 對齊，條帶用 uint64 比對
    uint64_t m_ShellUpNs = 0;
    uint32_t m_ShellUpN = 0;
    uint32_t m_ShellUpFull = 0;
    uint32_t m_ShellUpPart = 0;
    uint32_t m_ShellUpSkip = 0;
    uint64_t m_ShellUpRows = 0;
    mutable std::mutex m_TimingMutex;
    DisplayTiming m_DisplayTiming;              // m_TimingMutex
    XrDesktopScreen* m_Screen = nullptr;  // X3 擺放（frame thread 用；requestRecenter 任何執行緒）
    int m_StaleState = 0;                 // 0 無影像、1 正常、2 stale（>1 s）、3 lost（>5 s，顯示 loading）
    bool m_LoggedLayerKind = false;
    std::vector<uint32_t> m_XrCpuUs;      // 本視窗 XR thread 每幀 CPU 時間（xrWaitFrame 返回→xrEndFrame 返回）
    uint64_t m_BringUpNs = 0;
    bool m_TestRecenterDone = false;
    bool m_TestFailFired = false;          // X5（dev）
    std::atomic<bool> m_SimExit{false};    // X5（dev）：模擬的 runtime EXITING
    int m_MissEventsLogged = 0;
    uint64_t m_DiagWaitNs = 0, m_DiagLockNs = 0, m_DiagBeginNs = 0, m_DiagEndNs = 0;  // X3 漏幀診斷
    XrVersion m_ApiVersion = 0;
    QStringList m_EnabledExtensions;
    QStringList m_ReferenceSpaces;
    bool m_HasRefreshRate = false;
    bool m_EyeGazeSupported = false;
    std::atomic<bool> m_PcvrGazeFovea{false};
    struct GazeClientStats {
        uint32_t totalSamples = 0;
        uint32_t validSamples = 0;
        std::vector<uint32_t> ageMs10s;
        uint32_t noTime = 0;        // runtime 沒填 XrEyeGazeSampleTimeEXT.time（=0）
        uint32_t futureTime = 0;    // time 比查詢當下還晚（runtime 回的是預測時間，不是取樣時間）
        int64_t deltaMinUs = INT64_MAX;  // xrNow - time（有填時），可為負
        int64_t deltaMaxUs = INT64_MIN;
        uint64_t lastLogNs = 0;
    } m_GazeStats;
    std::mutex m_GazeMutex;  // m_GazeStats（tracking thread 寫、10 s 記一次）

    PFN_vkGetInstanceProcAddr m_Gipa = nullptr;
    VkInstance m_VkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice m_VkPhysicalDevice = VK_NULL_HANDLE;
    VkDevice m_VkDevice = VK_NULL_HANDLE;
    uint32_t m_QueueFamily = 0;
    VkQueue m_Queue = VK_NULL_HANDLE;
    std::atomic<int> m_PcvrFoveaPct{100};
    std::atomic<int> m_PcvrFoveaInsetU0{0};  // §VR-FOVEA-INSET
    std::atomic<int> m_PcvrTileW{0};         // §VR-FOVEA-TILES
    std::atomic<int> m_PcvrTileH{0};
    std::atomic<int> m_PcvrTileRW{0};
    std::atomic<int> m_PcvrTileRH{0};
    std::atomic<int> m_PcvrStreamDiv{1};   // §VR-LATCH-WAIT（見 setPcvrStreamDiv）
    std::atomic<bool> m_LostByGpu{false};  // frame thread 看到就當成 session loss
    std::atomic<bool> m_GpuWedged{false};  // M4a 收尾：GPU 等待逾時（見 waitSemaphoreBounded）
    uint32_t m_VkApiVersion = 0;
    VkCommandPool m_CmdPool = VK_NULL_HANDLE;
    // §VRDUAL-2B：兩組 command buffer、fence、staging。pending 的那組不重錄（turnip 會在重設後崩潰）。
    struct UploadSlot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool pending = false;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMem = VK_NULL_HANDLE;
        void* stagingPtr = nullptr;
        VkDeviceSize stagingSize = 0;
    };
    static constexpr int kUploadSlots = 2;
    UploadSlot m_Upload[kUploadSlots];
    int m_UploadCursor = 0;   // 下一組優先用這一槽（frame thread）
    int m_ActiveUpload = -1;  // acquireUploadSlot 挑到的槽
    // §XR-EXIT-ORDER：probeQueueIdle 逾時或等待失敗的 idle fence。當下可能還被 GPU 參照，先記著；下一次
    // 探測成功（確定佇列做完）或裝置銷毀前一起 DestroyFence；GPU 已卡住就不收（跟 device 一起洩漏）。
    std::vector<VkFence> m_ExitPendingFences;
    bool m_CmdTimeoutLogged = false;
    std::mutex m_QueueMutex;
    std::vector<const char*> m_DevExts;
    VkPhysicalDeviceFeatures2 m_EnFeat2 = {};
    VkPhysicalDeviceVulkan11Features m_EnF11 = {};
    VkPhysicalDeviceVulkan12Features m_EnF12 = {};
    VkPhysicalDeviceVulkan13Features m_EnF13 = {};  // §PYROWAVE-XR-ZC：只在 1.3 device 掛上鏈
    bool m_PyroWaveVk13 = false;                    // §PYROWAVE-XR-ZC：device 是 1.3 且 PyroWave 要的功能都開了
    bool m_HaveFeatureChain = false;
    XrVideo* m_Video = nullptr;
    // §VR-RATE-AUTO：判斷器只在 frame thread 用；host 的回覆經 m_RateReply 交過去（bit31＝有值、bit24＝accepted、
    // bit16..23＝div、bit0..15＝seq）
    xrrate::AutoRate m_RateAuto;
    std::atomic<uint32_t> m_RateReply {0};
    std::atomic<int> m_RateDiv {1};
    bool m_RateDisabledLogged = false;
    // §VR-RATE-CAUSE-HOST（frame thread）：上一張顯示的影像帶的 host 累計缺格（XrVideo::Current::hostGapCum）；
    // m_RateHostEpisode＝「host 沒出畫格」那一行已經印過、還沒結束
    uint32_t m_RateHostCum = 0;
    bool m_RateHostCumValid = false;
    bool m_RateHostEpisode = false;
    // §VR-MODES（frame thread）：這一格顯示的是不是補出來的那一半（XrVideo::Current::synthShown）。正在補幀、這一格
    // 不是新影像、卻也沒有補出來的影像可顯示＝AutoRate 的 Window::bareRep（補幀模式「撐不住」的訊號之一；
    // §VR-SWAP-REUSE 自己決定不補的格除外，記在 Window::bareReuse）
    bool m_RateSynthShown = false;
    // §VR-MODES：這一格沒有補幀可顯示時的原因（XrVideo::Current::noSynthWhy），與每 10 秒的分項計數
    uint8_t m_RateNoSynthWhy = 0;
    xrsynth::BareBy m_ModesBareBy;
    std::atomic<bool> m_RateResetReq {false};
    // §VR-SYNTH-AUTO（frame thread）：自動半速時要不要補幀（pcvrSynthAuto 才用）
    xrrate::SynthGate m_SynthGate;
    // §VR-SYNTH-DUAL（frame thread）：手動的場次被擋住時關掉補幀的配置；m_SynthOffBySession＝Session 說這一場不補（main thread 設）
    xrsynth::ManualGate m_SynthManual;
    std::atomic<bool> m_SynthOffBySession {false};
    xrsynth::SynthBlock m_SynthBlockLogged = xrsynth::SynthBlock::None;
    xrsynth::SlotWindow m_SynthSlots;  // §VR-SYNTH-SLOTS
    xrrate::SynthLoadGuard m_SynthGuard;  // §VR-SYNTH-LOADGUARD：雙顯卡的場次真的關，其餘只印 log
    // §VR-LATCH-HZ（frame thread）：穩定之後的顯示更新率（PCVR 每格在延後挑影像之前餵，見 xrdisplayhz.h）；
    // m_LatchDelayEffUs＝現在實際延後多久（設定值照更新率換算）
    xrdisp::StableHz m_DisplayHz;
    uint32_t m_LatchDelayEffUs = 0;
    // §VR-SYNTH-EYE-CENTRE（frame thread）：最近一次印出的每眼中心（cxL、cxR、cyL、cyR；-1＝還沒印過）
    float m_EyeCentreLogged[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    // §VR-SHELL-VIS（frame thread）：介面看不看得到（變了才經 onShellVisibility 通知）
    xrshellvis::Gate m_ShellVis;
    void shellVisUpdate(const xrshellvis::Gate::In& vin, int state);
    xrsynth::EventGate m_GuardEv;  // §VR-SYNTH-RING：[VIPLE-VR-GUARD-EV] 每秒最多一筆（XR frame thread）
    // §VR-RATE-HZ（2026-12-05）：自動降頭盔面板的更新率。判斷器（HzLadder）只在 frame thread 用；
    // m_RateHzArm＝resetPcvrRate() 交過來的這一場協商更新率（0＝不用）；host 的 S2C_HZ 經 m_RateHzMsgs 交過來；
    // m_RateHzRestore＞0＝面板被這個功能換過，shutdown() 要求回這個值
    struct RateHzMsg {
        uint32_t targetKbps;
        uint16_t hzX10, seq, qpX10;
        uint8_t result, flags, div;
    };
    xrrate::HzLadder m_RateHz;
    std::atomic<float> m_RateHzArm {0.0f};
    std::atomic<float> m_RateHzRestore {0.0f};
    std::mutex m_RateHzMsgMutex;
    RateHzMsg m_RateHzMsgs[16] = {};
    uint32_t m_RateHzMsgN = 0;                    // m_RateHzMsgMutex
    std::atomic<uint32_t> m_RateHzMsgPending {0}; // 有沒有訊息（frame thread 沒有訊息時不拿鎖）
    float m_RateHzStart = 0.0f;                   // 以下都是 frame thread
    bool m_RateHzConfigured = false;
    uint32_t m_RateHzLastPeriodUs = 0;
    uint32_t m_RateHzStableSlots = 0;
    uint32_t m_RateHzOffLogged = 0;               // 已經印過的停用原因（bit）
    bool m_RateHzRuntimePath = false;  // §VR-RT-PACE：host 最近一則 S2C_HZ 說這一場走它自己的 OpenXR runtime
    uint32_t m_RateHzHeld = 0;                    // 「該降半速」被接手、但還在停留時間內沒有動作的次數
    uint32_t m_RateHzTargetKbps = 0;
    uint64_t m_RateHzAskUs = 0;                   // 向 runtime 要求面板更新率的時刻（量切換花多久）
    uint64_t m_RateHzLogUs = 0;
    // §VR-RATE-HZ-SETTING：改 SteamVR 設定的那條面板途徑（自己的執行緒執行 vrcmd；shutdown() 同步還原）
    xrrate::PanelSetting m_PanelSetting;
    uint32_t m_PanelSettingTicket = 0;            // 以下 frame thread
    struct TestPanelStep {
        double atSec;
        float hz;  // 0＝floor（回開場的更新率＋半速）
        bool half = false;  // §VR-MODES（dev）：面板換到 hz、串流半速（「120s」）
    };
    // §VR-MODES（2026-12-05）：模式表（xrmodes.h）。frame thread；host 回了更新率的查詢之後才設定（m_ModesOn），
    // 之後升降都由它決定，HzLadder／AutoRate 只執行
    xrrate::ModeLadder m_Modes;
    bool m_ModesOn = false;
    bool m_ModesPinned = false;                   // 面板的更新率被使用者在頭盔上改過：這一場不再自己換面板
    bool m_ModesMvLive = false;                   // host 回報 VIPLE_VR_HZ_F_MV_LIVE
    uint64_t m_ModesLogUs = 0;
    std::vector<TestPanelStep> m_TestPanelPlan;   // dev 的時間表（configure 時解析）
    size_t m_TestPanelNext = 0;
    uint64_t m_TestPanelStartUs = 0;

    // §VR-LOGASYNC：10 s 彙總行（[VIPLE-XR] 10s、[VIPLE-VR-LDIAG]、[VIPLE-VR-XRLOOP]、[VIPLE-VR-MTP10] 等）frame thread 只組字串，
    // 由這條佇列的執行緒呼叫 SDL_LogInfo；shutdown() 在 frame thread 結束之後印完剩下的
    static void asyncLogSink(const std::string& line);
    xrlog::AsyncLines m_AsyncLog{&XrContext::asyncLogSink};
    std::thread m_FrameThread;
    std::thread m_WatchdogThread;              // §VRDUAL-11A
    std::atomic<bool> m_WatchdogStop{false};
    std::atomic<int> m_XrPhase{0};             // 0 閒置、1 xrWaitFrame、2 xrBeginFrame、3 xrEndFrame
    std::atomic<uint64_t> m_XrPhaseSinceNs{0};
    std::atomic<uint32_t> m_XrPhaseEpoch{0};   // §VRDUAL-11A：這次相位屬於哪個 m_FrameEpoch。舊執行緒的解構子不能清掉新的
    std::atomic<bool> m_XrApiStuck{false};     // 看門狗認定呼叫超過 3 秒；shutdown 改 detach、不銷毀 runtime
    std::atomic<int> m_XrStuckPhase{0};        // §VRDUAL-11A：觸發當下的相位，detach 那一行用（呼叫返回後 m_XrPhase 會清成 0）
    std::atomic<uint32_t> m_FrameEpoch{0};     // §VRDUAL-11A：bringUp 重入時加一。已 detach 的舊 frame thread 返回後不要碰新的 session
    bool m_XrLeakLogged = false;               // §VRDUAL-11A：洩漏 runtime 那一行只印一次（destructor 會再進 shutdown）
    // §XR-EXIT-PREP／§XR-EXIT-LOG：收尾各步的時刻與最後幾格 xrEndFrame 的 layer 數。frame thread 寫前面那些、
    // shutdown() 在 join 之後讀；m_ExitLogged 只在 shutdown()（主執行緒）用。detached 時不讀 frame thread 寫的欄位。
    struct ExitTrace {
        static constexpr int kRecentFrames = 8;
        bool hadInstance = false;
        uint64_t shutdownStartNs = 0;
        uint64_t requestIssuedNs = 0;       // shutdown() 設 m_ExitRequested 的時刻
        uint64_t waitThreadDoneNs = 0;      // shutdown() 等 frame thread 結束（join 或 detach）之後
        // 前置收尾（frame thread）
        uint64_t prepStartNs = 0;
        uint64_t prepEndNs = 0;
        uint32_t prepTarget = 0;
        uint32_t prepSent = 0;
        uint8_t prepSkip = 0;               // xrexit::SkipReason
        bool prepStopped = false;
        uint64_t prepIdleStartNs = 0;
        uint64_t prepIdleEndNs = 0;
        int prepIdleResult = 0;             // probeQueueIdle()：0 沒測、1 閒置、2 逾時、3 失敗
        uint64_t reqCallNs = 0;
        uint64_t reqReturnNs = 0;
        int reqResult = 0;                  // XrResult
        int stateAtReq = -1;
        uint64_t stoppingNs = 0;
        uint64_t endSessionStartNs = 0;
        uint64_t endSessionReturnNs = 0;
        bool endSessionForced = false;
        uint64_t threadExitNs = 0;
        uint64_t lastFrameEndNs = 0;
        uint64_t lastLayeredFrameEndNs = 0;
        uint32_t recentHead = 0;            // 下一個要寫的格
        uint32_t recentCount = 0;
        int32_t recentLayers[kRecentFrames] = {};  // -1＝那一格 xrEndFrame 失敗；其餘＝送出的 layerCount
        // destroyAll()（主執行緒）
        int stateAtDestroy = -1;
        uint64_t destroyStartNs = 0;
        uint64_t destroyEndNs = 0;
        bool idleWaitRun = false;
        uint64_t idleWaitStartNs = 0;
        uint64_t idleWaitEndNs = 0;
        int idleWaitResult = 0;             // 第一次 probeQueueIdle(2 s)：停 render thread 之後、釋放影像之前
        uint64_t videoStopDurNs = 0;        // 有期限停影像 render thread 花的時間
        bool videoStopTimedOut = false;     // 期限內停不下來（已 detach）
        uint64_t videoDestroyDurNs = 0;
        bool postIdleWaitRun = false;       // 第二次 probeQueueIdle(2 s)：正常釋放影像之後
        uint64_t postIdleWaitStartNs = 0;
        uint64_t postIdleWaitEndNs = 0;
        int postIdleWaitResult = 0;
        uint64_t objectsDestroyDurNs = 0;   // swapchain／action／space
        uint64_t sessionDestroyDurNs = 0;
        uint64_t vkDestroyDurNs = 0;        // VkDevice／VkInstance
        uint64_t xrInstDestroyDurNs = 0;    // xrDestroyInstance
        uint32_t destroyFlags = 0;          // bit0＝destroyAll 提早返回（frame thread 被放生／API 卡住）
                                            // bit1＝影像 render thread 被放生（整個 runtime／video 留著）
    };
    ExitTrace m_ExitTrace;
    bool m_ExitLogged = false;
    std::atomic<bool> m_ShutdownStarted{false};
    static constexpr int kXrPhaseWait = 1;
    static constexpr int kXrPhaseBegin = 2;
    static constexpr int kXrPhaseEnd = 3;
    friend struct XrPhaseScope;
    std::atomic<bool> m_FrameThreadRunning{false};
    std::atomic<bool> m_FrameThreadDetached{false};  // §REVIEW-1207：見 frameThreadDetached()
    std::atomic<bool> m_VideoThreadDetached{false};  // §XR-EXIT-ORDER：影像 render thread 停不下來被放生
    std::atomic<bool> m_DetachCounted{false};        // §XR-OWNER：已計入 detachedContextCount()（同一物件只算一次）
    std::atomic<bool> m_StopRequested{false};
    std::atomic<bool> m_ExitRequested{false};  // shutdown() 要求 frame thread 走正常退出流程
    std::atomic<bool> m_HandingBack{false};    // §VR-SHELL：shutdown() 正在等 VR 介面接手（runtime 結束 session 不算意外）
    std::atomic<bool> m_Lost{false};
    std::atomic<bool> m_SessionBegun{false};
    std::atomic<int> m_State{0};

    mutable std::mutex m_StatsMutex;
    Stats m_Stats;
    uint64_t m_LastDisplayTime = 0;
    uint64_t m_LastPeriod = 0;
    uint64_t m_StatsWindowStartNs = 0;
    uint64_t m_WarmupEndNs = 0;  // steady clock；bring-up 成功 + 2 s
    Stats m_StatsAtWindowStart;
    XrFovf m_Fov[2] = {};
    XrPosef m_EyePose[2] = {};
    bool m_HaveViews = false;
    float m_RefreshHz = 0.0f;       // m_StatsMutex 保護（REFRESH_RATE_CHANGED_FB 事件會更新）
    float m_RequestedHz = 0.0f;     // M4a 收尾：xrRequestDisplayRefreshRateFB 成功要求的值；0＝沒要求
    uint32_t m_StablePeriodFrames = 0;  // m_StatsMutex：predictedDisplayPeriod 連續不變（±1%）的幀數
    int m_LateRefreshTries = 0;         // frame thread：session 跑起來後再要求更新率的次數（最多 2 次）
    bool m_PeriodSettled = false;       // m_StatsMutex：週期已穩定（且符合要求或等夠久）→ waitViews 可回報

    // ── M4a R1（PCVR）──
    XrSpace m_TrackSpace = XR_NULL_HANDLE;   // PCVR：STAGE→LOCAL_FLOOR→LOCAL（β 不用）
    QString m_TrackSpaceName;
    // §VR-PLAYAREA：STAGE 參考空間的遊玩區矩形邊界（公尺）
    bool m_HavePlayArea = false;
    float m_PlayAreaWidthM = 0.0f;
    float m_PlayAreaHeightM = 0.0f;
    // VR-FOVEA-BOUNDS: play-area rectangle as last reported by the runtime, and whether the head is outside it
    XrTime m_BoundsCheckedAt = 0;
    float m_BoundsW = 0.0f;
    float m_BoundsH = 0.0f;
    bool m_HeadOutside = false;
    // §VR-FOVEA-BOUNDS（12-07）：上次查到的矩形種類（xrfoveabounds::RectKind；0xff＝還沒查過）、每秒的頭部水平範圍
    uint8_t m_BoundsKind = 0xff;
    xrfoveabounds::HeadTrack m_HeadTrack;
    // §VR-FOVEA-FOCUS（12-07）：session 不是 FOCUSED 而關掉注視點 quad 的狀態（只拿來印轉換）
    bool m_InsetsFocusOff = false;
    XrPosef m_EyeToHead[2] = {};              // m_StatsMutex 保護（與 m_Fov 一起）
    bool m_HaveEyeToHead = false;
    // §VR-VIEWS-LOCK（2026-11-13）：PCVR 的每眼視角與眼位在第一次量到（＝/launch 協商給 host 的那一組）之後就不再改。
    // 之後每秒量到的值只拿來比對、記在這裡（frame thread）
    struct ViewDrift {
        uint32_t checks = 0, changed = 0;
        uint32_t moved = 0;        // 和上一次量到的不一樣的次數（＝runtime 的值自己在動；原本每動一次畫面就挪一次）
        float movedFovDeg = 0.0f;  // 相鄰兩次量測之間最大的視角差
        bool havePrev = false;
        XrFovf prevFov[2] = {};
        XrQuaternionf prevRot[2] = {};
        float fovDeg = 0.0f, posMm = 0.0f, rotDeg = 0.0f;  // 這個視窗裡的最大差距
        uint64_t lastLogNs = 0;
        bool everLogged = false;
    } m_ViewDrift;
    // §VR-KBD：VR 串流的虛擬鍵盤擺在哪（打開那一刻的頭部前下方，追蹤空間；frame thread）
    bool m_VrKbPlaced = false;
    XrPosef m_VrKbPose = {};
    // §VR-KBD-REMEMBER：這一場拖過之後的位置（frame thread）；同一場關掉再打開就用它，不必等存檔
    bool m_VrKbLearned = false;
    bool m_VrKbLearnedReset = false;  // 這一場最後一次拖到不合理的地方＝回預設
    xrkbplace::Offset m_VrKbLearnedOff;
    float m_VrKbOpenYaw = 0.0f;  // 這次打開那一刻的頭部 yaw（擺放用的座標系；拖動後的偏移也相對它算）
    // 交給 Session 存檔的那一份（frame thread 寫、main thread 取）
    std::mutex m_VrKbSaveMutex;
    KbPlaceChange m_VrKbSaveChange = KbPlaceChange::None;
    xrkbplace::Offset m_VrKbSaveOff;
    uint32_t m_RecW = 0, m_RecH = 0;
    std::condition_variable m_ViewsCv;        // waitViews 等 m_HaveEyeToHead 與 m_PeriodSettled
    // XrTime 換算（沒有＝nullptr，tracking 走 frameloop 模式）：Linux timespec、Windows QPC
    void* m_TimeConv = nullptr;
    bool m_TimeConvQpc = false;
    bool nowXrTime(XrTime* out) const;
    void pcvrAfterWaitFrame(XrTime predictedDisplayTime, uint64_t periodNs);
    // §FLAT-SYNTH：顯示格點（與 pcvrAfterWaitFrame 共用；PCVR 行為不變）
    struct DisplayGridTiming {
        uint64_t steadyNow = 0;
        int64_t ahead = 0;
        bool exact = false;
    };
    DisplayGridTiming calcDisplayGrid(XrTime predictedDisplayTime, uint64_t periodNs) const;
    void applyVideoDisplayGrid(const DisplayGridTiming& t, uint64_t periodNs);
    void pcvrTrackPhaseStep(std::vector<uint32_t>& mtpUs, uint64_t periodNs);
    bool buildProjection(XrSwapchain swapchain, const XrRect2Di& rect, const float renderRot[4], const float renderPos[3],
                         uint32_t echoSampleId, XrCompositionLayerProjection* proj,
                         XrCompositionLayerProjectionView views[2]);
    // §VR-FOVEA-LAYERS：中央區的兩個 quad（views＝這一格的 projection views；out＝每眼蓋住的範圍 x0, y0, x1, y1）
    bool headOutsidePlayArea(const XrCompositionLayerProjectionView views[2], XrTime now);
    bool buildInsetQuads(XrSwapchain swapchain, const XrRect2Di rects[2], const float out[2][4],
                         const XrCompositionLayerProjectionView views[2], XrCompositionLayerQuad quads[2]);
    bool m_LoggedInsetQuads = false;
    // §VR-FOVEA-REPROJ（2026-11-15，見 xrdevknobs.h）：projection 的眼睛位置改用顯示時的位置、全視野那塊也疊一份 quad
    void relocateViewsToDisplay(XrCompositionLayerProjectionView views[2]);
    bool buildFullQuads(const XrCompositionLayerProjectionView views[2], XrCompositionLayerQuad quads[2]);
    int m_LoggedLayersMode = -1;
    uint64_t m_LayersCycleStartNs = 0;  // 輪流（xrdev::effectiveCycleSec）從什麼時候起算
    int m_LayersCyclePhase = -1;
    // frame loop 最近一次的 HMD locate（frameloop 模式樣本；thread 模式也用它的 predict 估計）
    struct HmdSample {
        bool valid = false;
        float pos[3] = {};
        float rot[4] = {0, 0, 0, 1};
        float linVel[3] = {};
        float angVel[3] = {};
        uint64_t predictNs = 0;
        int64_t displayTime = 0;  // frame loop locate 用的 predictedDisplayTime（XrTime）
    };
    mutable std::mutex m_HmdMutex;
    HmdSample m_Hmd;
    std::atomic<int64_t> m_PredictAheadNs{0};  // written by the frame thread, read by the tracking thread             // predictedDisplayTime − xrWaitFrame 返回時的 XrTime（EMA）
    // §VR-POSEERR（2026-10-03）：算繪姿態（0x81）對「這一幀實際顯示時的頭部姿態」的誤差與落後時間。
    // 頭盔的重投影只修轉動，平移落後多少就是近物晃動的幅度。全部只在 frame thread 存取。
    struct PoseTrailPoint {
        int64_t t = 0;      // predictedDisplayTime（XrTime，ns）
        float pos[3] = {};
    };
    static constexpr int kPoseTrailLen = 64;  // 約 0.53 s（120 Hz）
    PoseTrailPoint m_PoseTrail[kPoseTrailLen];
    int m_PoseTrailHead = 0;
    int m_PoseTrailCount = 0;
    std::vector<float> m_PoseErrPosMm;        // 10 s 視窗
    std::vector<float> m_PoseErrRotDeg;
    std::vector<float> m_PoseLagMs;           // 10 s 視窗；正值＝落後、負值＝超前，只在頭部有移動時估
    std::vector<float> m_PoseLag1s;           // §VR-PREDICT：1 s 視窗，隨 CLIENT_TIMING 回報給 server
    // 延後評估：等軌跡延伸到該幀顯示時間之後 100 ms 才找對應時間點，才看得出「超前」
    struct PosePending {
        int64_t t = 0;      // 該幀 predictedDisplayTime
        float pos[3] = {};  // 算繪位置
    };
    static constexpr int kPosePendingLen = 32;
    PosePending m_PosePending[kPosePendingLen];
    int m_PosePendingHead = 0;   // 最舊的一筆
    int m_PosePendingCount = 0;
    uint64_t m_PoseErrLastSeq = 0;  // 上一次算誤差的影像（XrVideo::Current::seq）：同一張重複顯示不估落後
    void pcvrPoseErr(const float renderRot[4], const float renderPos[3], bool freshFrame);
    void pcvrPoseLagEval(const PosePending& e);
    // dev（--vr-synthetic-hmd）：上面的基準改用合成的頭部軌跡（見 setPcvrSyntheticPoseRef）。motion＜0＝沒設
    std::atomic<int> m_SynthRefMotion{-1};  // VrSyntheticMotion
    std::atomic<uint64_t> m_SynthRefStartNs{0};
    // 以下只在 frame thread 存取，和 m_Hmd 在同一個地方更新（pcvrAfterWaitFrame）：現在用的是不是合成基準、最近 locate
    // 的那一格有沒有算出來（那一格的顯示時刻換不準就沒有）、那一格顯示時刻的合成頭部位置與方向
    bool m_PoseRefSynth = false;
    bool m_PoseRefSynthOk = false;
    float m_PoseRefPos[3] = {};
    float m_PoseRefRot[4] = {0, 0, 0, 1};
    // PCVR 呈現：stale 淡出用的半透明黑 quad（head-locked）
    XrSwapchain m_FadeSwapchain = XR_NULL_HANDLE;
    uint32_t m_FadeImageCount = 0;
    VkImage* m_FadeImages = nullptr;
    bool m_FadeReady = false;
    bool m_LoggedProjection = false;
    uint64_t m_ProjFrames = 0;                // 10 s 視窗：送出 projection layer 的幀數（m_StatsMutex）
    uint64_t m_ProjNoMeta = 0;                // 影像有但沒有 pose meta 的幀
    int m_PcvrStale = 0;                      // 0 無影像、1 live、2 fade（>500 ms）、3 loading（>2000 ms）

    // M4a R3：LATCH（10 Hz）、CLIENT_TIMING（1 Hz）、MTP 統計。只在 frame thread 存取。
    struct PcvrTiming {
        uint64_t predictedDisplayClientNs = 0;  // 本幀預測顯示時間（client steady 時鐘）
        // §VR-TRACK-LOCK：相位搜尋／維持（只在 frame thread）
        int trkMode = 0;                 // 0 搜尋、1 維持
        int64_t trkPhaseNs = 0;
        int64_t trkLastGoodNs = 0;       // 搜尋時上一步的相位（還沒跳之前）
        uint32_t trkPrevMtpUs = 0;
        int trkSettle = 0;
        int trkWarm = 0;                 // 開場先等幾秒（host 的節拍還在收斂）
        int trkClean = 0;                // 維持時連續幾秒比鎖定時的水位高
        uint32_t trkLocks = 0;
        uint32_t trkBackoffs = 0;        // 維持中重新搜尋的次數
        double trkLateSum = 0.0;         // 10 s 視窗：每秒晚到比例的總和／秒數
        uint32_t trkLateN = 0;
        // §VR-TRACK-RELOCK：維持時連續幾秒有 15% 以上的幀用到前一筆樣本；10 s 視窗的比例總和（秒數同 trkLateN）
        int trkMixRun = 0;
        double trkPrevSum = 0.0;
        uint64_t lastLatchedSeq = 0;
        bool haveLatch = false;
        uint32_t lastFrameId = 0;
        uint32_t lastHostFrame = 0;  // §VR-LATCH-ONTIME：lastSlackUs 量的那張影像的 host 幀號（0＝拿不到）
        int32_t lastSlackUs = 0;
        uint64_t lastFbSeq = 0;  // §VR-BUFFER：上一次拿來算 LATCH slack 的那一張（最新發布的）
        uint64_t lastLatchSendNs = 0;
        uint64_t lastTimingSendNs = 0;
        uint64_t mtpWindowStartNs = 0;
        uint32_t presentedTotal = 0;
        uint32_t metaMissTotal = 0;
        uint32_t latchSent = 0;
        uint32_t timingSent = 0;
        uint32_t mtpNoSample = 0;
        // 2026-10-05：10 s 視窗的新影像／重複（latch 時沒有新影像）／跳過（兩次 latch 之間到了兩張以上，舊的沒顯示）
        uint32_t new10s = 0;
        uint32_t repeat10s = 0;
        uint32_t skip10s = 0;
        // 2026-10-05：xrEndFrame 時 runtime 會用的影像（最後 release 的）不是 projection 姿態所屬的那張（錯配一幀）
        uint32_t mismatch10s = 0;
        // §VR-LATCH-RELATCH：錯配時改用新影像的姿態成功的次數（10 s 視窗）；這一格原本挑的是不是重複上一張；
        // 這一格的 pcvrTimingOnLatch 之後 10 s 視窗有沒有印出並歸零過（有的話原本那一筆已經算在上一個視窗）
        uint32_t relatch10s = 0;
        // §VR-SYNTH（2026-10-10）：要顯示合成那一半、但 xrEndFrame 之前 render thread 又 release 了一張，改顯示上半的次數
        uint32_t synthGuard10s = 0;
        // §VR-SYNTH-RACE（2026-12-05）：補幀時這一格要顯示真的那一半、送出前卻換成了下一張影像，改用下一張的姿態的次數
        uint32_t synthRaceFix10s = 0;
        // §VR-SYNTH-RING（2026-12-06，量測）：補幀錯配時 peekSettled 等 150 µs 快照沒跟上（timeout）／跟上了卻是別的世代或
        // 沒有姿態的那張（unusable）——那一格 runtime 顯示新內容、姿態與注視點位置卻是舊的（MTP10 行尾的 guardStale）
        uint32_t guardTimeout10s = 0;
        uint32_t guardUnusable10s = 0;
        bool lastWasRepeat = false;
        bool windowRolled = false;
        // §VR-LATCH A/B：目前是哪一邊（true＝開）、這一邊已經跑了幾秒
        bool abOn = false;
        double abElapsedSec = 0.0;
        // [VIPLE-XR] 10s video 那一行的 10 s 視窗是 maybeLogStats 自己計時的：這個視窗裡「開」「關」兩邊各跑了幾格
        // （行尾的 ab= 照它標，見 maybeLogStats）
        uint32_t abVideoOnFrames = 0;
        uint32_t abVideoOffFrames = 0;
        // §VR-LATCH-WAIT：10 s 視窗——等了幾格、其中等到新影像的、等到逾時的
        uint32_t waited10s = 0;
        uint32_t waitSaved10s = 0;
        uint32_t waitTimeout10s = 0;
        // §VR-LATCH-WAIT 的 runtime 防護（見 pcvrWaitGuard）：等待暫停到這個時刻、下一次暫停多久（每次加倍，上限 480 s）、
        // predictAhead 的基準（bring-up 3 s 之後看過的最小值）、連續幾秒高過基準半個週期、最近 10 s 每秒的 XR 漏幀
        uint64_t waitOffUntilNs = 0;
        uint32_t waitCooldownSec = 60;
        int64_t waitPaBaseNs = 0;
        int waitPaHighRun = 0;
        uint32_t waitMissed[10] = {};
        uint32_t waitMissedIdx = 0;
        uint32_t waitMissedLast = 0;
        bool waitMissedInit = false;
        // §VR-LDIAG：每個顯示格的內容年齡（含重複那幾格）。目前這張影像第一次顯示時的 MTP（0＝沒量到）、之後重複了幾格
        uint32_t lastMtpUs = 0;
        uint32_t repRun = 0;
        bool lastAgePushed = false;      // 上一次 pcvrTimingOnLatch 有沒有記一筆年齡
        // §VR-REPAIR-RTT 的量測：目前這張影像已經連續重複了幾格（不看 lastMtpUs，沒量到 MTP 的影像也算）；10 s 視窗裡
        // 已經結束的那幾段的最大值、長度達到 3 格與 5 格的段數。一段在下一張新影像出現時才結算
        uint32_t repStreak = 0;
        uint32_t repRunMax10s = 0;
        uint32_t repRunGe3 = 0;
        uint32_t repRunGe5 = 0;
        // §VR-REPAIR-RTT：10 s 視窗——被補包機制拖晚的幀剛放行、所以沒有拿來更新 LATCH 樣本的新影像張數；這個視窗裡
        // 補包照過哪一套規則（bit0＝原本的、bit1＝跟著往返時間走的；每個顯示格看一次 LiGetVrRepairRules）
        uint32_t latchSkip10s = 0;
        uint32_t rrSeen10s = 0;
        std::vector<int32_t> slack1s;
        std::vector<uint32_t> render1s;
        std::vector<uint32_t> mtp1sUs;
        std::vector<uint32_t> mtp10sUs;
        // §VR-MTP-SPLIT（量測；[VIPLE-VR-MTP10] 行尾）：同一張新影像的五段延遲（µs），視窗和 mtp10sUs 相同
        std::vector<uint32_t> segS2dUs, segD2rUs, segR2gUs, segG2lUs, segL2pUs;
        // §VR-MTP-SPLIT：同一個視窗裡 XrVideo::current() 挑到最新（lag0）或較舊（lag1，含緩衝更深）的張數差
        uint32_t bufLag1Seen = 0, bufLag0Seen = 0;
    } m_PcvrTiming;
    // fbSeq／fbDrawnUs（§VR-BUFFER）：LATCH slack 照這一張算（開緩衝時＝最新發布的，不是顯示的那張）；0＝同 seq／lastDrawnUs
    // fbHostFrame（§VR-LATCH-ONTIME）：那一張的 host 幀號，0＝拿不到
    void pcvrTimingOnLatch(uint64_t seq, uint64_t lastDrawnUs, uint32_t renderUs, bool hasMeta,
                           uint32_t echoSampleId, uint64_t latchNs, uint32_t periodUs,
                           uint64_t fbSeq = 0, uint64_t fbDrawnUs = 0, bool feedRate = true, uint32_t hostGapCum = 0,
                           uint32_t fbHostFrame = 0, uint64_t decodedUs = 0);
    // §VR-LATCH-RELATCH：這一格改送另一張影像（參數是新的那一張）——把 pcvrTimingOnLatch 對原本那張記的帳改過來
    void pcvrTimingRelatch(uint64_t seq, uint64_t lastDrawnUs, uint32_t renderUs, bool hasMeta, uint32_t echoSampleId,
                           const float renderRot[4], const float renderPos[3], uint64_t nowNs, uint32_t periodUs,
                           uint64_t fbSeq = 0, uint64_t fbDrawnUs = 0, uint32_t hostGapCum = 0, uint32_t fbHostFrame = 0,
                           uint64_t decodedUs = 0);
    void pcvrTimingTick(uint64_t nowNs, uint64_t periodNs);
    // §VR-LATCH A/B：同場切換只有一個主人——換邊只發生在 pcvrTimingTick 的 10 s 區塊。受它控制的開關這一刻開不開：
    // 沒開切換（pcvrLatchAbSec＝0）恆為開，否則看現在是哪一邊。只在 frame thread 呼叫
    bool pcvrAbActive() const { return m_Options.pcvrLatchAbSec == 0 || m_PcvrTiming.abOn; }
    // §VR-LATCH A/B：把 pcvrAbActive() 推給別的執行緒的唯一出口（見 .cpp）
    void pcvrApplyAb();

    // §XR-OFF-TIME：拿下頭盔（presence／state）到影像路徑降速或停止送畫面的毫秒數；每場只記第一次。frame thread 存取
    xroff::Tracker m_OffTracker;
    // §VR-LDIAG（2026-10-08）：逐張的發布／latch 量測，只附加、不影響呈現。全部只在 frame thread 存取。
    struct LatchDiag {
        uint64_t drainedSeq = 0;           // 已經從 XrVideo 抄過的最後一筆發布紀錄
        int64_t lastPdt = 0;               // 上一格的 predictedDisplayTime（XrTime，ns）
        int64_t dispTick = 0;              // 顯示格序號（由相鄰兩格預測顯示時間的差累加）
        uint64_t secStartNs = 0;           // 1 s 視窗的起點
        xrlatch::Classifier cls;           // late／lateShift／gap／early／catchup
        uint32_t hist[64] = {};            // 10 s：發布到「第一個挑得到它的 latch」還有多久，250 µs 一格
        uint32_t phN[64] = {};             // 60 s：gpu-by-phase——到達相位（顯示格點之後，250 µs 一格）的張數
        uint64_t phSum[64] = {};           //       那一格的 render 時間總和（µs）
        uint32_t phMax[64] = {};           //       那一格的 render 時間最大值（µs）
        std::vector<uint32_t> render1s;    // 這一秒每張的 render 時間（到達→GPU 做完）
        uint32_t rtypUs = 0;               // 上一秒 render 時間的 p25（「沒被卡住」的典型值；0＝還沒有）
        std::vector<uint32_t> pubLag;      // 10 s：GPU 做完→發布
        std::vector<uint32_t> wake2latch;  // 10 s：xrWaitFrame 返回→挑影像
        std::vector<uint32_t> latchPhase;  // 10 s：挑影像的時刻在顯示格點之後多久
        std::vector<uint32_t> age10s;      // 10 s：每個顯示格的內容年齡（µs；重複的格＝第一次顯示的 MTP＋重複格數×週期）
        uint32_t held10s = 0;              // 10 s：render 時間比典型值多 1 ms 以上的張數（被 GPU 忙碌期卡住）
        uint32_t heldMiss10s = 0;          //       其中差不到 1.5 ms 就趕得上前一個 latch 的
        uint32_t windows = 0;              // 已經印過幾個 10 s 視窗（每 6 個印一次 gpu-by-phase）
        // pcvrTimingTick 的 10 s 區塊設：這一格送出（xrEndFrame）之後要印 [VIPLE-VR-LDIAG]；那個視窗的 A/B 是哪一邊
        bool logDue = false;
        bool logAb = false;
    } m_LatchDiag;
    void pcvrLatchDiag(bool latched, uint64_t seq, uint64_t latchNs, uint64_t wakeNs, XrTime predictedDisplayTime,
                       uint64_t periodNs);
    void pcvrLatchDiagLog();

    // §VR-XRLOOP（2026-10-11）：frame loop 每一格的時刻與延遲鏈（[VIPLE-VR-XRLOOP]），只量測、不影響呈現。
    // 全部只在 frame thread 存取；視窗和 [VIPLE-VR-LDIAG] 相同（pcvrLoopDiagLog 緊接在 pcvrLatchDiagLog 之後）。
    struct LoopDiag {
        std::vector<uint32_t> wakePhaseUs;  // 10 s：xrWaitFrame 返回的時刻落在顯示格點之後多久
        uint32_t phasePeriodUs = 0;         //       上面那些相位是對哪一個顯示週期取的（最近推進去的那一筆；0＝還沒有）
        std::vector<uint32_t> latchLeadUs;  // 10 s：挑影像（latch）到這一格的預測顯示時刻還有多久
        std::vector<uint32_t> endLeadUs;    // 10 s：xrEndFrame 返回到預測顯示時刻還有多久
        std::vector<uint32_t> spanUs;       // 10 s：xrWaitFrame 返回 → xrEndFrame 返回
        std::vector<uint32_t> endCallUs;    // 10 s：xrEndFrame 這個呼叫本身
        std::vector<uint32_t> aheadUs;      // 10 s：這一格的預測顯示時刻 − xrWaitFrame 返回當下（逐格，不是 EMA）
        std::vector<uint32_t> render10s;    // 10 s：每張新影像的 render 時間（CLIENT_TIMING 的 render 的 10 秒版）
        std::vector<int32_t> slack10s;      // 10 s：每張新影像的 slack（GPU 做完 → latch）
        std::vector<uint32_t> dec1s;        // 10 s：每秒的解碼時間中位數（VrDecodeTiming；那一秒沒有樣本就沒有）
        std::vector<uint32_t> tailUs;       // 10 s：上一格的 xrEndFrame 返回 → 這一格呼叫 xrWaitFrame（兩格之間 frame thread 花多久）
        std::vector<uint32_t> latch2endUs;  // 10 s：§PERF-1113（量測）挑影像 → 呼叫 xrEndFrame
        uint32_t beginCallMaxUs = 0;        // 10 s：xrBeginFrame 這個呼叫的最大值
        uint32_t waitShort = 0;             // 10 s：相鄰兩次 xrWaitFrame 返回的間隔不到半格的次數
        // §VR-LOGSPLIT（量測）：上一次印 10 s 行時，xrEndFrame 之後各組花了多久（µs）：ldiag＝pcvrLatchDiagLog、
        // loop＝pcvrLoopDiagLog、stats＝maybeLogStats 印的那一格。XRLOOP 行印的是「上一次」的值（印這一行時自己還沒量完）
        uint32_t logCostLdiagUs = 0, logCostLoopUs = 0, logCostStatsUs = 0;
        // §VR-LOGASYNC（量測）：logCostStatsUs 拆成 maybeLogStats 的四段——[VIPLE-XR] 10s（含 cpu 排序）、10s video
        // （XrVideo::takeStatsLine）、pcvr＋POSEERR、input（XR-INPUT／VR-INPUT）；同樣是上一次的值
        uint32_t statsByUs[4] = {0, 0, 0, 0};
        uint64_t lastWakeNs = 0;            // 上一格 xrWaitFrame 返回的時刻
        uint64_t loopNo = 0;                // frame loop 跑到第幾圈（每圈開頭加一，沒送出影像的圈也算）
        uint64_t lastEndNs = 0;             // 上一次記帳的那一格 xrEndFrame 返回的時刻（0＝還沒有），
        uint64_t lastEndLoop = 0;           //   與它是第幾圈：tail 只算緊鄰的兩圈
        int64_t frameAheadNs = 0;           // 這一格的 ahead（pcvrAfterWaitFrame 設）
        bool frameAheadExact = false;       //   是換算出來的，不是「約兩個週期」的估計值
        xrphase::RankScan rank;             // 印 10 s 行時算分位數用的（緩衝區留著重用）
        // 120 Hz、10 s 約 1200 筆。bringUp 先配好：slack10s／render10s 是在挑影像到 xrEndFrame 之間推進去的，
        // 那一段不可以配置記憶體
        void reserveWindow()
        {
            for (std::vector<uint32_t>* v : {&wakePhaseUs, &latchLeadUs, &endLeadUs, &spanUs, &endCallUs, &aheadUs, &render10s, &tailUs,
                                             &latch2endUs}) {
                v->reserve(2048);
            }
            slack10s.reserve(2048);
            dec1s.reserve(16);
            rank.prepare();
        }
    } m_LoopDiag;
    void pcvrLoopDiag(uint64_t wakeNs, uint64_t latchNs, uint64_t endCallNs, uint64_t endNs, uint64_t periodNs);
    void pcvrLoopDiagLog();
    // §VR-LATCH-WAIT：這個平台能不能用「等這一格的影像」。「延後＋等待 ≤ 6.0 ms」的上限靠 condition_variable 的逾時
    // 準時醒來才守得住；Windows 的逾時是毫秒級的（開發機實測，MSVC 的 STL：計時器刻度 1 ms 時超過截止時間 p50
    // 0.6～0.7 ms、p95 1.5～1.9 ms，系統預設的刻度下約 14 ms），等不到影像的那一格會超過 6 ms 很多，所以 Windows 上
    // 一律不等（等同沒開，bring-up 時印一行警告）。Linux（頭盔）的逾時走高解析度計時器（libstdc++ 用 CLOCK_MONOTONIC
    // 的 pthread_cond_clockwait），預期只超過數十微秒——這個數字還沒有在頭盔上量過，看 10 s 行的 timeout 與 predictAhead。
    static constexpr bool pcvrLatchWaitSupported()
    {
#if defined(Q_OS_WIN)
        return false;
#else
        return true;
#endif
    }
    // §VR-LATCH-WAIT：實際會等多久（µs）。設定值夾在「延後＋等待 ≤ 6.0 ms」之內；非 PCVR、補幀開著、這個平台
    // 不能用（見上）、或設了 §VR-LATCH-FLIGHT（pcvrLatchFlightUs > 0，不管它實際作不作用——兩種等待不疊加）時 0
    // §VR-LATCH-HZ：6.0 ms 與延後量都是 120 Hz 時的值，照穩定的顯示更新率換算（xrdisplayhz.h；120 Hz 與更低時不變）。
    // frame thread 以外（bring-up 的 log）呼叫時 m_DisplayHz 還沒有值，就是設定值
    uint32_t pcvrLatchWaitEffUs() const
    {
        if (!m_Options.pcvr || m_Options.pcvrSynth || m_Options.pcvrLatchWaitUs == 0 || m_Options.pcvrLatchFlightUs > 0) {
            return 0;
        }
        const float hz = m_DisplayHz.hz();
        const uint32_t waitUs =
            xrdisp::latchWaitRoomUs(m_Options.pcvrLatchWaitUs, xrdisp::latchScaledUs(m_Options.pcvrLatchDelayUs, hz), 6000u, hz);
        return pcvrLatchWaitSupported() ? waitUs : 0u;
    }
    void pcvrWaitGuard(uint64_t nowNs, uint64_t periodNs, uint32_t xrMissedTotal);

    // ── §VR-LATCH-FLIGHT（2026-10-11）：等在途的幀。判斷在 xrflight.h、防護在 xrguard.h（都是純邏輯、有自測）──
    // xrWaitFrame 返回之後最晚等到多久（µs）。依據是 2026-10-11 的量測（頭盔無人、全速 120 Hz、每個延後值一場
    // 110 秒）：把「延後挑影像」穩定設在 6.5 ms，runtime 那一側和 6.0 ms 分不出來（重投影扣掉開場各 3 次、漏幀 0），
    // frame thread 回到 xrWaitFrame 到下一次放行的餘裕 p5 1.02 ms、最小 0.44 ms；6.8 ms 最小只剩 0.07 ms；
    // 7.0 ms 一場 71 次重投影。量的是穩定延後；這裡是少數幾格偶爾晚到這個位置，那種間歇的樣式沒有直接量過
    // （照量到的經驗式——runtime 看的是最近 32 格的最大值——不會比穩定延後更糟），所以另有防護（FlightState::guard）。
    // 只量過 120 Hz：別的更新率一律不等（見 pcvrFlightWait）。要改大先重量
    static constexpr uint32_t kLatchSpanMaxUs = 6500;
    // 10 秒彙總視窗的長度：maybeLogStats、pcvrTimingTick 判斷「滿了沒」與 pcvrFlightWait 預測「這一格會不會印」共用這一個
    static constexpr uint64_t kStatsWindowNs = 10000000000ull;
    // 實際的上限（µs）：就是設定值；整場不作用時 0——非 PCVR、沒設、這個平台的定時等待太粗（同 §VR-LATCH-WAIT），
    // 或延後量已經貼到 kLatchSpanMaxUs（留不到 100 µs）。補幀開著時照樣作用
    uint32_t pcvrLatchFlightEffUs() const
    {
        if (!m_Options.pcvr || m_Options.pcvrLatchFlightUs == 0 || !pcvrLatchWaitSupported()) {
            return 0;
        }
        return m_Options.pcvrLatchDelayUs + 100u < kLatchSpanMaxUs ? m_Options.pcvrLatchFlightUs : 0u;
    }
    // 全部只在 frame thread 存取（bringUp 重設的時候 frame thread 還沒起跑）
    struct FlightState {
        // 正在顯示哪一張串流影像、已經顯示了幾格（空格閘門用）。開關關著、同場切換的另一邊也照記
        xrflight::Shown shown;
        // runtime 防護：規則同 pcvrWaitGuard，不設觸發次數的上限
        xrguard::RuntimeGuard guard;
        // 10 s 視窗（和 [VIPLE-VR-LDIAG] 10s 同一個）：等了幾格、各種沒等的原因、每次等了多久
        xrflight::Window win;
        // 最近一次判斷時讀到的 GPU 時間典型值（XrVideo::gpuTypUs；0＝還沒判斷過），只給 10 s 行印
        uint32_t gTypUs = 0;
        // 防護這一格觸發了：等這一格送出去（xrEndFrame 之後）才印那一行
        bool pauseLogDue = false;
        // 顯示不是 120 Hz 的連續格數；連續夠久就印一次說明（offRateLogUs＝要印的那一格看到的週期，印完歸零）
        uint32_t offRateRun = 0;
        uint32_t offRateLogUs = 0;
        bool offRateLogged = false;
        // 最近一次判斷時顯示是不是 120 Hz：不是的話這一格一定不等，10 秒行的 flight= 印 0.00
        bool rate120 = true;
        // 量測（2026-10-18）：逾時／太遠的那一格在途的那一張，等它發布之後記 missBy／farBy（見 xrflight::Pending）
        xrflight::Pending pending;
    } m_Flight;
    // frame thread，xrBeginFrame 之前、不持任何鎖：判斷這一格要不要等在途的那一張，要就等（見 .cpp）
    void pcvrFlightWait(uint64_t wakeNs, uint64_t periodNs, uint32_t capUs);
    // frame thread：去發布紀錄找 m_Flight.pending 的那一張，找到或放棄就記進 10 s 視窗（量測）
    void pcvrFlightResolvePending(uint64_t nowUs);
    // frame thread，這一格送出去之後：記這一格顯示了哪一張，印延後到這裡的 log
    void pcvrFlightAfterFrame(bool latched, uint64_t seq);
#ifdef Q_OS_ANDROID
    std::atomic<uint32_t> m_QuestHapticRx{0};
    // §VIPLE-QUEST-P3：Quest（Android）的邊界情況
    // 1) 收尾黑畫面：main thread 設 requested，frame thread 送完之後設 shown
    std::atomic<bool> m_ExitBlankRequested{false};
    std::atomic<bool> m_ExitBlankShown{false};
    bool m_QuestBlackShown = false;  // frame thread：目前送的是不是黑畫面（進入／離開只印一次）
    XrSwapchain m_QuestBlackSwapchain = XR_NULL_HANDLE;
    uint32_t m_QuestBlackImageCount = 0;
    VkImage* m_QuestBlackImages = nullptr;
    bool m_QuestBlackReady = false;
    // 2) 有沒有戴（XR_EXT_user_presence 事件）
    std::atomic<int> m_UserPresent{-1};
    // 3) 最近一次 xrLocateViews 的 viewStateFlags（frame thread 寫、10 s 行讀）
    std::atomic<uint64_t> m_LastViewFlags{0};
    std::atomic<uint64_t> m_LastSpaceFlags{0};
    // 4) 姿態被擋下／送出的次數（tracking thread 累計），以及 10 s 行上次印到的值
    std::atomic<uint32_t> m_QuestPoseRejected{0};
    std::atomic<uint32_t> m_QuestPoseAccepted{0};
    uint32_t m_QuestPoseRejectedLogged = 0;
    uint32_t m_QuestPoseAcceptedLogged = 0;
    // 5) subImage 內縮的第一次 log（一場一次）
    bool m_LoggedQuestInset = false;
#endif
};
