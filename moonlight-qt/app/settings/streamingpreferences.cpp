#include "streamingpreferences.h"
#include "frucbackendmigrate.h"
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
#define SER_ADAPTIVEBITRATEMIG "adaptivebitratemig2302"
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
#define SER_UPSCALINGMODE "upscalingMode"  // 2.1.309 起不用了（一律自動選最好的），存檔時移除
#define SER_VKFRUCTRIPLE "vkfrucEnableTriple"
#define SER_VKFRUCPASSIVE "vkfrucPassiveMode"  // 設定版本 4 起不用了，只有搬移時讀
#define SER_DESIGNVARIANT "designVariant"
#define SER_APPSORTMODE "appSortMode"
#define SER_RELAYURL "relayUrl"
#define SER_RELAYPSK "relayPsk"
#define SER_FORCE_RELAY_STREAM "forceRelayStream"
#define SER_QUITAPPAFTER "quitAppAfter"
#define SER_DEFAULTDESKTOPMODE "defaultDesktopMode"
#define SER_ABSMOUSEMODE "mouseacceleration"  // 2.1.309 起不用了（併入 SER_CLIENTCURSOR），存檔時移除
#define SER_DEFAULTSMIG2309 "defaultsmig2309"
#define SER_CLIENTCURSOR "clientcursor"  // §CLIENT-CURSOR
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

// 4＝補幀只剩主機協力，舊的引擎、被動模式、三倍與預設碼率要轉換（frucbackendmigrate.h）
#define CURRENT_DEFAULT_VER 4

// 設定版本 4 起不用的鍵：存檔時移除。舊版寫回來的話 defaultver 也會是舊的，下次載入重新搬移一次
static const char* const k_RemovedKeys[] = {
    "frucQuality",
    "vrtrackrelock",
    "vrlatchrelatch",
    "vrlatchabsec",
    "vrlatchwaitms",
    "vrlatchflightms",
    "vkfrucEnableNvOf",
    SER_VKFRUCPASSIVE,
    "vkfrucEdgeMvThreshold",
    "vkfrucDetectedTier",
    "vkfrucDetectedGpuName",
    "vkfrucBenchmarkNs",
    SER_UPSCALINGMODE,
    SER_ABSMOUSEMODE,
};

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
    // 補幀的設定要在碼率之前讀：預設碼率看主機實際送的幀率
    enableFrameInterpolation = settings.value(SER_FRAMEINTERP, false).toBool();
    qInfo() << "[VIPLE-PREFS] reload: fps =" << fps
            << "enableFrameInterpolation =" << enableFrameInterpolation
            << "(raw registry: fps=" << settings.value(SER_FPS).toString()
            << "frameInterp=" << settings.value(SER_FRAMEINTERP).toString() << ")";
    // RS_AUTO 走 ffmpeg 標準的順序（Windows 是 D3D11VA 優先，再來 DXVA2、Vulkan、軟解），讓它自己挑第一個開得起來的
    rendererSelection = static_cast<RendererSelection>(settings.value(SER_RENDERERSEL, static_cast<int>(RS_AUTO)).toInt());
    vkfrucEnableTriple = settings.value(SER_VKFRUCTRIPLE, false).toBool();
    autoAdjustBitrate = settings.value(SER_AUTOADJUSTBITRATE, true).toBool();
    bitrateKbps = settings.value(SER_BITRATE, 0).toInt();
    const int storedBackend = settings.value(SER_FRUCBACKEND, static_cast<int>(FB_SERVER_ASSIST)).toInt();
    if (defaultVer < 4) {
        migrateFrucSettings(storedBackend, settings.value(SER_VKFRUCPASSIVE, false).toBool());
    }
    else {
        // 每次都檢查：這個值可能是手動改的
        frucBackend = static_cast<FrucBackend>(FrucBackendMigrate::normalizeBackend(storedBackend));
        if (frucBackend != storedBackend) {
            qInfo() << "[VIPLE-FRUC-MIGRATE] unknown backend" << storedBackend << "->" << static_cast<int>(frucBackend);
        }
    }
    if (bitrateKbps <= 0) {  // 沒存過，或存的值壞了
        bitrateKbps = DefaultBitrate::forSettings(width, height, fps, enableYUV444, enableFrameInterpolation, vkfrucEnableTriple);
    }
    unlockBitrate = settings.value(SER_UNLOCK_BITRATE, false).toBool();
    adaptiveBitrate = settings.value(SER_ADAPTIVEBITRATE, true).toBool();
    // 2026-12-31：自動調整位元率一律預設開。save() 每次都寫入全部設定，2.1.x 早期命令列帶的「關」也會被存起來（12-06 才修），
    // 分不出是不是自己關的：只轉換一次，之後使用者自己關掉就照存的值
    if (!settings.value(SER_ADAPTIVEBITRATEMIG, false).toBool()) {
        if (!adaptiveBitrate) {
            adaptiveBitrate = true;
            settings.setValue(SER_ADAPTIVEBITRATE, true);
            qInfo() << "[VIPLE-ABR] adaptive bitrate turned on (one-time default change)";
        }
        settings.setValue(SER_ADAPTIVEBITRATEMIG, true);
    }
    enableVsync = settings.value(SER_VSYNC, true).toBool();
    gameOptimizations = settings.value(SER_GAMEOPTS, true).toBool();
    playAudioOnHost = settings.value(SER_HOSTAUDIO, false).toBool();
    multiController = settings.value(SER_MULTICONT, true).toBool();
    enableMdns = settings.value(SER_MDNS, true).toBool();
    autoWakeOnLan = settings.value(SER_AUTOWOL, false).toBool();
    // §F6 — Linux 視訊 frontend，預設 AUTO。超出已知範圍（例如之後版本新增的
    // 值被舊版讀到）一律退回 AUTO。
    {
        int lvf = settings.value(SER_LINUXVIDEOFRONTEND, static_cast<int>(LVF_AUTO)).toInt();
        if (lvf < static_cast<int>(LVF_AUTO) || lvf > static_cast<int>(LVF_EGL)) {
            lvf = static_cast<int>(LVF_AUTO);
        }
        linuxVideoFrontend = static_cast<LinuxVideoFrontend>(lvf);
    }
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
    defaultDesktopMode = settings.value(SER_DEFAULTDESKTOPMODE, false).toBool();
    // §SF-ABSMOUSE（2026-09-29）：Steam Frame 的平面 app 在 SteamVR dashboard 裡以雷射操作，雷射給的是
    // 絕對位置；相對滑鼠只送位移量，host 游標會和雷射點漂開（使用者回報、實測絕對模式逐像素一致）。
    // 只改 Frame 上的預設值，使用者存過的設定照舊；Steam Deck 等其他 gamescope 環境不受影響。
    // 2.1.309 起設定頁只剩一個「用這台電腦的滑鼠指標操作」（clientCursor）：主機看得到游標時用本機指標，遊戲藏起游標就換回
    // 相對移動。固定用絕對座標的那個模式大多數遊戲不能玩，不再是設定，只剩快捷鍵、命令列與 Steam Frame 的雷射會用。
    clientCursor = settings.value(SER_CLIENTCURSOR, true).toBool();
    absoluteTouchMode = settings.value(SER_ABSTOUCHMODE, true).toBool();
    framePacing = settings.value(SER_FRAMEPACING, true).toBool();
    connectionWarnings = settings.value(SER_CONNWARNINGS, true).toBool();
    configurationWarnings = settings.value(SER_CONFWARNINGS, true).toBool();
    richPresence = settings.value(SER_RICHPRESENCE, true).toBool();
    updateMode = qBound(0, settings.value(SER_UPDATEMODE, 2).toInt(), 2);
    gamepadMouse = settings.value(SER_GAMEPADMOUSE, true).toBool();
    detectNetworkBlocking = settings.value(SER_DETECTNETBLOCKING, true).toBool();
    enableMpQuic = settings.value(SER_ENABLEMPQUIC, true).toBool();
    // §Q-DUP：排程只剩兩個真的有作用的值：0＝一次走一條（預設）、3＝每條路同時送。
    // 舊設定的 1／2／4（從未生效的選路字樣）讀進來一律當 0。
    mpQuicScheduler = settings.value(SER_MPQUICSCHEDULER, 0).toInt() == 3 ? 3 : 0;
    showPerformanceOverlay = settings.value(SER_SHOWPERFOVERLAY, false).toBool();
    packetSize = settings.value(SER_PACKETSIZE, 0).toInt();
    swapMouseButtons = settings.value(SER_SWAPMOUSEBUTTONS, false).toBool();
    muteOnFocusLoss = settings.value(SER_MUTEONFOCUSLOSS, false).toBool();
    backgroundGamepad = settings.value(SER_BACKGROUNDGAMEPAD, false).toBool();
    reverseScrollDirection = settings.value(SER_REVERSESCROLL, false).toBool();
    swapFaceButtons = settings.value(SER_SWAPFACEBUTTONS, false).toBool();
    keepAwake = settings.value(SER_KEEPAWAKE, true).toBool();
    // 2026-12-31：這幾項一律預設開。save() 每次都寫入全部設定（早期命令列帶的「關」也存進去過），分不出是不是自己關的：
    // 只轉換一次，之後自己關掉就照存的值。自動更新不在內：選「不檢查」的人不應該被改成自動安裝
    if (!settings.value(SER_DEFAULTSMIG2309, false).toBool()) {
        const struct { const char* key; bool* value; } items[] = {
            { SER_VSYNC, &enableVsync }, { SER_FRAMEPACING, &framePacing }, { SER_GAMEOPTS, &gameOptimizations },
            { SER_KEEPAWAKE, &keepAwake }, { SER_CLIENTCURSOR, &clientCursor }, { SER_ENABLEMPQUIC, &enableMpQuic },
        };
        for (const auto& item : items) {
            if (!*item.value) {
                *item.value = true;
                settings.setValue(item.key, true);
                qInfo() << "[VIPLE-PREFS]" << item.key << "turned on (one-time default change)";
            }
        }
        settings.setValue(SER_DEFAULTSMIG2309, true);
    }
    // §SF-ABSMOUSE：見上面；關掉「用這台電腦的滑鼠指標操作」時，Steam Frame 也回到相對移動
    absoluteMouseMode = clientCursor && SfEnv::isSteamFrame();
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

    // Fixup VCC value to the new settings format with codec and HDR separate
    if (videoCodecConfig == VCC_FORCE_HEVC_HDR_DEPRECATED) {
        videoCodecConfig = VCC_AUTO;
        enableHdr = true;
    }
}

static_assert(FrucBackendMigrate::kSettingsVersion == CURRENT_DEFAULT_VER, "settings version");
static_assert(FrucBackendMigrate::kInterpolate == StreamingPreferences::FB_SERVER_ASSIST, "frucBackend 4");
static_assert(FrucBackendMigrate::kLowLatency == StreamingPreferences::FB_SERVER_ASSIST_LL, "frucBackend 5");

void StreamingPreferences::migrateFrucSettings(int storedBackend, bool passive)
{
    FrucBackendMigrate::Stored in;
    in.width = width;
    in.height = height;
    in.fps = fps;
    in.yuv444 = enableYUV444;
    in.interpolation = enableFrameInterpolation;
    in.vulkanRenderer = rendererSelection == RS_VULKAN;
    in.backend = storedBackend;
    in.passive = passive;
    in.triple = vkfrucEnableTriple;
    in.bitrateKbps = bitrateKbps;
    in.bitrateFollowsDefault = autoAdjustBitrate;
    const FrucBackendMigrate::Migrated out = FrucBackendMigrate::migrate(in);

    if (out.backend != storedBackend || passive || out.triple != in.triple || out.bitrateKbps != in.bitrateKbps) {
        qInfo().nospace() << "[VIPLE-FRUC-MIGRATE] v4: backend " << storedBackend << " -> " << out.backend
                          << ", triple " << (in.triple ? 1 : 0) << " -> " << (out.triple ? 1 : 0)
                          << ", bitrate " << in.bitrateKbps << " -> " << out.bitrateKbps
                          << (out.bitrateWasDefault ? " (was the old default)" : " (kept)");
    }
    frucBackend = static_cast<FrucBackend>(out.backend);
    vkfrucEnableTriple = out.triple;
    bitrateKbps = out.bitrateKbps;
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
    kv.insert(SER_VKFRUCTRIPLE, vkfrucEnableTriple);
    kv.insert(SER_DESIGNVARIANT, static_cast<int>(designVariant));
    kv.insert(SER_APPSORTMODE, static_cast<int>(appSortMode));
    kv.insert(SER_RELAYURL, relayUrl);
    kv.insert(SER_RELAYPSK, relayPsk);
    kv.insert(SER_FORCE_RELAY_STREAM, forceRelayStream);
    kv.insert(SER_QUITAPPAFTER, quitAppAfter);
    kv.insert(SER_DEFAULTDESKTOPMODE, defaultDesktopMode);
    kv.insert(SER_CLIENTCURSOR, clientCursor);  // §CLIENT-CURSOR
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
    for (const char* key : k_RemovedKeys) {
        settings.remove(key);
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
    // §REVIEW-1215 R054：4:4:4 與低於 30 fps 時主機其實送完整幀率，那由 session 用 fruc=false 傳進來，這裡不自己再判一次
    const bool triple = s_GlobalPrefs != nullptr && s_GlobalPrefs->vkfrucEnableTriple;
    return DefaultBitrate::forSettings(width, height, fps, yuv444, fruc, triple);
}
