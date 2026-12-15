#include "streamingpreferences.h"
#include "frucbackendmigrate.h"  // §NO-DML
#include "utils.h"
#include "backend/sfenv.h"
#include "clioverride.h"

#include <QSettings>
#include <QFile>
#include <QTranslator>
#include <QCoreApplication>
#include <QLocale>
#include <QReadWriteLock>
#include <QAtomicInt>
#include <QtMath>

#include <QtDebug>

#define SER_STREAMSETTINGS "streamsettings"
#define SER_WIDTH "width"
#define SER_HEIGHT "height"
#define SER_FPS "fps"
#define SER_BITRATE "bitrate"
#define SER_AUTORES "autoresolution"
#define SER_AUTOFPS "autofps"
#define SER_UNLOCK_BITRATE "unlockbitrate"
#define SER_AUTOADJUSTBITRATE "autoadjustbitrate"
#define SER_ADAPTIVEBITRATE "adaptivebitrate"
#define SER_FULLSCREEN "fullscreen"
#define SER_VSYNC "vsync"
#define SER_GAMEOPTS "gameopts"
#define SER_HOSTAUDIO "hostaudio"
#define SER_MULTICONT "multicontroller"
#define SER_AUDIOCFG "audiocfg"
#define SER_VIDEOCFG "videocfg"
#define SER_HDR "hdr"
#define SER_YUV444 "yuv444"
#define SER_VIDEODEC "videodec"
#define SER_WINDOWMODE "windowmode"
#define SER_MDNS "mdns"
#define SER_AUTOWOL "autoWakeOnLan"
#define SER_FRAMEINTERP "frameInterpolation"
#define SER_FRUCBACKEND "frucBackend"
#define SER_RENDERERSEL "rendererSelection"
#define SER_LINUXVIDEOFRONTEND "linuxVideoFrontend"  // §F6
#define SER_FRUCQUALITY "frucQuality"
#define SER_UPSCALINGMODE "upscalingMode"  // §UPSCALE-2D
#define SER_VKFRUCNVOF  "vkfrucEnableNvOf"   // §B-NVOF UI 整合
#define SER_VKFRUCTRIPLE "vkfrucEnableTriple" // §B2 UI 整合
#define SER_VKFRUCPASSIVE "vkfrucPassiveMode" // §R2-γ 主動/被動補幀切換
#define SER_VKFRUCRIFEB  "vkfrucEnableNativeRife"   // §J.3.e.X Path β UI 整合
#define SER_VKFRUCRIFEDIM "vkfrucNativeRifeInferDim" // β infer dim (/128 aligned)
// §J.3.e.2.i.11 (v1.4.66) — auto-tier 偵測結果 cache。process 啟動時 vkfruc.cpp
// 透過 StreamingPreferences::get() 寫入這三個 field 並 save()，下一次啟動
// 讀 cache 跳過 benchmark（GPU name 沒變的話）。
#define SER_VKFRUC_DETECTED_TIER     "vkfrucDetectedTier"
#define SER_VKFRUC_DETECTED_GPU_NAME "vkfrucDetectedGpuName"
#define SER_VKFRUC_BENCHMARK_NS      "vkfrucBenchmarkNs"
#define SER_VKFRUC_RIFE_AUTO_TIER    "vkfrucRifeAutoTier"
#define SER_VKFRUC_EDGE_MV_THRESHOLD "vkfrucEdgeMvThreshold"  // §β.11.b
#define SER_DESIGNVARIANT "designVariant"
#define SER_APPSORTMODE "appSortMode"
#define SER_RELAYURL "relayUrl"
#define SER_RELAYPSK "relayPsk"
#define SER_FORCE_RELAY_STREAM "forceRelayStream"
#define SER_QUITAPPAFTER "quitAppAfter"
#define SER_ABSMOUSEMODE "mouseacceleration"
#define SER_ABSTOUCHMODE "abstouchmode"
#define SER_STARTWINDOWED "startwindowed"
#define SER_FRAMEPACING "framepacing"
#define SER_CONNWARNINGS "connwarnings"
#define SER_CONFWARNINGS "confwarnings"
#define SER_UIDISPLAYMODE "uidisplaymode"
#define SER_RICHPRESENCE "richpresence"
#define SER_UPDATEMODE "updatemode"
#define SER_GAMEPADMOUSE "gamepadmouse"
#define SER_DEFAULTVER "defaultver"
#define SER_PACKETSIZE "packetsize"
#define SER_DETECTNETBLOCKING "detectnetblocking"
#define SER_ENABLEMPQUIC "enablempquic"
#define SER_MPQUICSCHEDULER "mpquicscheduler"
#define SER_SHOWPERFOVERLAY "showperfoverlay"
#define SER_SWAPMOUSEBUTTONS "swapmousebuttons"
#define SER_MUTEONFOCUSLOSS "muteonfocusloss"
#define SER_BACKGROUNDGAMEPAD "backgroundgamepad"
#define SER_REVERSESCROLL "reversescroll"
#define SER_SWAPFACEBUTTONS "swapfacebuttons"
#define SER_CAPTURESYSKEYS "capturesyskeys"
#define SER_KEEPAWAKE "keepawake"
#define SER_SHOWADVANCEDSETTINGS "showadvancedsettings"
#define SER_VROVERSCANDEG "vroverscandeg"
#define SER_VRBUFFERFRAMES "vrbufferframes"
#define SER_VRBUFFERAUTO "vrbufferauto"
#define SER_VRLATCHDELAYMS "vrlatchdelayms"
#define SER_VRLATCHDELAYMIG "vrlatchdelaymig1029"
#define SER_VRHALFRATE "vrhalfrate"
#define SER_VRRATEAUTO "vrrateauto"
#define SER_VR10BIT "vr10bit"
#define SER_VRTRACKLOCK "vrtracklock"
#define SER_VRTRACKRELOCK "vrtrackrelock"
#define SER_VRLATCHRELATCH "vrlatchrelatch"
#define SER_VRLATCHABSEC "vrlatchabsec"
#define SER_VRLATCHWAITMS "vrlatchwaitms"
#define SER_VRLATCHFLIGHTMS "vrlatchflightms"
#define SER_VRREPAIRRTT "vrrepairrtt"
#define SER_VRREPAIRHOLDMS "vrrepairholdms"
#define SER_VRSYNTH "vrsynth"
#define SER_VRWHEEL "vrwheel"
#define SER_VRNETMODE "vrnetmode"
#define SER_VRDUALGPUMODE "vrdualgpumode"
#define SER_VRMIC "vrmic"
#define SER_VRNETRETEST "vrnetretest"
#define SER_VRWHEELRANGE "vrwheelrange"
#define SER_VRFOVEATION "vrfoveation"
#define SER_VRFOVEATILES "vrfoveatiles"
#define SER_VRDEFAULTSMIG2030 "vrdefaultsmig2030"
#define SER_VREYEWIDTH "vreyewidth"
#define SER_VREYEHEIGHT "vreyeheight"
#define SER_LANGUAGE "language"

// §FLAT-FRUC-SRV-AUTO（2026-12-02）：3＝補幀方式預設改「主機協力（內插）」。
// 舊版（<3）的 0 是當時的預設 Generic，無法區分「沒設過」與「手動選 Generic」，
// 因此只把值仍是舊預設 0 的設定遷移；手動選過 NVOF／NCNN／server 等其他方式的一律保留（DirectML 已移除，見 migrateFrucBackend）。
#define CURRENT_DEFAULT_VER 3

static StreamingPreferences* s_GlobalPrefs;

Q_GLOBAL_STATIC(QReadWriteLock, s_GlobalPrefsLock)

StreamingPreferences::StreamingPreferences(QQmlEngine *qmlEngine)
    : m_QmlEngine(qmlEngine)
{
    reload();
}

StreamingPreferences* StreamingPreferences::get(QQmlEngine *qmlEngine)
{
    {
        QReadLocker readGuard(s_GlobalPrefsLock);

        // If we have a preference object and it's associated with a QML engine or
        // if the caller didn't specify a QML engine, return the existing object.
        if (s_GlobalPrefs && (s_GlobalPrefs->m_QmlEngine || !qmlEngine)) {
            // The lifetime logic here relies on the QML engine also being a singleton.
            Q_ASSERT(!qmlEngine || s_GlobalPrefs->m_QmlEngine == qmlEngine);
            return s_GlobalPrefs;
        }
    }

    {
        QWriteLocker writeGuard(s_GlobalPrefsLock);

        // If we already have an preference object but the QML engine is now available,
        // associate the QML engine with the preferences.
        if (s_GlobalPrefs) {
            if (!s_GlobalPrefs->m_QmlEngine) {
                s_GlobalPrefs->m_QmlEngine = qmlEngine;
            }
            else {
                // We could reach this codepath if another thread raced with us
                // and created the object while we were outside the pref lock.
                Q_ASSERT(!qmlEngine || s_GlobalPrefs->m_QmlEngine == qmlEngine);
            }
        }
        else {
            s_GlobalPrefs = new StreamingPreferences(qmlEngine);
        }

        return s_GlobalPrefs;
    }
}

void StreamingPreferences::reload()
{
    QSettings settings;

    int defaultVer = settings.value(SER_DEFAULTVER, 0).toInt();

#ifdef Q_OS_DARWIN
    recommendedFullScreenMode = WindowMode::WM_FULLSCREEN_DESKTOP;
#else
    // Wayland doesn't support modesetting, so use fullscreen desktop mode
    // unless we have a slow GPU (which can take advantage of wp_viewporter
    // to reduce GPU load with lower resolution video streams).
    bool preferDesktopFullScreen = WMUtils::isRunningWayland();
#if defined(Q_OS_LINUX) && !defined(Q_PROCESSOR_X86)
    // §F6 — 非 x86 Linux 在 GPU 不慢時（msm / Adreno，例如 Steam Frame 跑在
    // gamescope 的 XWayland 下）也不推薦 WM_FULLSCREEN：nested compositor 下
    // 真全螢幕切 mode 沒有意義。過去非 x86 一律 isGpuSlow()=true，所以只有
    // msm 這類新判定為「不慢」的裝置會受影響；x86 與 Windows 不經過這段。
    preferDesktopFullScreen = true;
#endif
    if (preferDesktopFullScreen && !WMUtils::isGpuSlow()) {
        recommendedFullScreenMode = WindowMode::WM_FULLSCREEN_DESKTOP;
    }
    else {
        recommendedFullScreenMode = WindowMode::WM_FULLSCREEN;
    }
#endif

    width = settings.value(SER_WIDTH, 1280).toInt();
    height = settings.value(SER_HEIGHT, 720).toInt();
    fps = settings.value(SER_FPS, 60).toInt();
    // §REVIEW-1104：QSettings 若存有 <= 0 的 fps（如舊版 CLI 寫入或損毀設定），載入時退回預設值 60，避免後續串流與取餘數除以零
    if (fps <= 0) {
        fps = 60;
    }
    // §REVIEW-1111（第二輪）：解析度同理（損毀的設定、舊版寫入的 0 或負值）
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        width = 1280;
        height = 720;
    }
    // §H.4-AUTO：新安裝（從沒存過解析度／FPS）預設「自動（本機螢幕最佳）」；已存在的使用者設定
    // 一律保留原本的明確值，不會被改成自動。
    autoResolution = settings.value(SER_AUTORES, !settings.contains(SER_WIDTH)).toBool();
    autoFps = settings.value(SER_AUTOFPS, !settings.contains(SER_FPS)).toBool();
    enableYUV444 = settings.value(SER_YUV444, false).toBool();
    // VipleStream: read enableFrameInterpolation BEFORE bitrate, so
    // getDefaultBitrate() can factor it into the default (halved
    // host encode fps + small source-quality headroom). Upstream
    // read this after bitrate; moving it up is the minimum change
    // to let the default be FRUC-aware without restructuring load.
    enableFrameInterpolation = settings.value(SER_FRAMEINTERP, false).toBool();
    qInfo() << "[VIPLE-PREFS] reload: fps =" << fps
            << "enableFrameInterpolation =" << enableFrameInterpolation
            << "(raw registry: fps=" << settings.value(SER_FPS).toString()
            << "frameInterp=" << settings.value(SER_FRAMEINTERP).toString() << ")";
    bitrateKbps = settings.value(SER_BITRATE,
        getDefaultBitrate(width, height, fps, enableYUV444,
                          enableFrameInterpolation)).toInt();
    if (bitrateKbps <= 0) {  // §REVIEW-1111（第二輪）
        bitrateKbps = getDefaultBitrate(width, height, fps, enableYUV444, enableFrameInterpolation);
    }
    unlockBitrate = settings.value(SER_UNLOCK_BITRATE, false).toBool();
    autoAdjustBitrate = settings.value(SER_AUTOADJUSTBITRATE, true).toBool();
    adaptiveBitrate = settings.value(SER_ADAPTIVEBITRATE, true).toBool();
    enableVsync = settings.value(SER_VSYNC, true).toBool();
    gameOptimizations = settings.value(SER_GAMEOPTS, true).toBool();
    playAudioOnHost = settings.value(SER_HOSTAUDIO, false).toBool();
    multiController = settings.value(SER_MULTICONT, true).toBool();
    enableMdns = settings.value(SER_MDNS, true).toBool();
    autoWakeOnLan = settings.value(SER_AUTOWOL, false).toBool();
    // enableFrameInterpolation already read above (before bitrate)
    // so getDefaultBitrate can be FRUC-aware.
    // §FLAT-FRUC-SRV-AUTO：從來沒存過（新安裝）→ 主機協力（內插）。已經有值的人先照舊讀，
    // 下面再用 settings 版本把「舊版預設 Generic」遷移成新的預設；其他方式不動。
    frucBackend = static_cast<FrucBackend>(settings.value(SER_FRUCBACKEND, static_cast<int>(FB_SERVER_ASSIST)).toInt());
    // §J.3.e.2.i (v1.4.137) — 預設改 RS_AUTO，走 ffmpeg 標準 cascade
    // （Windows = D3D11VA 優先 → DXVA2 → Vulkan → SW），讓 ffmpeg 自己挑
    // 第一個能 init 的 hwaccel。等同 upstream Moonlight 行為，user 不用
    // 手動選 renderer 就拿到穩定 path.  歷史：v1.3.308 從 RS_VULKAN 退成
    // RS_D3D11；本次加 RS_AUTO 並改成預設。Vulkan 路徑（VkFruc native
    // VK_KHR_video_decode + SW upload）在 NV 596.36 driver 上有 ONLY-mode
    // NVDEC device-lost、AMD APU 上 video session memory bind 226MB 階段
    // driver crash、PARALLEL+SW 路徑單核 80+ ms/frame 的 perf 限制。
    // 舊 user 在 settings 已選 Vulkan/D3D11 的不被改動，仍依設定走。
    rendererSelection = static_cast<RendererSelection>(settings.value(SER_RENDERERSEL, static_cast<int>(RS_AUTO)).toInt());
    // §F6 — Linux 視訊 frontend，預設 AUTO。超出已知範圍（例如之後版本新增的
    // 值被舊版讀到）一律退回 AUTO。
    {
        int lvf = settings.value(SER_LINUXVIDEOFRONTEND, static_cast<int>(LVF_AUTO)).toInt();
        if (lvf < static_cast<int>(LVF_AUTO) || lvf > static_cast<int>(LVF_EGL)) {
            lvf = static_cast<int>(LVF_AUTO);
        }
        linuxVideoFrontend = static_cast<LinuxVideoFrontend>(lvf);
    }
    frucQuality = static_cast<FrucQuality>(settings.value(SER_FRUCQUALITY, static_cast<int>(FQ_BALANCED)).toInt());
    // §UPSCALE-2D — 超出已知範圍（舊版／損毀設定）一律退回預設「品質」。
    {
        int um = settings.value(SER_UPSCALINGMODE, static_cast<int>(US_QUALITY)).toInt();
        if (um < static_cast<int>(US_OFF) || um > static_cast<int>(US_QUALITY)) {
            um = static_cast<int>(US_QUALITY);
        }
        upscalingMode = static_cast<UpscalingMode>(um);
    }
    // §B-NVOF / §B2 — Vulkan-renderer-only 補幀進階開關.
    //   - NVOF (HW optical flow) 量化 testufo 三指標贏 software block-match
    //     (commit 71d1592, c82196e). §J.3.e.2.i.44 (v1.4.108) 預設改 ON
    //     (NV GPU 自動啟用, 非 NV 沒 VK_NV_optical_flow extension 自動 fall
    //     back block-match 不會 crash). 開 PROF log [VIPLE-VKFRUC-NVOF-PROF]
    //     觀測 dispatches / fails / chain_mean. 連 30 frame nvOFExecuteVk
    //     fail 自我 demote m_NvOfReady=false 整 session 走 block-match.
    //     依據: v1.4.107 4-hour PixArk session zero-drop + Pyramid 解耦修好
    //     block-match fallback 也夠輕 (cmpDur mean 4.29ms / 0% drop).
    //   - TRIPLE 60→180 infrastructure ship'd (commit bc88eba) 但只有 180Hz
    //     panel 用得上, 仍 opt-in.
    // env var (`VIPLE_VKFRUC_NV_OF` / `VIPLE_VKFRUC_TRIPLE`) 仍是 dev escape
    // hatch — v1.4.108 起 helper 改用 qEnvironmentVariableIsSet, =0 真的
    // 會 override prefs ON (之前 silently no-op).
    vkfrucEnableNvOf   = settings.value(SER_VKFRUCNVOF, true).toBool();
    vkfrucEnableTriple = settings.value(SER_VKFRUCTRIPLE, false).toBool();
    vkfrucPassiveMode  = settings.value(SER_VKFRUCPASSIVE, false).toBool();
    // §J.3.e.X Path β — opt-in default-OFF.  Beta feature.  Original
    // 30-60s VK_ERROR_DEVICE_LOST was overlay-resize use-after-free in
    // drainOverlayStash; fixed 2026-05-08 (β.6 vkDeviceWaitIdle before
    // destroying old VkImage on dim change).  Quality dramatically better
    // than block-match (5/5 score 0.95 ≈ perfect midpoint vs 0%).
    vkfrucEnableNativeRife    = settings.value(SER_VKFRUCRIFEB, false).toBool();
    // §J.3.e.X Path β H.3 (2026-05-10) — default lowered 256 → 128.  Empirical
    // measurement on RTX 3060 Laptop (representative mid-range mobile GPU):
    //   inferDim=256 → compute_gpu_total = 19.8ms > 16.7ms slot → fps drops
    //                  to 45 (target 120) + p99 28ms judder.  Net體感比關
    //                  RIFE 還差.
    //   inferDim=128 → chain ~10ms fits budget, fps 76 (still under target
    //                  but stable), quality 接近 ME (down ratio 15× too aggressive).
    // 256 仍可由 RTX 4070+ 使用者手動 opt-in.  Higher dims listed in
    // SettingsView.qml ComboBox.  See plan §J for full diagnosis chain.
    vkfrucNativeRifeInferDim  = settings.value(SER_VKFRUCRIFEDIM, 128).toInt();
    if (vkfrucNativeRifeInferDim < 128 || vkfrucNativeRifeInferDim > 1024 || (vkfrucNativeRifeInferDim % 128) != 0) {
        vkfrucNativeRifeInferDim = 128;  // §REVIEW-1111（第二輪）：只接受 128 的倍數
    }
    // §J.3.e.2.i.11 (v1.4.66) — auto-tier 偵測結果 cache 讀回。default
    // VGT_UNKNOWN 表示「尚未偵測」，vkfruc.cpp 啟動時若見此值就跑一次
    // heuristic + benchmark 再寫回 QSettings (via save())。
    vkfrucDetectedTier     = static_cast<VkfrucGpuTier>(
        settings.value(SER_VKFRUC_DETECTED_TIER, static_cast<int>(VGT_UNKNOWN)).toInt());
    vkfrucDetectedGpuName  = settings.value(SER_VKFRUC_DETECTED_GPU_NAME, QString()).toString();
    vkfrucBenchmarkNs      = settings.value(SER_VKFRUC_BENCHMARK_NS, qint64(0)).toLongLong();
    // §J.3.e.2.i.11 (v1.4.69) — auto-tier 啟用開關 default true.  新使用者
    // 跟升級者 default 都走 auto-tier；要手動 override 用 UI (v1.4.70) 關.
    vkfrucRifeAutoTier     = settings.value(SER_VKFRUC_RIFE_AUTO_TIER, true).toBool();
    vkfrucEdgeMvThreshold  = settings.value(SER_VKFRUC_EDGE_MV_THRESHOLD, 8.0f).toFloat();
    designVariant = static_cast<DesignVariant>(settings.value(SER_DESIGNVARIANT, static_cast<int>(DV_SAFE)).toInt());
    // VipleStream H Phase 2.2: default to ASM_RECENT so users see their
    // recently-played Steam games at the top — which is what they
    // usually want to stream. Manual apps.json entries are always
    // pinned ahead regardless of sort mode.
    appSortMode = static_cast<AppSortMode>(settings.value(SER_APPSORTMODE, static_cast<int>(ASM_RECENT)).toInt());
    relayUrl = settings.value(SER_RELAYURL, "").toString();
    relayPsk = settings.value(SER_RELAYPSK, "").toString();
    forceRelayStream = settings.value(SER_FORCE_RELAY_STREAM, false).toBool();
    quitAppAfter = settings.value(SER_QUITAPPAFTER, false).toBool();
    // §SF-ABSMOUSE（2026-09-29）：Steam Frame 的平面 app 在 SteamVR dashboard 裡以雷射操作，雷射給的是
    // 絕對位置；相對滑鼠只送位移量，host 游標會和雷射點漂開（使用者回報、實測絕對模式逐像素一致）。
    // 只改 Frame 上的預設值，使用者存過的設定照舊；Steam Deck 等其他 gamescope 環境不受影響。
    absoluteMouseMode = settings.value(SER_ABSMOUSEMODE, SfEnv::isSteamFrame()).toBool();
    absoluteTouchMode = settings.value(SER_ABSTOUCHMODE, true).toBool();
    framePacing = settings.value(SER_FRAMEPACING, false).toBool();
    connectionWarnings = settings.value(SER_CONNWARNINGS, true).toBool();
    configurationWarnings = settings.value(SER_CONFWARNINGS, true).toBool();
    richPresence = settings.value(SER_RICHPRESENCE, true).toBool();
    updateMode = qBound(0, settings.value(SER_UPDATEMODE, 2).toInt(), 2);
    gamepadMouse = settings.value(SER_GAMEPADMOUSE, true).toBool();
    detectNetworkBlocking = settings.value(SER_DETECTNETBLOCKING, true).toBool();
    enableMpQuic = settings.value(SER_ENABLEMPQUIC, false).toBool();
    mpQuicScheduler = settings.value(SER_MPQUICSCHEDULER, 0).toInt();
    showPerformanceOverlay = settings.value(SER_SHOWPERFOVERLAY, false).toBool();
    packetSize = settings.value(SER_PACKETSIZE, 0).toInt();
    swapMouseButtons = settings.value(SER_SWAPMOUSEBUTTONS, false).toBool();
    muteOnFocusLoss = settings.value(SER_MUTEONFOCUSLOSS, false).toBool();
    backgroundGamepad = settings.value(SER_BACKGROUNDGAMEPAD, false).toBool();
    reverseScrollDirection = settings.value(SER_REVERSESCROLL, false).toBool();
    swapFaceButtons = settings.value(SER_SWAPFACEBUTTONS, false).toBool();
    keepAwake = settings.value(SER_KEEPAWAKE, true).toBool();
    showAdvancedSettings = settings.value(SER_SHOWADVANCEDSETTINGS, false).toBool();
    vrOverscanDeg = qBound(0.0, settings.value(SER_VROVERSCANDEG, 3.0).toDouble(), 10.0);
    vrBufferFrames = qBound(0, settings.value(SER_VRBUFFERFRAMES, 1).toInt(), 2);
    vrBufferAuto = settings.value(SER_VRBUFFERAUTO, true).toBool();
    vrLatchDelayMs = qBound(0.0, settings.value(SER_VRLATCHDELAYMS, 3.0).toDouble(), 20.0);
    // 2026-10-29：預設從 0 改成 3 ms（頭盔實測：解碼→顯示 −3.1 ms，繪製時間與漏幀不變；6 ms 會撞上 GPU 忙碌的那段）。
    // save() 每次都寫入全部設定，舊版存著的 0 多半只是當時的預設值：只遷移一次，把存著的 0 改成 3；
    // 之後使用者在設定裡選「關」，就照存的值
    if (!settings.value(SER_VRLATCHDELAYMIG, false).toBool()) {
        if (settings.contains(SER_VRLATCHDELAYMS) && vrLatchDelayMs == 0.0) {
            vrLatchDelayMs = 3.0;
            settings.setValue(SER_VRLATCHDELAYMS, vrLatchDelayMs);
        }
        settings.setValue(SER_VRLATCHDELAYMIG, true);
    }
    vrHalfRate = settings.value(SER_VRHALFRATE, false).toBool();
    vrRateAuto = settings.value(SER_VRRATEAUTO, true).toBool();
    vr10Bit = settings.value(SER_VR10BIT, false).toBool();
    vrTrackLock = settings.value(SER_VRTRACKLOCK, true).toBool();
    vrTrackRelock = settings.value(SER_VRTRACKRELOCK, false).toBool();
    vrLatchRelatch = settings.value(SER_VRLATCHRELATCH, false).toBool();
    {
        // 0＝不切換；其他值要在 20～600 秒內（視窗是 10 s 一個，太短比不出東西），超出範圍當成 0
        const int ab = settings.value(SER_VRLATCHABSEC, 0).toInt();
        vrLatchAbSec = (ab >= 20 && ab <= 600) ? ab : 0;
    }
    vrLatchWaitMs = qBound(0.0, settings.value(SER_VRLATCHWAITMS, 0.0).toDouble(), 1.0);
    {
        // §VR-LATCH-FLIGHT：0～1.0 ms。超出範圍（或不是數字）當成 0＝關，不夾到上限——手動設錯值時寧可不作用
        const double flight = settings.value(SER_VRLATCHFLIGHTMS, 0.0).toDouble();
        vrLatchFlightMs = (flight >= 0.0 && flight <= 1.0) ? flight : 0.0;
    }
    vrRepairRtt = settings.value(SER_VRREPAIRRTT, true).toBool();
    {
        // 0＝自動；其他值要在 8～100 ms 內，超出範圍當成 0
        const int hold = settings.value(SER_VRREPAIRHOLDMS, 0).toInt();
        vrRepairHoldMs = (hold >= 8 && hold <= 100) ? hold : 0;
    }
    vrSynth = settings.value(SER_VRSYNTH, false).toBool();
    vrWheel = settings.value(SER_VRWHEEL, false).toBool();
    vrNetMode = qBound(0, settings.value(SER_VRNETMODE, 0).toInt(), 2);
    vrDualGpuMode = qBound(0, settings.value(SER_VRDUALGPUMODE, 0).toInt(), 2);
    vrMic = settings.value(SER_VRMIC, true).toBool();
    vrNetRetest = settings.value(SER_VRNETRETEST, false).toBool();
    vrWheelRange = qBound(90, settings.value(SER_VRWHEELRANGE, 180).toInt(), 900);
    vrFoveation = qBound(100, settings.value(SER_VRFOVEATION, 200).toInt(), 250);
    vrFoveaTiles = qBound(1, settings.value(SER_VRFOVEATILES, 1).toInt(), 3);  // §VR-FOVEA-TILES：1 小、2 中、3 大
    // 每眼解析度（2026-10-07 起寫入設定，GUI 啟動的 VR 也吃得到）。範圍同 --vr-eye；超出範圍就用預設
    {
        const int w = settings.value(SER_VREYEWIDTH, 1440).toInt();
        const int h = settings.value(SER_VREYEHEIGHT, 1440).toInt();
        const bool ok = w >= 640 && w <= 4096 && h >= 640 && h <= 4096 && (w % 2) == 0 && (h % 2) == 0;
        vrEyeWidth = ok ? w : 1440;
        vrEyeHeight = ok ? h : 1440;
    }
    // 2026-10-31（2.0.30）：VR 預設改成頭盔上實際驗過的值——每眼 1440（>1720 會卡頓破圖、原因未定）、注視點 200%
    // （眼動注視點要 >100 才會協商）、追蹤樣本鎖相、FOV 四邊各放大 3°。save() 每次都寫入全部設定，舊版存著的多半只是
    // 當時的預設值：只遷移一次，存的值還等於舊預設才改；之後使用者自己改的就照存的值（同 SER_VRLATCHDELAYMIG）
    if (!settings.value(SER_VRDEFAULTSMIG2030, false).toBool()) {
        if (settings.contains(SER_VREYEWIDTH) && vrEyeWidth == 2160 && vrEyeHeight == 2160) {
            vrEyeWidth = vrEyeHeight = 1440;
            settings.setValue(SER_VREYEWIDTH, vrEyeWidth);
            settings.setValue(SER_VREYEHEIGHT, vrEyeHeight);
        }
        if (settings.contains(SER_VRFOVEATION) && vrFoveation == 100) {
            vrFoveation = 200;
            settings.setValue(SER_VRFOVEATION, vrFoveation);
        }
        if (settings.contains(SER_VRTRACKLOCK) && !vrTrackLock) {
            vrTrackLock = true;
            settings.setValue(SER_VRTRACKLOCK, vrTrackLock);
        }
        if (settings.contains(SER_VROVERSCANDEG) && vrOverscanDeg == 0.0) {
            vrOverscanDeg = 3.0;
            settings.setValue(SER_VROVERSCANDEG, vrOverscanDeg);
        }
        settings.setValue(SER_VRDEFAULTSMIG2030, true);
    }
    enableHdr = settings.value(SER_HDR, false).toBool();
    captureSysKeysMode = static_cast<CaptureSysKeysMode>(settings.value(SER_CAPTURESYSKEYS,
                                                         static_cast<int>(CaptureSysKeysMode::CSK_OFF)).toInt());
    audioConfig = static_cast<AudioConfig>(settings.value(SER_AUDIOCFG,
                                                  static_cast<int>(AudioConfig::AC_STEREO)).toInt());
    // §REVIEW-1111：設定檔裡清單外的值會讓整場串流在 RTSP 交握失敗
    if (audioConfig != AudioConfig::AC_STEREO && audioConfig != AudioConfig::AC_51_SURROUND && audioConfig != AudioConfig::AC_71_SURROUND) {
        audioConfig = AudioConfig::AC_STEREO;
    }
    videoCodecConfig = static_cast<VideoCodecConfig>(settings.value(SER_VIDEOCFG,
                                                  static_cast<int>(VideoCodecConfig::VCC_AUTO)).toInt());
    videoDecoderSelection = static_cast<VideoDecoderSelection>(settings.value(SER_VIDEODEC,
                                                  static_cast<int>(VideoDecoderSelection::VDS_AUTO)).toInt());
    windowMode = static_cast<WindowMode>(settings.value(SER_WINDOWMODE,
                                                        // Try to load from the old preference value too
                                                        static_cast<int>(settings.value(SER_FULLSCREEN, true).toBool() ?
                                                                             recommendedFullScreenMode : WindowMode::WM_WINDOWED)).toInt());
    uiDisplayMode = static_cast<UIDisplayMode>(settings.value(SER_UIDISPLAYMODE,
                                               static_cast<int>(settings.value(SER_STARTWINDOWED, true).toBool() ? UIDisplayMode::UI_WINDOWED
                                                                                                                 : UIDisplayMode::UI_MAXIMIZED)).toInt());
    language = static_cast<Language>(settings.value(SER_LANGUAGE,
                                                    static_cast<int>(Language::LANG_AUTO)).toInt());


    // Perform default settings updates as required based on last default version
    if (defaultVer < 1) {
#ifdef Q_OS_DARWIN
        // Update window mode setting on macOS from full-screen (old default) to borderless windowed (new default)
        if (windowMode == WindowMode::WM_FULLSCREEN) {
            windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
        }
#endif
    }
    if (defaultVer < 2) {
        if (windowMode == WindowMode::WM_FULLSCREEN && WMUtils::isRunningWayland()) {
            windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
        }
    }
    if (defaultVer < 3) {
        // §FLAT-FRUC-SRV-AUTO：2.0.383 起補幀方式預設改「主機協力（內插）」。舊版把 Generic（0）
        // 當預設寫進設定，所以值還是 0 的一律視為沒選過、遷移；1～5 是使用者選過的方式，保留。
        if (frucBackend == FB_GENERIC) {
            frucBackend = FB_SERVER_ASSIST;
        }
    }

    // §NO-DML（2026-12-14）：DirectML 補幀已移除。不掛在 defaultVer 底下、每次都檢查：舊版降級再升級、
    // 或手動改設定檔都可能再寫回 2。轉換後的值在下次 save() 寫回設定。
    frucBackend = migrateFrucBackend(static_cast<int>(frucBackend), rendererSelection, true);

    // Fixup VCC value to the new settings format with codec and HDR separate
    if (videoCodecConfig == VCC_FORCE_HEVC_HDR_DEPRECATED) {
        videoCodecConfig = VCC_AUTO;
        enableHdr = true;
    }
}

// §NO-DML：轉換規則在 frucbackendmigrate.h（純邏輯、有單元測試）；這裡確認常數跟 enum 對得上。
static_assert(FrucBackendMigrate::kGeneric == StreamingPreferences::FB_GENERIC, "frucBackend 0");
static_assert(FrucBackendMigrate::kNvidiaOf == StreamingPreferences::FB_NVIDIA_OF, "frucBackend 1");
static_assert(FrucBackendMigrate::kNcnn == StreamingPreferences::FB_NCNN, "frucBackend 3");
static_assert(FrucBackendMigrate::kServerAssist == StreamingPreferences::FB_SERVER_ASSIST, "frucBackend 4");
static_assert(FrucBackendMigrate::kServerAssistLl == StreamingPreferences::FB_SERVER_ASSIST_LL, "frucBackend 5");

StreamingPreferences::FrucBackend StreamingPreferences::migrateFrucBackend(int stored, RendererSelection renderer, bool logChange)
{
    const int migrated = FrucBackendMigrate::migrate(stored, renderer == RS_VULKAN);
    if (logChange && migrated != stored) {
        qInfo().nospace() << "[VIPLE-FRUC-MIGRATE] frucBackend=" << stored
                          << (stored == FrucBackendMigrate::kRemovedDirectMl ? " (DirectML, removed)" : " (unknown)")
                          << " -> " << migrated
                          << (migrated == FB_GENERIC ? " (Generic; Vulkan renderer)" : " (server-assisted)");
    }
    return static_cast<FrucBackend>(migrated);
}

bool StreamingPreferences::shouldPreferVulkanVideoFrontend() const
{
#if defined(Q_OS_LINUX) && defined(HAVE_LIBPLACEBO_VULKAN)
    bool prefer;
    const char* reason;

    switch (linuxVideoFrontend) {
    case LVF_VULKAN:
        prefer = true;
        reason = "user";
        break;
    case LVF_EGL:
        prefer = false;
        reason = "user";
        break;
    case LVF_AUTO:
    default:
#if defined(Q_PROCESSOR_ARM_64)
        // §F6 — aarch64（Steam Frame 等）一律優先 PlVk，不必探測 EGL
        prefer = true;
        reason = "aarch64";
#else
        // §F6 — 其他架構只有在 EGL 是 Zink 時才優先 PlVk；x86_64 非 Zink
        // 維持舊有順序（行為不變）
        prefer = WMUtils::isEglZink();
        reason = prefer ? "zink" : "default";
#endif
        break;
    }

    // 同一組（設定值, 結果）只記一次；使用者在 UI 改設定後會再記一次
    static QAtomicInt s_LastLogged(-1);
    const int code = static_cast<int>(linuxVideoFrontend) * 2 + (prefer ? 1 : 0);
    if (s_LastLogged.fetchAndStoreRelaxed(code) != code) {
        static const char* const k_PrefNames[] = { "auto", "vulkan", "egl" };
        const int prefIndex = static_cast<int>(linuxVideoFrontend);
        qInfo().nospace() << "[VIPLE-LNXFE] linuxVideoFrontend="
                          << ((prefIndex >= 0 && prefIndex <= 2) ? k_PrefNames[prefIndex] : "?")
                          << " -> frontend=" << (prefer ? "PlVk-first" : "legacy-order")
                          << " (reason=" << reason
                          << " isGpuSlow=" << (WMUtils::isGpuSlow() ? 1 : 0) << ")";
    }

    return prefer;
#else
    return false;
#endif
}

bool StreamingPreferences::retranslate()
{
    static QTranslator* translator = nullptr;

#if QT_VERSION < QT_VERSION_CHECK(5, 10, 0)
    if (m_QmlEngine != nullptr) {
        // Dynamic retranslation is not supported until Qt 5.10
        return false;
    }
#endif

    QTranslator* newTranslator = new QTranslator();
    QString languageSuffix = getSuffixFromLanguage(language);

    // Remove the old translator, even if we can't load a new one.
    // Otherwise we'll be stuck with the old translated values instead
    // of defaulting to English.
    if (translator != nullptr) {
        QCoreApplication::removeTranslator(translator);
        delete translator;
        translator = nullptr;
    }

    if (newTranslator->load(QString(":/languages/qml_") + languageSuffix)) {
        qInfo() << "Successfully loaded translation for" << languageSuffix;

        translator = newTranslator;
        QCoreApplication::installTranslator(translator);
    }
    else {
        qInfo() << "No translation available for" << languageSuffix;
        delete newTranslator;
    }

    if (m_QmlEngine != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // This is a dynamic retranslation from the settings page.
        // We have to kick the QML engine into reloading our text.
        m_QmlEngine->retranslate();
#else
        // Unreachable below Qt 5.10 due to the check above
        Q_ASSERT(false);
#endif
    }
    else {
        // This is a translation from a non-QML context, which means
        // it is probably app startup. There's nothing to refresh.
    }

    return true;
}

QString StreamingPreferences::getSuffixFromLanguage(StreamingPreferences::Language lang)
{
    switch (lang)
    {
    case LANG_DE:
        return "de";
    case LANG_EN:
        return "en";
    case LANG_FR:
        return "fr";
    case LANG_ZH_CN:
        return "zh_CN";
    case LANG_NB_NO:
        return "nb_NO";
    case LANG_RU:
        return "ru";
    case LANG_ES:
        return "es";
    case LANG_JA:
        return "ja";
    case LANG_VI:
        return "vi";
    case LANG_TH:
        return "th";
    case LANG_KO:
        return "ko";
    case LANG_HU:
        return "hu";
    case LANG_NL:
        return "nl";
    case LANG_SV:
        return "sv";
    case LANG_TR:
        return "tr";
    case LANG_UK:
        return "uk";
    case LANG_ZH_TW:
        return "zh_TW";
    case LANG_PT:
        return "pt";
    case LANG_PT_BR:
        return "pt_BR";
    case LANG_EL:
        return "el";
    case LANG_IT:
        return "it";
    case LANG_HI:
        return "hi";
    case LANG_PL:
        return "pl";
    case LANG_CS:
        return "cs";
    case LANG_HE:
        return "he";
    case LANG_CKB:
        return "ckb";
    case LANG_LT:
        return "lt";
    case LANG_ET:
        return "et";
    case LANG_BG:
        return "bg";
    case LANG_EO:
        return "eo";
    case LANG_TA:
        return "ta";
    case LANG_AUTO:
    default:
        return QLocale::system().name();
    }
}

QVariantMap StreamingPreferences::settingsMap() const
{
    QVariantMap kv;

    // §RES-BITRATE：CLI 這次帶的解析度／fps／碼率不是使用者的設定，存回套用 CLI 之前的值
    kv.insert(SER_WIDTH, cliPersist.resolution ? cliPersist.width : width);
    kv.insert(SER_HEIGHT, cliPersist.resolution ? cliPersist.height : height);
    kv.insert(SER_FPS, cliPersist.fps ? cliPersist.fpsValue : fps);
    kv.insert(SER_AUTORES, autoResolution);
    kv.insert(SER_AUTOFPS, autoFps);
    kv.insert(SER_BITRATE, cliPersist.bitrate ? cliPersist.bitrateKbps : bitrateKbps);
    kv.insert(SER_UNLOCK_BITRATE, unlockBitrate);
    kv.insert(SER_AUTOADJUSTBITRATE, autoAdjustBitrate);
    kv.insert(SER_ADAPTIVEBITRATE, adaptiveBitrate);
    kv.insert(SER_VSYNC, enableVsync);
    kv.insert(SER_GAMEOPTS, gameOptimizations);
    kv.insert(SER_HOSTAUDIO, playAudioOnHost);
    kv.insert(SER_MULTICONT, multiController);
    kv.insert(SER_MDNS, enableMdns);
    kv.insert(SER_AUTOWOL, autoWakeOnLan);
    kv.insert(SER_FRAMEINTERP, enableFrameInterpolation);
    kv.insert(SER_FRUCBACKEND, static_cast<int>(frucBackend));
    kv.insert(SER_RENDERERSEL, static_cast<int>(rendererSelection));
    kv.insert(SER_LINUXVIDEOFRONTEND, static_cast<int>(linuxVideoFrontend));
    kv.insert(SER_FRUCQUALITY, static_cast<int>(frucQuality));
    kv.insert(SER_UPSCALINGMODE, static_cast<int>(upscalingMode));
    kv.insert(SER_VKFRUCNVOF, vkfrucEnableNvOf);
    kv.insert(SER_VKFRUCTRIPLE, vkfrucEnableTriple);
    kv.insert(SER_VKFRUCPASSIVE, vkfrucPassiveMode);
    kv.insert(SER_VKFRUCRIFEB, vkfrucEnableNativeRife);
    kv.insert(SER_VKFRUCRIFEDIM, vkfrucNativeRifeInferDim);
    // §J.3.e.2.i.11 (v1.4.66) — auto-tier 偵測結果 cache 寫入。
    kv.insert(SER_VKFRUC_DETECTED_TIER, static_cast<int>(vkfrucDetectedTier));
    kv.insert(SER_VKFRUC_DETECTED_GPU_NAME, vkfrucDetectedGpuName);
    kv.insert(SER_VKFRUC_BENCHMARK_NS, vkfrucBenchmarkNs);
    kv.insert(SER_VKFRUC_RIFE_AUTO_TIER, vkfrucRifeAutoTier);
    kv.insert(SER_VKFRUC_EDGE_MV_THRESHOLD, vkfrucEdgeMvThreshold);
    kv.insert(SER_DESIGNVARIANT, static_cast<int>(designVariant));
    kv.insert(SER_APPSORTMODE, static_cast<int>(appSortMode));
    kv.insert(SER_RELAYURL, relayUrl);
    kv.insert(SER_RELAYPSK, relayPsk);
    kv.insert(SER_FORCE_RELAY_STREAM, forceRelayStream);
    kv.insert(SER_QUITAPPAFTER, quitAppAfter);
    kv.insert(SER_ABSMOUSEMODE, absoluteMouseMode);
    kv.insert(SER_ABSTOUCHMODE, absoluteTouchMode);
    kv.insert(SER_FRAMEPACING, framePacing);
    kv.insert(SER_CONNWARNINGS, connectionWarnings);
    kv.insert(SER_CONFWARNINGS, configurationWarnings);
    kv.insert(SER_RICHPRESENCE, richPresence);
    kv.insert(SER_UPDATEMODE, updateMode);
    kv.insert(SER_GAMEPADMOUSE, gamepadMouse);
    kv.insert(SER_PACKETSIZE, packetSize);
    kv.insert(SER_DETECTNETBLOCKING, detectNetworkBlocking);
    kv.insert(SER_ENABLEMPQUIC, enableMpQuic);
    kv.insert(SER_MPQUICSCHEDULER, mpQuicScheduler);
    kv.insert(SER_SHOWPERFOVERLAY, showPerformanceOverlay);
    kv.insert(SER_AUDIOCFG, static_cast<int>(audioConfig));
    kv.insert(SER_HDR, enableHdr);
    kv.insert(SER_YUV444, enableYUV444);
    kv.insert(SER_VIDEOCFG, static_cast<int>(videoCodecConfig));
    kv.insert(SER_VIDEODEC, static_cast<int>(videoDecoderSelection));
    kv.insert(SER_WINDOWMODE, static_cast<int>(windowMode));
    kv.insert(SER_UIDISPLAYMODE, static_cast<int>(uiDisplayMode));
    kv.insert(SER_LANGUAGE, static_cast<int>(language));
    kv.insert(SER_DEFAULTVER, CURRENT_DEFAULT_VER);
    kv.insert(SER_SWAPMOUSEBUTTONS, swapMouseButtons);
    kv.insert(SER_MUTEONFOCUSLOSS, muteOnFocusLoss);
    kv.insert(SER_BACKGROUNDGAMEPAD, backgroundGamepad);
    kv.insert(SER_REVERSESCROLL, reverseScrollDirection);
    kv.insert(SER_SWAPFACEBUTTONS, swapFaceButtons);
    kv.insert(SER_CAPTURESYSKEYS, captureSysKeysMode);
    kv.insert(SER_KEEPAWAKE, keepAwake);
    kv.insert(SER_SHOWADVANCEDSETTINGS, showAdvancedSettings);
    kv.insert(SER_VROVERSCANDEG, vrOverscanDeg);
    kv.insert(SER_VRBUFFERFRAMES, vrBufferFrames);
    kv.insert(SER_VRBUFFERAUTO, vrBufferAuto);
    kv.insert(SER_VRLATCHDELAYMS, vrLatchDelayMs);
    kv.insert(SER_VRHALFRATE, vrHalfRate);
    kv.insert(SER_VRRATEAUTO, vrRateAuto);
    kv.insert(SER_VR10BIT, vr10Bit);
    kv.insert(SER_VRTRACKLOCK, vrTrackLock);
    kv.insert(SER_VRTRACKRELOCK, vrTrackRelock);
    kv.insert(SER_VRLATCHRELATCH, vrLatchRelatch);
    kv.insert(SER_VRLATCHABSEC, vrLatchAbSec);
    kv.insert(SER_VRLATCHWAITMS, vrLatchWaitMs);
    kv.insert(SER_VRLATCHFLIGHTMS, vrLatchFlightMs);
    kv.insert(SER_VRREPAIRRTT, vrRepairRtt);
    kv.insert(SER_VRREPAIRHOLDMS, vrRepairHoldMs);
    kv.insert(SER_VRSYNTH, vrSynth);
    kv.insert(SER_VRWHEEL, vrWheel);
    kv.insert(SER_VRNETMODE, vrNetMode);
    kv.insert(SER_VRDUALGPUMODE, vrDualGpuMode);
    kv.insert(SER_VRMIC, vrMic);
    kv.insert(SER_VRNETRETEST, vrNetRetest);
    kv.insert(SER_VRWHEELRANGE, vrWheelRange);
    kv.insert(SER_VRFOVEATION, vrFoveation);
    kv.insert(SER_VRFOVEATILES, vrFoveaTiles);
    kv.insert(SER_VREYEWIDTH, vrEyeWidth);
    kv.insert(SER_VREYEHEIGHT, vrEyeHeight);
    return kv;
}

void StreamingPreferences::beginCliOverrides()
{
    // 套用過既有 pin 的那一份＝save() 這時會寫出去的值（同一個行程解析第二次時，比的仍是設定檔裡的值）
    m_CliBase = settingsMap();
    clioverride::applyPins(m_CliBase, m_CliPins);
}

void StreamingPreferences::endCliOverrides()
{
    clioverride::recordPins(m_CliBase, settingsMap(), m_CliPins);
    m_CliBase.clear();
    if (!m_CliPins.isEmpty()) {
        qInfo() << "[VIPLE-PREFS] command-line overrides for this session only (not saved):" << m_CliPins.keys();
    }
}

void StreamingPreferences::save()
{
    QSettings settings;

    // §CLI-NOPERSIST：命令列帶的值只用在這一場，寫回套用前的值（串流中另外改掉的照現值存）
    QVariantMap kv = settingsMap();
    const int pinned = clioverride::applyPins(kv, m_CliPins);
    for (auto it = kv.cbegin(); it != kv.cend(); ++it) {
        settings.setValue(it.key(), it.value());
    }
    qInfo() << "[VIPLE-PREFS] save: enableFrameInterpolation ="
            << enableFrameInterpolation;
    if (pinned > 0) {
        qInfo() << "[VIPLE-PREFS] save: kept" << pinned << "setting(s) at their values from before the command line";
    }

    // §K.15: force immediate write to registry / plist / INI.
    // Without sync(), QSettings delays the flush and a crash or
    // kill during streaming loses the user's changes (e.g. FRUC
    // toggle reverts to the pre-session value on next launch).
    settings.sync();
#ifndef Q_OS_WIN
    // §REVIEW-1127 qt_ui #12：relay PSK 以明文存在這個檔案（私鑰也在，見 IdentityManager），只讓自己讀寫
    {
        const QString settingsPath = settings.fileName();
        const QFileDevice::Permissions want = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
        if (!settingsPath.isEmpty() && QFile::exists(settingsPath) && QFile::permissions(settingsPath) != want) {
            QFile::setPermissions(settingsPath, want);
        }
    }
#endif
    qInfo() << "[VIPLE-PREFS] save: sync complete, fps =" << fps
            << "enableFrameInterpolation =" << enableFrameInterpolation;
}

int StreamingPreferences::getPyroWaveRecommendedBitrate(int width, int height, int fps)
{
    const double pixRate = static_cast<double>(qMax(width, 1)) * qMax(height, 1) * qMax(fps, 1);
    const double kbps = 250000.0 * pixRate / (3456.0 * 1728.0 * 90.0);
    const int rounded = static_cast<int>((kbps + 2500.0) / 5000.0) * 5000;
    return qBound(20000, rounded, 350000);
}

bool StreamingPreferences::bitrateLooksDefault() const
{
    // §RES-BITRATE（C06／C07）：只比這一組，不要加候選（見標頭說明）
    return bitrateKbps == getDefaultBitrate(width, height, fps, enableYUV444, enableFrameInterpolation);
}

int StreamingPreferences::getDefaultBitrate(int width, int height, int fps, bool yuv444, bool fruc)
{
    // v1.4.151 §R2-α-2: 還原 v1.4.145 半切邏輯 (R1-2 revert).
    // FRUC dual present 時 server 只推一半 fps real, bitrate 也對應半切.
    // R1-2 不砍半的版本造成 default bitrate 高估, 浪費頻寬 + 加重 client decode 壓力.
    int effectiveFps = fps;
    bool passiveFullFps = false;  // §REVIEW-1104（使用者決策 B）：被動補幀 host 送全幀，不加 FRUC headroom
    if (fruc) {
        // §REVIEW-1104：預設位元率跟 host fps 對齊（Vulkan 被動＝全 fps、Vulkan triple 才 /3、其餘 FRUC 含 fps>180 都 /2）；建構中 s_GlobalPrefs 還沒設，改讀 QSettings
        bool vulkan = false;
        bool passivePref = false;
        bool triplePref = false;
        StreamingPreferences* prefs = s_GlobalPrefs;
        FrucBackend backend = FB_SERVER_ASSIST;
        if (prefs != nullptr) {
            vulkan = prefs->rendererSelection == RS_VULKAN;
            passivePref = prefs->vkfrucPassiveMode;
            triplePref = prefs->vkfrucEnableTriple;
            backend = prefs->frucBackend;
        }
        else {
            QSettings settings;
            vulkan = static_cast<RendererSelection>(settings.value(SER_RENDERERSEL, static_cast<int>(RS_AUTO)).toInt()) == RS_VULKAN;
            passivePref = settings.value(SER_VKFRUCPASSIVE, false).toBool();
            triplePref = settings.value(SER_VKFRUCTRIPLE, false).toBool();
            // §NO-DML：建構中的後備路徑也要套同一個轉換（不記 log，reload() 會記）
            backend = migrateFrucBackend(settings.value(SER_FRUCBACKEND, static_cast<int>(FB_SERVER_ASSIST)).toInt(),
                                         static_cast<RendererSelection>(settings.value(SER_RENDERERSEL, static_cast<int>(RS_AUTO)).toInt()),
                                         false);
        }
        // §REVIEW-1213（批次 E 實機驗證時發現）：session.cpp 選「server 協力」時固定走 2x 主動、不吃 Vulkan 被動／3x 設定
        // （isVulkan 排除 isSrvAssist）；這裡原本沒排除，Vulkan＋3x＋協力時 host 送 fps/2、預設碼率卻照 fps/3 算（偏低），
        // 被動偏好則照全幀算（偏高）。對齊 session.cpp。
        if (backend == FB_SERVER_ASSIST || backend == FB_SERVER_ASSIST_LL) {
            vulkan = false;
        }
        // §REVIEW-1215 R054：不修——改公式會讓已存的舊預設碼率不再被認成預設值（升版後這一場碼率改變）；
        // 4:4:4 全幀與 fps 下限由 session 用 fruc=false 傳進來，這裡不自己再判一次
        const bool triplePresent = vulkan && (triplePref || qEnvironmentVariableIntValue("VIPLE_VKFRUC_TRIPLE") != 0);
        if (vulkan && passivePref) {
            effectiveFps = fps;
            passiveFullFps = true;
        }
        else if (triplePresent && fps / 3 >= 30) {
            effectiveFps = fps / 3;
        }
        else {
            effectiveFps = fps / 2;
        }
    }

    // Don't scale bitrate linearly beyond 60 FPS. It's definitely not a linear
    // bitrate increase for frame rate once we get to values that high.
    float frameRateFactor = (effectiveFps <= 60 ? effectiveFps : (qSqrt(effectiveFps / 60.f) * 60.f)) / 30.f;

    // TODO: Collect some empirical data to see if these defaults make sense.
    // We're just using the values that the Shield used, as we have for years.
    static const struct resTable {
        int pixels;
        int factor;
    } resTable[] {
        { 640 * 360, 1 },
        { 854 * 480, 2 },
        { 1280 * 720, 5 },
        { 1920 * 1080, 10 },
        { 2560 * 1440, 20 },
        { 3840 * 2160, 40 },
        { -1, -1 },
    };

    // Calculate the resolution factor by linear interpolation of the resolution table
    float resolutionFactor;
    // §REVIEW-1111：很大的解析度相乘會溢位成負數、落到最低一檔；夾在表的範圍以上就會用最後一檔
    const long long pixels64 = static_cast<long long>(width) * height;
    int pixels = pixels64 > 0x7fffffffLL ? 0x7fffffff : (pixels64 < 0 ? 0 : static_cast<int>(pixels64));
    for (int i = 0;; i++) {
        if (pixels == resTable[i].pixels) {
            // We can bail immediately for exact matches
            resolutionFactor = resTable[i].factor;
            break;
        }
        else if (pixels < resTable[i].pixels) {
            if (i == 0) {
                // Never go below the lowest resolution entry
                resolutionFactor = resTable[i].factor;
            }
            else {
                // Interpolate between the entry greater than the chosen resolution (i) and the entry less than the chosen resolution (i-1)
                resolutionFactor = ((float)(pixels - resTable[i-1].pixels) / (resTable[i].pixels - resTable[i-1].pixels)) * (resTable[i].factor - resTable[i-1].factor) + resTable[i-1].factor;
            }
            break;
        }
        else if (resTable[i].pixels == -1) {
            // Never go above the highest resolution entry
            resolutionFactor = resTable[i-1].factor;
            break;
        }
    }

    if (yuv444) {
        // This is rough estimation based on the fact that 4:4:4 doubles the amount of raw YUV data compared to 4:2:0
        resolutionFactor *= 2;
    }

    // VipleStream: FRUC source-quality headroom.
    // When frame interpolation is on, the encoder is running at
    // half the display rate. Each encoded frame now has to carry
    // enough detail to supply *two* displayed frames (itself +
    // the interpolator's reconstruction), so a compressed source
    // with the "just enough" default bitrate produces visible
    // artefacts in the interpolated output. Add ~15% headroom —
    // empirically a good balance between visual cleanup of the
    // interpolated frame and total bandwidth (still well below
    // the non-FRUC default, because the fps/2 halving dominates).
    //
    // Net effect at 4K120 FRUC-on: ~80 Mbps default
    // (vs ~113 Mbps at 4K120 FRUC-off — lower, not higher).
    // Net effect at 4K60 FRUC-on:  ~46 Mbps default
    // (vs ~80 Mbps at 4K60 FRUC-off — same direction, halved.)
    // §REVIEW-1104（使用者決策 B）：headroom 的理由是「一張來源要撐兩張顯示」，只適用主動補幀（host 半幀）
    float frucHeadroom = (fruc && !passiveFullFps) ? 1.15f : 1.0f;

    // §REVIEW-1111（第二輪）：fps 傳 0 或 1 時算出來會是 0；最少 500 kbps（滑桿的下限）
    return qMax(500, qRound(resolutionFactor * frameRateFactor * frucHeadroom) * 1000);
}
