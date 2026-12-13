#pragma once

#include <QObject>
#include <QRect>
#include <QQmlEngine>
#include <QMap>
#include <QVariant>

#include <utility>

class StreamingPreferences : public QObject
{
    Q_OBJECT

public:
    static StreamingPreferences* get(QQmlEngine *qmlEngine = nullptr);

    // VipleStream: `fruc` reflects whether frame interpolation is
    // ON (enableFrameInterpolation). When ON, the host actually
    // encodes at fps/2 (see session.cpp — we request half frame rate
    // from the server and reconstruct locally via FRUC), so the
    // default bitrate must be computed against the *host-side*
    // frame rate, not the user's target frame rate. A small
    // headroom multiplier is then applied so the halved source
    // keeps enough detail for the interpolator to work from.
    // Defaulted to false so existing call sites that don't care
    // (legacy) behave as before.
    Q_INVOKABLE static int
    getDefaultBitrate(int width, int height, int fps, bool yuv444, bool fruc = false);

    // §PYROWAVE-HINT（2026-11-18）：PyroWave 每一張都獨立壓縮，需要的碼率遠高於 HEVC／AV1。回傳這個解析度與
    // 幀率下畫面不糊的建議碼率（kbps）；設定頁的提示與啟動前的警告共用。基準與 VR 的 PyroWave 預設相同
    // （3456x1728@90＝250 Mbps，按像素率線性縮放），四捨五入到 5 Mbps。
    Q_INVOKABLE static int
    getPyroWaveRecommendedBitrate(int width, int height, int fps);

    // §RES-BITRATE（第二輪審查 C06／C07）：存的碼率是不是「目前偏好組合」（寬高、fps、4:4:4、補幀）的預設值。
    // 跟設定頁「使用預設值」按鈕的顯示條件完全相同（按鈕看得到＝這裡回 false）。場次開場（Session::
    // decideBitrateFollowsDefault）與設定頁開頁時的自動估計同步共用這一個判定：autoAdjustBitrate 是 true、
    // 但這裡回 false 時，一律當成使用者的值保留，不蓋掉。不窮舉其他模式（候選一多，整數碼率幾乎都會被判成預設值）。
    Q_INVOKABLE bool bitrateLooksDefault() const;

    Q_INVOKABLE void save();

    void reload();

    // §CLI-NOPERSIST（2026-12-06）：StreamCommandLineParser::parse 在套用命令列之前呼叫 begin、之後呼叫 end。
    // 兩次之間改到的設定只用在這一場：save() 寫回套用前的值（規則見 clioverride.h）
    void beginCliOverrides();
    void endCliOverrides();

    enum AudioConfig
    {
        AC_STEREO,
        AC_51_SURROUND,
        AC_71_SURROUND
    };
    Q_ENUM(AudioConfig)

    enum VideoCodecConfig
    {
        VCC_AUTO,
        VCC_FORCE_H264,
        VCC_FORCE_HEVC,
        VCC_FORCE_HEVC_HDR_DEPRECATED, // Kept for backwards compatibility
        VCC_FORCE_AV1,
        VCC_FORCE_PYROWAVE
    };
    Q_ENUM(VideoCodecConfig)

    enum VideoDecoderSelection
    {
        VDS_AUTO,
        VDS_FORCE_HARDWARE,
        VDS_FORCE_SOFTWARE
    };
    Q_ENUM(VideoDecoderSelection)

    enum WindowMode
    {
        WM_FULLSCREEN,
        WM_FULLSCREEN_DESKTOP,
        WM_WINDOWED
    };
    Q_ENUM(WindowMode)

    enum UIDisplayMode
    {
        UI_WINDOWED,
        UI_MAXIMIZED,
        UI_FULLSCREEN
    };
    Q_ENUM(UIDisplayMode)

    // New entries must go at the end of the enum
    // to avoid renumbering existing entries (which
    // would affect existing user preferences).
    enum Language
    {
        LANG_AUTO,
        LANG_EN,
        LANG_FR,
        LANG_ZH_CN,
        LANG_DE,
        LANG_NB_NO,
        LANG_RU,
        LANG_ES,
        LANG_JA,
        LANG_VI,
        LANG_TH,
        LANG_KO,
        LANG_HU,
        LANG_NL,
        LANG_SV,
        LANG_TR,
        LANG_UK,
        LANG_ZH_TW,
        LANG_PT,
        LANG_PT_BR,
        LANG_EL,
        LANG_IT,
        LANG_HI,
        LANG_PL,
        LANG_CS,
        LANG_HE,
        LANG_CKB,
        LANG_LT,
        LANG_ET,
        LANG_BG,
        LANG_EO,
        LANG_TA,
    };
    Q_ENUM(Language);

    enum CaptureSysKeysMode
    {
        CSK_OFF,
        CSK_FULLSCREEN,
        CSK_ALWAYS,
    };
    Q_ENUM(CaptureSysKeysMode);

    enum FrucBackend
    {
        // 設定檔存的是整數，數值一律寫明、不可位移。
        FB_GENERIC = 0,     // D3D11/GLES compute shader (low latency, default)
        FB_NVIDIA_OF = 1,   // NVIDIA Optical Flow via CUDA (higher quality, higher latency)
        // §NO-DML（2026-12-14）：2 原本是 DirectML（ONNX RIFE），模型下載點不存在、使用者 12-12 決定整個拿掉。
        // 2 保留空號不再使用；舊設定讀到 2 由 migrateFrucBackend() 轉成其他方式。
        FB_NCNN = 3,        // NCNN-Vulkan RIFE (cross-vendor: NV/AMD/Intel; v1.3.x)
        FB_SERVER_ASSIST = 4,     // §FLAT-FRUC-SRV：server 算向量、client 只做位移＋混合（內插，多半格延遲）
        FB_SERVER_ASSIST_LL = 5,  // §FLAT-FRUC-SRV：同上但外推（不多加延遲，遮蔽邊緣較差）
    };
    Q_ENUM(FrucBackend);

    // §J.3.e.2.i — VipleStream renderer backend.  使用者在 Settings 下拉
    // 選單裡切.
    //
    // RS_AUTO（v1.4.137+ 預設）= 走標準 hwaccel cascade（Windows 上 D3D11VA
    // 優先 → DXVA2 → Vulkan → SW），讓 ffmpeg 自己挑第一個能 init 的。等同
    // upstream Moonlight 行為.  RS_AUTO 跟 RS_D3D11 目前在 ffmpeg.cpp 的
    // helper 裡走同一條 path（shouldPreferVulkanDecoderCascade 都 false）—
    // 將來若加 GPU-detect 邏輯（譬如 RTX 40 系列偏好 Vulkan native decode），
    // 邏輯放在 helper 內判 RS_AUTO 即可，RS_D3D11 仍保 hard-pin D3D11 語意.
    //
    // RS_D3D11 = 跟 RS_AUTO 行為一樣，但使用者明確選了 D3D11；保留以後當
    // 「不允許 helper 自動切到 Vulkan」的 hard-pin 用.
    //
    // RS_VULKAN = 強制 Vulkan-first cascade + VkFrucRenderer (SW upload +
    // dual-present + Vulkan compute FRUC).  AMD APU / 部分機種 native vulkan
    // video decode 不穩，user 自願承擔.
    //
    // FRUC engine 對應：RS_AUTO/RS_D3D11 用 frucBackend 設定的 backend；
    // RS_VULKAN 因為還沒接 IFRUCBackend 抽象，固定用 VkFruc 內建的 ME→
    // median→warp compute（行為等同 FB_GENERIC），UI 會把 frucBackend
    // dropdown disable + 顯示提示.
    //
    // Enum 值穩定（QSettings backwards-compat）：RS_VULKAN=0 / RS_D3D11=1 /
    // RS_AUTO=2 是 v1.4.137 新增.
    enum RendererSelection
    {
        RS_VULKAN = 0,  // 強制 Vulkan-first cascade + VkFrucRenderer
        RS_D3D11  = 1,  // 標準 cascade（D3D11VA 優先），hard-pin 不切 Vulkan
        RS_AUTO   = 2,  // 預設：標準 cascade，未來可接 GPU-detect
    };
    Q_ENUM(RendererSelection);

    enum FrucQuality
    {
        FQ_QUALITY,      // Best visual quality, higher GPU load
        FQ_BALANCED,     // Recommended: quality/performance balance
        FQ_PERFORMANCE,  // Lowest latency, suitable for iGPU
    };
    Q_ENUM(FrucQuality);

    // §UPSCALE-2D（2026-12-02）— 串流解析度低於視窗／螢幕時的空間放大方式。
    // 只有真的在放大（來源 < 目標）才會有額外成本；等比或縮小一律走原本的
    // 雙線性快路徑，不受這個設定影響。
    //   US_OFF      — 雙線性（舊行為，最省 GPU）
    //   US_BALANCED — Catmull-Rom／Lanczos（無銳化，文字較不易振鈴）
    //   US_QUALITY  — EWA Lanczos（sharp）＋抗振鈴（預設；Windows 為
    //                 Catmull-Rom YUV + CAS 銳化）
    enum UpscalingMode
    {
        US_OFF = 0,
        US_BALANCED = 1,
        US_QUALITY = 2,
    };
    Q_ENUM(UpscalingMode);

    // §J.3.e.2.i.11 (v1.4.66) — cross-hardware FRUC auto-tier 分級。
    // VkFrucRenderer 啟動時根據 GPU 強度自動選 path + inferDim，避免
    // 使用者手動 tune 不同 HW 的 setting。Tier 由兩階段偵測決定：
    //   1. v1.4.66: deviceName + limits heuristic (粗判)
    //   2. v1.4.67: 1-shot Conv2D micro-benchmark (細修)
    // 各 tier 自動套用的 path:
    //   ENTRY        — 內顯 / 老卡 / Vulkan 1.1: 補幀全關
    //   PERFORMANCE  — GTX 10xx / RX 5xx: block-match only (~4ms chain)
    //   BALANCED     — RTX 30xx / RX 6700+: RIFE β.5.1 inferDim=128 (~10ms)
    //   QUALITY      — RTX 40xx / RX 7800+: RIFE β.5.1 inferDim=256 (~14ms)
    enum VkfrucGpuTier
    {
        VGT_UNKNOWN     = 0,
        VGT_ENTRY       = 1,
        VGT_PERFORMANCE = 2,
        VGT_BALANCED    = 3,
        VGT_QUALITY     = 4,
    };
    Q_ENUM(VkfrucGpuTier);

    // VipleStream editorial design variant selector.
    // DV_SAFE — quiet editorial grid (thin rules, monospace meta, 8pt-row layouts)
    // DV_BOLD — magazine-cover energy (oversized display type, wider mastheads)
    enum DesignVariant
    {
        DV_SAFE,
        DV_BOLD,
    };
    Q_ENUM(DesignVariant);

    // VipleStream H Phase 2.2: Apps view sort mode.
    // - ASM_DEFAULT: manual entries from apps.json pinned at top (ordered
    //   alphabetically), then auto-imported (Steam) ordered alphabetically.
    //   This is the original post-H-Phase2 behaviour.
    // - ASM_RECENT: manual entries pinned at top, then Steam games ordered
    //   by LastPlayed descending (most recent first). Games that have
    //   NEVER been launched (LastPlayed==0) fall to the bottom, ordered
    //   alphabetically so they stay discoverable.
    // - ASM_PLAYTIME: manual entries pinned at top, then Steam games
    //   ordered by Playtime descending (most-played first). Unplayed
    //   games at bottom alphabetical — same tiebreaker as ASM_RECENT.
    // - ASM_NAME: pure alphabetical across all entries, ignoring source
    //   and playtime. For users who want upstream Moonlight's behaviour.
    enum AppSortMode
    {
        ASM_DEFAULT,
        ASM_RECENT,
        ASM_PLAYTIME,
        ASM_NAME,
    };
    Q_ENUM(AppSortMode);

    // §F6 — Linux 視訊 frontend（畫面呈現端）選擇。
    //
    // **只決定 frontend**；decoder cascade 仍然只由 rendererSelection 決定
    // （RS_VULKAN 已代表 Vulkan 解碼，兩者不混用語意，見 vr_architecture §2.3）。
    //   LVF_AUTO   — 預設。aarch64，或 EGL 是 Zink 時優先 PlVk；其餘（x86_64
    //                非 Zink）維持 1.5.276 以前的順序，行為完全不變。
    //   LVF_VULKAN — 優先 PlVk（libplacebo Vulkan）frontend；取代過去只能用
    //                PREFER_VULKAN=1 環境變數達成的效果。
    //   LVF_EGL    — 維持舊有順序（EGL / DRM / SDL，依 isGpuSlow 判定），
    //                不主動偏好 PlVk。
    // 非 Linux 平台完全忽略這個設定。列舉值穩定（QSettings），新值只能往後加。
    enum LinuxVideoFrontend
    {
        LVF_AUTO   = 0,
        LVF_VULKAN = 1,
        LVF_EGL    = 2,
    };
    Q_ENUM(LinuxVideoFrontend);

    Q_PROPERTY(int width MEMBER width NOTIFY displayModeChanged)
    Q_PROPERTY(int height MEMBER height NOTIFY displayModeChanged)
    Q_PROPERTY(int fps MEMBER fps NOTIFY displayModeChanged)
    // §H.4-AUTO：解析度／更新率「自動（本機螢幕最佳）」。true 時 width/height/fps 只是上次解析出的值
    // （給設定頁的位元率預設與 Use Default 判斷用），真正串流值在 Session::initialize 依串流視窗所在
    // 螢幕重算，再與 host 回報的最高模式取小。
    Q_PROPERTY(bool autoResolution MEMBER autoResolution NOTIFY displayModeChanged)
    Q_PROPERTY(bool autoFps MEMBER autoFps NOTIFY displayModeChanged)
    Q_PROPERTY(int bitrateKbps MEMBER bitrateKbps NOTIFY bitrateChanged)
    Q_PROPERTY(bool unlockBitrate MEMBER unlockBitrate NOTIFY unlockBitrateChanged)
    Q_PROPERTY(bool autoAdjustBitrate MEMBER autoAdjustBitrate NOTIFY autoAdjustBitrateChanged)
    Q_PROPERTY(bool adaptiveBitrate MEMBER adaptiveBitrate NOTIFY adaptiveBitrateChanged)
    Q_PROPERTY(bool enableVsync MEMBER enableVsync NOTIFY enableVsyncChanged)
    Q_PROPERTY(bool gameOptimizations MEMBER gameOptimizations NOTIFY gameOptimizationsChanged)
    Q_PROPERTY(bool playAudioOnHost MEMBER playAudioOnHost NOTIFY playAudioOnHostChanged)
    Q_PROPERTY(bool multiController MEMBER multiController NOTIFY multiControllerChanged)
    Q_PROPERTY(bool enableMdns MEMBER enableMdns NOTIFY enableMdnsChanged)
    Q_PROPERTY(bool autoWakeOnLan MEMBER autoWakeOnLan NOTIFY autoWakeOnLanChanged)
    Q_PROPERTY(bool enableFrameInterpolation MEMBER enableFrameInterpolation NOTIFY enableFrameInterpolationChanged)
    Q_PROPERTY(FrucBackend frucBackend MEMBER frucBackend NOTIFY frucBackendChanged)
    Q_PROPERTY(RendererSelection rendererSelection MEMBER rendererSelection NOTIFY rendererSelectionChanged)
    // §F6 — Linux 視訊 frontend（只決定 frontend，不影響 decoder cascade）
    Q_PROPERTY(LinuxVideoFrontend linuxVideoFrontend MEMBER linuxVideoFrontend NOTIFY linuxVideoFrontendChanged)
    Q_PROPERTY(FrucQuality frucQuality MEMBER frucQuality NOTIFY frucQualityChanged)
    // §UPSCALE-2D — 串流解析度低於顯示時的空間放大品質（見 UpscalingMode）
    Q_PROPERTY(UpscalingMode upscalingMode MEMBER upscalingMode NOTIFY upscalingModeChanged)
    // §B-NVOF UI 整合 2026-05-07 — Vulkan-only 補幀進階開關，跟既有的
    // VIPLE_VKFRUC_NV_OF / VIPLE_VKFRUC_TRIPLE env var 平行：env var 優先
    // (escape hatch / dev override)，沒設 env var 才看 settings.
    // RS_D3D11 path 完全 ignore 這兩個 (UI 也只在 RS_VULKAN 時顯示).
    Q_PROPERTY(bool vkfrucEnableNvOf MEMBER vkfrucEnableNvOf NOTIFY vkfrucEnableNvOfChanged)
    Q_PROPERTY(bool vkfrucEnableTriple MEMBER vkfrucEnableTriple NOTIFY vkfrucEnableTripleChanged)
    // v1.4.153 §R2-γ — Vulkan FRUC 主動/被動模式切換.
    //   false (default): 主動補幀 — server 砍半推 + always-on dual-present.
    //                    可預期低 server 負載, 客戶端 GPU 必須夠強.
    //   true: 被動補幀 — server 全推 UI fps, 客戶端依 recv% 動態升 ratio
    //                    (recv ≥ 70% → 1x pass-through, 40-70% → 2x dual,
    //                    < 40% → 3x triple). 適合 server 端不一定能滿推時.
    Q_PROPERTY(bool vkfrucPassiveMode MEMBER vkfrucPassiveMode NOTIFY vkfrucPassiveModeChanged)
    // §J.3.e.X Path β — native RIFE Vulkan flow extraction + native-res warp.
    // Beta feature; opt-in default-OFF.  Quality much higher than block-match
    // (5/5 score 0.95 ≈ perfect midpoint vs block-match 0% effective).
    // 2026-05-08 β.6 stability fix: VK_ERROR_DEVICE_LOST after 30-60s was
    // overlay-resize use-after-free in drainOverlayStash; fixed with
    // vkDeviceWaitIdle before destroying old VkImage on resize.  Beta tag
    // retained pending multi-GPU / multi-driver validation.
    // RS_D3D11 path 完全 ignore (UI 也只在 RS_VULKAN 時顯示).
    Q_PROPERTY(bool vkfrucEnableNativeRife MEMBER vkfrucEnableNativeRife NOTIFY vkfrucEnableNativeRifeChanged)
    Q_PROPERTY(int  vkfrucNativeRifeInferDim MEMBER vkfrucNativeRifeInferDim NOTIFY vkfrucNativeRifeInferDimChanged)
    // §J.3.e.2.i.11 (v1.4.66) — auto-tier 偵測欄位。vkfrucDetectedTier 是
    // process 啟動時被 vkfruc.cpp 寫入的偵測結果（heuristic + benchmark），
    // 之後存進 QSettings 讓下一次啟動讀 cache。vkfrucDetectedGpuName 用來
    // 判斷 GPU 是否變更（變了就重跑 benchmark）。vkfrucBenchmarkNs 是
    // v1.4.67 micro-benchmark Conv2D dispatch 的實測 GPU time (ns)，給
    // log + diagnostic 顯示用。三個都 read-only from QML side。
    Q_PROPERTY(VkfrucGpuTier vkfrucDetectedTier MEMBER vkfrucDetectedTier NOTIFY vkfrucDetectedTierChanged)
    Q_PROPERTY(QString vkfrucDetectedGpuName MEMBER vkfrucDetectedGpuName NOTIFY vkfrucDetectedGpuNameChanged)
    Q_PROPERTY(qint64 vkfrucBenchmarkNs MEMBER vkfrucBenchmarkNs NOTIFY vkfrucBenchmarkNsChanged)
    // §J.3.e.2.i.11 (v1.4.69) — auto-tier 啟用開關。default=true：
    // 新使用者 / 升級者啟動 client 後 RIFE on/off + inferDim 都改由
    // vkfrucDetectedTier 自動決定，跳過 vkfrucEnableNativeRife /
    // vkfrucNativeRifeInferDim manual setting.  使用者可在 UI (v1.4.70)
    // 關掉 auto-tier 回 manual 控制.
    Q_PROPERTY(bool  vkfrucRifeAutoTier MEMBER vkfrucRifeAutoTier NOTIFY vkfrucRifeAutoTierChanged)
    // §β.11.b (v1.4.194) — warp shader edge-aware MV 閾值（L2² diff 單位）。
    // 預設 8.0（= 2.83px L2）。太低留馬賽克 / 太高失邊緣銳利度。UI slider 2-20。
    Q_PROPERTY(float vkfrucEdgeMvThreshold MEMBER vkfrucEdgeMvThreshold NOTIFY vkfrucEdgeMvThresholdChanged)
    Q_PROPERTY(DesignVariant designVariant MEMBER designVariant NOTIFY designVariantChanged)
    Q_PROPERTY(AppSortMode appSortMode MEMBER appSortMode NOTIFY appSortModeChanged)
    Q_PROPERTY(QString relayUrl MEMBER relayUrl NOTIFY relayUrlChanged)
    Q_PROPERTY(QString relayPsk MEMBER relayPsk NOTIFY relayPskChanged)
    Q_PROPERTY(bool forceRelayStream MEMBER forceRelayStream NOTIFY forceRelayStreamChanged)
    Q_PROPERTY(bool quitAppAfter MEMBER quitAppAfter NOTIFY quitAppAfterChanged)
    Q_PROPERTY(bool absoluteMouseMode MEMBER absoluteMouseMode NOTIFY absoluteMouseModeChanged)
    Q_PROPERTY(bool absoluteTouchMode MEMBER absoluteTouchMode NOTIFY absoluteTouchModeChanged)
    Q_PROPERTY(bool framePacing MEMBER framePacing NOTIFY framePacingChanged)
    // §Q MP-QUIC multipath transport
    Q_PROPERTY(bool enableMpQuic MEMBER enableMpQuic NOTIFY enableMpQuicChanged)
    Q_PROPERTY(int mpQuicScheduler MEMBER mpQuicScheduler NOTIFY mpQuicSchedulerChanged)
    Q_PROPERTY(bool connectionWarnings MEMBER connectionWarnings NOTIFY connectionWarningsChanged)
    Q_PROPERTY(bool configurationWarnings MEMBER configurationWarnings NOTIFY configurationWarningsChanged)
    Q_PROPERTY(bool richPresence MEMBER richPresence NOTIFY richPresenceChanged)
    // §AUTO-UPDATE（2026-11-05）：0＝不自動檢查、1＝有新版時通知、2＝自動安裝（預設）
    Q_PROPERTY(int updateMode MEMBER updateMode NOTIFY updateModeChanged)
    Q_PROPERTY(bool gamepadMouse MEMBER gamepadMouse NOTIFY gamepadMouseChanged)
    Q_PROPERTY(bool detectNetworkBlocking MEMBER detectNetworkBlocking NOTIFY detectNetworkBlockingChanged)
    Q_PROPERTY(bool showPerformanceOverlay MEMBER showPerformanceOverlay NOTIFY showPerformanceOverlayChanged)
    Q_PROPERTY(AudioConfig audioConfig MEMBER audioConfig NOTIFY audioConfigChanged)
    Q_PROPERTY(VideoCodecConfig videoCodecConfig MEMBER videoCodecConfig NOTIFY videoCodecConfigChanged)
    Q_PROPERTY(bool enableHdr MEMBER enableHdr NOTIFY enableHdrChanged)
    Q_PROPERTY(bool enableYUV444 MEMBER enableYUV444 NOTIFY enableYUV444Changed)
    Q_PROPERTY(VideoDecoderSelection videoDecoderSelection MEMBER videoDecoderSelection NOTIFY videoDecoderSelectionChanged)
    Q_PROPERTY(WindowMode windowMode MEMBER windowMode NOTIFY windowModeChanged)
    Q_PROPERTY(WindowMode recommendedFullScreenMode MEMBER recommendedFullScreenMode CONSTANT)
    Q_PROPERTY(UIDisplayMode uiDisplayMode MEMBER uiDisplayMode NOTIFY uiDisplayModeChanged)
    Q_PROPERTY(bool swapMouseButtons MEMBER swapMouseButtons NOTIFY mouseButtonsChanged)
    Q_PROPERTY(bool muteOnFocusLoss MEMBER muteOnFocusLoss NOTIFY muteOnFocusLossChanged)
    Q_PROPERTY(bool backgroundGamepad MEMBER backgroundGamepad NOTIFY backgroundGamepadChanged)
    Q_PROPERTY(bool reverseScrollDirection MEMBER reverseScrollDirection NOTIFY reverseScrollDirectionChanged)
    Q_PROPERTY(bool swapFaceButtons MEMBER swapFaceButtons NOTIFY swapFaceButtonsChanged)
    Q_PROPERTY(bool keepAwake MEMBER keepAwake NOTIFY keepAwakeChanged)
    // §SETTINGS-ADV：設定頁「顯示進階與實驗性選項」；只影響設定頁顯示哪些選項，不影響任何串流行為
    Q_PROPERTY(bool showAdvancedSettings MEMBER showAdvancedSettings NOTIFY showAdvancedSettingsChanged)
    // VR（Steam Frame PCVR）：設定頁用。vrEyeWidth 在設定頁一律和 vrEyeHeight 一起改（正方形）
    Q_PROPERTY(int vrEyeWidth MEMBER vrEyeWidth NOTIFY vrSettingsChanged)
    Q_PROPERTY(int vrEyeHeight MEMBER vrEyeHeight NOTIFY vrSettingsChanged)
    Q_PROPERTY(double vrOverscanDeg MEMBER vrOverscanDeg NOTIFY vrSettingsChanged)
    Q_PROPERTY(double vrLatchDelayMs MEMBER vrLatchDelayMs NOTIFY vrSettingsChanged)
    Q_PROPERTY(bool vrHalfRate MEMBER vrHalfRate NOTIFY vrSettingsChanged)
    Q_PROPERTY(bool vrRateAuto MEMBER vrRateAuto NOTIFY vrSettingsChanged)
    Q_PROPERTY(bool vrSynth MEMBER vrSynth NOTIFY vrSettingsChanged)
    Q_PROPERTY(bool vrWheel MEMBER vrWheel NOTIFY vrSettingsChanged)
    Q_PROPERTY(int vrNetMode MEMBER vrNetMode NOTIFY vrSettingsChanged)
    Q_PROPERTY(bool vrMic MEMBER vrMic NOTIFY vrSettingsChanged)
    Q_PROPERTY(bool vrNetRetest MEMBER vrNetRetest NOTIFY vrSettingsChanged)
    Q_PROPERTY(int vrWheelRange MEMBER vrWheelRange NOTIFY vrSettingsChanged)
    Q_PROPERTY(int vrFoveation MEMBER vrFoveation NOTIFY vrSettingsChanged)
    Q_PROPERTY(int vrFoveaTiles MEMBER vrFoveaTiles NOTIFY vrSettingsChanged)
    Q_PROPERTY(int vrDualGpuMode MEMBER vrDualGpuMode NOTIFY vrSettingsChanged)
    Q_PROPERTY(CaptureSysKeysMode captureSysKeysMode MEMBER captureSysKeysMode NOTIFY captureSysKeysModeChanged)
    Q_PROPERTY(Language language MEMBER language NOTIFY languageChanged);

    Q_INVOKABLE bool retranslate();

    // 目前介面語言的地區名稱（例如 zh_TW；自動＝系統地區）。QML 用來照介面語言格式化日期
    Q_INVOKABLE QString uiLocaleName() { return getSuffixFromLanguage(language); }

    // §F6 — 把 linuxVideoFrontend（含 LVF_AUTO）解析成「是否優先 PlVk frontend」。
    // 只在 Linux + HAVE_LIBPLACEBO_VULKAN 時可能回 true；其他平台恆為 false，
    // 所以呼叫端（ffmpeg.cpp / vdpau.cpp）在 Windows 與 macOS 上行為完全不變。
    // AUTO 在非 aarch64 上會做一次（行程內快取）EGL Zink 探測。
    bool shouldPreferVulkanVideoFrontend() const;

    // Directly accessible members for preferences
    int width;
    int height;
    int fps;
    bool autoResolution;
    bool autoFps;
    int bitrateKbps;
    bool unlockBitrate;
    // 滑桿是否跟著解析度／fps 自動換成預設值（上游 Moonlight 的語意；動滑桿就關掉）
    bool autoAdjustBitrate;
    // §ABR-AUTO（2026-11-03）：串流中依網路狀況自動調整位元率（server 的 AIMD），滑桿值是上限。
    // 原本這件事也綁在 autoAdjustBitrate 上，使用者一動滑桿就連帶關掉；拆開後預設一律開。
    bool adaptiveBitrate;
    bool enableVsync;
    bool gameOptimizations;
    bool playAudioOnHost;
    bool multiController;
    bool enableMdns;
    bool autoWakeOnLan;
    bool enableFrameInterpolation;
    FrucBackend frucBackend;
    RendererSelection rendererSelection;  // §J.3.e.2.i — D3D11 vs Vulkan renderer
    LinuxVideoFrontend linuxVideoFrontend; // §F6 — Linux frontend（auto/vulkan/egl）
    FrucQuality frucQuality;
    UpscalingMode upscalingMode; // §UPSCALE-2D — 低於顯示解析度時的空間放大品質
    bool vkfrucEnableNvOf;     // §B-NVOF — VK_NV_optical_flow 取代 software block-match ME
    bool vkfrucEnableTriple;   // §B2 — TRIPLE 60→180 (兩 interp / server frame)
    bool vkfrucPassiveMode;    // §R2-γ — false=主動補幀, true=被動補幀 (依 recv% 動態 ratio)
    bool vkfrucEnableNativeRife; // §J.3.e.X Path β — native RIFE flow + native warp (beta)
    int  vkfrucNativeRifeInferDim; // 128/256/384/512 — must be /128 aligned for RIFE-v4.25-lite
    // §J.3.e.2.i.11 (v1.4.66) — auto-tier 偵測結果 cache 欄位。
    VkfrucGpuTier vkfrucDetectedTier;
    QString       vkfrucDetectedGpuName;
    qint64        vkfrucBenchmarkNs;
    // §J.3.e.2.i.11 (v1.4.69) — auto-tier 啟用開關 (default true)
    bool          vkfrucRifeAutoTier;
    float         vkfrucEdgeMvThreshold;  // §β.11.b — warp edge-aware MV 閾值，預設 8.0
    DesignVariant designVariant;
    AppSortMode appSortMode;
    QString relayUrl;      // VipleStream: signaling relay WebSocket URL
    QString relayPsk;      // VipleStream: relay pre-shared key
    bool forceRelayStream; // VipleStream: always stream via relay (bypass direct /launch)
    bool quitAppAfter;
    bool absoluteMouseMode;
    bool absoluteTouchMode;
    bool framePacing;
    bool connectionWarnings;
    bool configurationWarnings;
    bool richPresence;
    int updateMode = 2;  // §AUTO-UPDATE：寫入設定（updatemode）
    bool gamepadMouse;
    bool detectNetworkBlocking;
    bool enableMpQuic;
    int mpQuicScheduler;
    bool showPerformanceOverlay;
    bool swapMouseButtons;
    bool muteOnFocusLoss;
    bool backgroundGamepad;
    bool reverseScrollDirection;
    bool swapFaceButtons;
    bool keepAwake;
    bool showAdvancedSettings;  // §SETTINGS-ADV
    int packetSize;
    AudioConfig audioConfig;
    VideoCodecConfig videoCodecConfig;
    bool enableHdr;
    bool enableYUV444;
    VideoDecoderSelection videoDecoderSelection;
    WindowMode windowMode;
    WindowMode recommendedFullScreenMode;
    UIDisplayMode uiDisplayMode;
    Language language;
    CaptureSysKeysMode captureSysKeysMode;

    // ── VipleStream 2.0 §VR（M1a）──────────────────────────────────────
    // 以下欄位目前只由 CLI 設定，**刻意不進 reload()/save()**：Session 會在串流前
    // save() 整份偏好，CLI 的 VR 測試旗標若被寫回 QSettings，下次開 GUI 就會殘留
    // VR 模式。GUI 設定（DisplayTarget 列舉等，vr_architecture.md §2.8）到 M3a
    // 才做成持久化設定。列舉值穩定，新值只能往後加。
    enum DisplayTarget
    {
        DT_WINDOW     = 0,  // 一般平面視窗
        DT_XR_DESKTOP = 1,  // XR 虛擬螢幕（β，M3a）
        DT_PCVR       = 2,  // PCVR（server 端跑 SteamVR 遊戲）
    };
    DisplayTarget displayTarget = DT_WINDOW;
    bool vrEmulate = false;          // 以合成 pose 取代 XR runtime（M1a 沒有 XR）
    int  vrSyntheticMotion = 1;      // VrSyntheticMotion：0 still、1 sine、2 yaw30、3 tilt30yaw（dev）、4 fast（dev）
    // dev（--vr-synthetic-hmd，不寫入設定）：真的 XR 連線上，頭的姿態改送 vrSyntheticMotion 的合成運動。
    // 無人配戴時用來跑「頭在動」才走得到的路徑；畫面會在頭盔裡甩動，不可以戴著用。
    // 2026-10-10 起姿態誤差／落後（[VIPLE-VR-POSEERR]、回報給 host 的 poseLag）也改拿這條合成軌跡當基準
    bool vrSyntheticHmd = false;
    bool vrSyntheticToss = false;     // 2026-11-14（dev）：--vr-synthetic-toss，左手每 2 秒做一次拋球（按住扳機、上移、放開）
    bool vrSyntheticHands = false;    // 2026-10-08（dev）：--vr-synthetic-hands，控制器換成在眼前揮動的合成姿態，不寫入設定
    // 2026-10-09（dev，--vr-synthetic-menu-at，不寫入設定）：追蹤開始後第幾秒在左手按一下 MENU（host 當成 SteamVR 系統鍵，
    // 只是「切換」儀表板：開著就關、關著就開）。0＝不按。用按鍵關掉之後 host 的時序和有人配戴時不同，量測請改用停用儀表板
    double vrSyntheticMenuAtSec = 0.0;
    double vrSyntheticPadTestSec = 0.0;  // dev（--vr-synthetic-pad-test）：不存檔
    QString vrPuppetFile;                // dev（--vr-puppet）：不存檔
    // §VR-RATE-HZ（dev，--vr-test-hz，只在 --vr-emulate）：照時間表向 host 要求換更新率（"90@20,72@40,144@60"）；不存檔
    QString vrTestHz;
    // §VR-RATE-HZ-SETTING（dev，--vr-test-panel-hz，真的頭盔）：照時間表切面板更新率（"90@30,72@70,floor@110,144@150"）；不存檔
    QString vrTestPanelHz;
    int vrFakeBatteryPct = -1;  // dev（--vr-fake-battery）：>= 0 時低電量提示改看這個電量；不存檔
    bool inputTest = false;
    bool inputTestUnreliable = false;  // §LAT-2D（dev，--input-test-unreliable）：相對滑鼠改不保證送達；不存檔  // §LAT-2D（dev，--input-test）：串流時每 4 ms 送一次 ±1 像素的滑鼠移動，量 host 端輸入封包間隔；不存檔
    int vrLowBatteryAtPct = -1;  // dev（--vr-low-battery-at）：>= 0 時低電量門檻改成這個值、不看充電；不存檔
    // 每眼解析度（打包尺寸為 2W×H，SBS）。預設 2160x2160＝Steam Frame 面板每眼的原生解析度。
    // 2026-10-03 Frame 實測：每眼 1728 清晰度不夠；iris 解 4320x2160@120（200 Mbps）每幀 p50 8.1 ms、
    // 吞吐量 120 fps 無誤，RTX 5060 Ti 編碼約 7 ms。--vr-eye 可改。
    int  vrEyeWidth = 1440;
    int  vrEyeHeight = 1440;
    // 0＝頭盔支援的最高更新率（使用者 2026-12-12 決定：各平台預設都用設備最高幀數）。XrContext 列舉到
    // runtime 的更新率時換成實際最高值；--vr-hz 指定時改用最接近的值。Quest 3 列 72/80/90/120，12-12 實測
    // ETT 120 Hz 每 10 秒 1200 幀、丟幀 0。沒有 runtime 的模擬頭盔（--vr-emulate）照舊用 90
    int  vrRefreshHz = 0;
    // §H.4-AUTO：CLI 這次的解析度／更新率覆寫（不存設定，不會把 GUI 的「自動」改掉）。
    // -1＝CLI 沒指定、0＝指定明確值、1＝指定 auto。
    int cliAutoResolution = -1;
    int cliAutoFps = -1;
    bool effectiveAutoResolution() const { return cliAutoResolution >= 0 ? cliAutoResolution == 1 : autoResolution; }
    bool effectiveAutoFps() const { return cliAutoFps >= 0 ? cliAutoFps == 1 : autoFps; }
    bool bitrateFromCli = false;     // M4a 收尾：這次 CLI 明確帶了 --bitrate（不存設定；VR 預設位元率不覆蓋它）
    bool bitrateDefaultFromCli = false;  // §RES-BITRATE：這次 CLI 改了解析度或 fps 而沒帶 --bitrate（碼率跟著預設值；不存設定）
    // §RES-BITRATE：CLI 帶的 --resolution／--fps／--bitrate 只用在這一場，save() 仍寫回套用 CLI 之前的值。
    // 各欄位分開記：CLI 沒動到的欄位照記憶體裡的值存。
    struct CliPersist {
        bool resolution = false;
        bool fps = false;
        bool bitrate = false;
        int width = 0;
        int height = 0;
        int fpsValue = 0;
        int bitrateKbps = 0;
    } cliPersist;
    int  vrInjectDropEvery = 0;      // dev：每 N 個解出的幀丟一幀（模擬 decoder 吞幀），0＝關
    int  vrInjectDecStuckAt = 0;     // dev（§DEC-STUCK-RESET）：第 N 個送進解碼器的封包卡住不回來（模擬硬體解碼器卡死），0＝關；只觸發一次
    int  vrInjectLossSec = 0;        // dev：每 N 秒注入一次 LOSS，0＝關
    QString xrRuntimeJsonPath;       // dev（M3a X1）：xr-desktop 的 OpenXR runtime manifest，行程內設 XR_RUNTIME_JSON
    QString xrDumpFramePath;         // dev（M3a X2）：XR 影像 quad 第 300 幀讀回存 PNG（最長邊 ≤ 1280），不存設定
    int xrTestStallMs = 0;           // dev（M3a X3）：第一幀 20 s 後丟 N ms 影像幀，驗 stale 轉換，不存設定
    QString vrTestJitter;            // dev（§VR-LDIAG）：--vr-test-jitter，PCVR 影像的到達抖動注入（xrlatch::Jitter 的格式），不存設定
    bool vrFovSingleLayer = false;   // dev（§VR-FOVEA-LAYERS）：--vr-fovea-single-layer，中央區不另交 quad layer、照舊還原成一張大圖，不存設定
    int vrFoveaTilesReq = -1;        // dev（§VR-FOVEA-TILES）：--vr-fovea-tiles off|small|medium|large → 0～3；-1＝沒指定（照下面存的 vrFoveaTiles），不存設定
    bool vrSyntheticGaze = false;    // dev（§VR-FOVEA-TILES）：--vr-synthetic-gaze，送給 host 的視線換成合成的掃視／追視（沒人戴也能量），不存設定
    bool vrUnwarpRgb = false;        // dev（§VR-UNWARP-YUV）：--vr-unwarp-rgb，還原前先轉成 RGB 中間圖（舊做法，A/B 用），不存設定
    int  vrSharpenMode = 0;          // dev（§SHARPEN-COST，2026-11-20）：--vr-sharpen on|offset|off → 0／1／2（XrVideo 直接讀），不存設定
    double vrUnwarpMax = 2.0;       // dev（§VR-UNWARP-MAX，2026-11-10）：--vr-unwarp-max，注視點還原後 swapchain 對解碼影像的放大倍率上限（1.0～2.0），不存設定
    int vrGpuPriority = 0;           // dev（§VR-GPU-PRIO）：--vr-gpu-priority，XR VkDevice queue 的全域優先權（0 預設／1 high／2 realtime），不存設定
    int xrTestRecenterSec = 0;       // dev（M3a X3）：bring-up 後第 N 秒自動 recenter 一次，不存設定
    bool xrTestPointer = false;       // §VR M3a X4（dev）：--xr-test-pointer，不寫入設定
    bool vrTestInput = false;         // §VR M4a R2（dev）：--vr-test-input 合成控制器按鍵，不寫入設定
    bool vrLinkSelftest = false;      // §VR-MULTILINK（dev）：--vr-link-selftest 在同一張網卡再開一條連線，不寫入設定
    // §VR-FOVEA-TILES（2.0.122）：注視點開著（vrFoveation > 100）時「每眼兩塊影像」的大小：1 小、2 中、3 大。設定頁的
    // 「關／小／中／大」＝vrFoveation（100 或 200）＋這個值；寫入設定（vrfoveatiles）。host 不支援分塊時不看它
    int  vrFoveaTiles = 1;
    int  vrFoveation = 200;           // §VR-FOVEA（2.0.30 起預設 200）：--vr-foveation，正前方的像素密度（%，100＝關）；寫入設定（vrfoveation）
    bool vrSynth = false;             // §VR-SYNTH：--vr-synth，半速串流時合成中間那一格；寫入設定（vrsynth）
    // §VR-GAME-MV（M-MV2）：0＝--vr-game-mv off 一律不用、1＝auto（預設）＝補幀開著就向 host 要遊戲內動態向量。
    // 2＝nodepth（M-MV3 的 A/B）：照樣用遊戲的向量，但物體邊緣不看深度、退回 M-MV2 的位移大小判斷。
    // 只由命令列設定，不寫入設定檔（host 端另有 vr_game_mv）
    int  vrGameMv = 1;
    // §VR-GAMEMV-HOLD（dev）：--vr-game-mv-hold auto|off（預設 auto＝開），重送的舊遊戲幀沿用上一筆外部遊戲 MV 續推；不寫入設定檔
    bool vrGameMvHold = true;
    // §VR-FRUC-SRV：--vr-synth-mode auto|server|local|game（單次 CLI 覆寫，不寫入設定檔）
    // 0=auto（server 協力優先＋遊戲 MV 優先＋退回 local/ATW）, 1=server（只用或優先用 server MV）, 2=local（不送 vrSrvFruc=1 測試對照）, 3=game
    int  vrSynthMode = 0;
    // §VR-WHEEL（2026-11-05）：Xbox 手把模式時，兩支手把像握方向盤一樣轉動＝左搖桿 X。串流中兩支搖桿同時按住 1.5 秒切換，
    // 切換結果也寫回這裡（vrwheel）。vrWheelRange＝左打到底到右打到底的總角度（度，90–900，vrwheelrange）
    bool vrWheel = false;
    // §VR-NETSEL（2026-11-05）：Steam Frame 的網路狀態。0＝自動測試並選擇（預設）、1＝一律保留家用 Wi-Fi、2＝一律只用轉接器
    // （vrnetmode）。vrNetRetest＝下一場重新測（測完自動清掉，vrnetretest）
    int  vrNetMode = 0;
    // §VR-DUALGPU（2026-12-10）：雙顯卡 VR 加速（一卡一眼）的模式。0＝自動（預設）、1＝啟用、2＝關閉（vrdualgpumode）
    int  vrDualGpuMode = 0;
    bool vrMic = true;  // §VR-MIC（2026-11-05）：串流 VR 時把頭盔麥克風送到主機（vrmic）
    bool vrNetRetest = false;
    int  vrWheelRange = 180;
    bool vr10Bit = false;             // §VR-10BIT：--vr-10bit，PCVR 要求 HEVC Main10（SDR）；寫入設定（vr10bit）。PCVR 不看 enableHdr
    bool vrTrackLock = true;          // §VR-TRACK-LOCK（2.0.30 起預設開）：--vr-track-lock，追蹤樣本鎖到顯示的節拍；寫入設定（vrtracklock）
    // §VR-TRACK-RELOCK：鎖相之後有一部分的幀開始用到前一筆樣本就重新搜尋（只在 vrTrackLock 開著時有作用）；寫入設定
    // （vrtrackrelock，預設關）。--vr-track-relock on|off 只覆寫這一次、不存設定（-1＝命令列沒指定）：session 開始時
    // 整份偏好會被存檔，無人場次的參數不可以留在頭盔上
    bool vrTrackRelock = false;
    int cliTrackRelock = -1;
    bool effectiveTrackRelock() const { return cliTrackRelock >= 0 ? cliTrackRelock == 1 : vrTrackRelock; }
    // §VR-LATCH-RELATCH：xrEndFrame 之前再確認一次，錯配的那一幀改用新影像自己的姿態；寫入設定（vrlatchrelatch，預設關）。
    // --vr-latch-relatch on|off 只覆寫這一次、不存設定（-1＝命令列沒指定）。補幀（vrSynth）開著時不作用
    bool vrLatchRelatch = false;
    int cliLatchRelatch = -1;
    bool effectiveLatchRelatch() const { return cliLatchRelatch >= 0 ? cliLatchRelatch == 1 : vrLatchRelatch; }
    // §VR-LATCH A/B：每這麼多秒把 vrLatchRelatch（與 vrLatchWaitMs）在開／關之間切換一次，同一場裡比對；寫入設定
    // （vrlatchabsec；0＝不切換，20～600）。--vr-latch-ab <秒> 只覆寫這一次、不存設定（負值＝命令列沒指定）
    int vrLatchAbSec = 0;
    int cliLatchAbSec = -1;
    int effectiveLatchAbSec() const { return cliLatchAbSec >= 0 ? cliLatchAbSec : vrLatchAbSec; }
    // §VR-LATCH-WAIT：延後挑影像之後，這一格該有的新影像還沒到就再等它，最多幾毫秒（0～1.0；0＝不等）；寫入設定
    // （vrlatchwaitms，預設 0）。「延後＋等待」超過 6.0 ms 的部分不等。--vr-latch-wait <ms> 只覆寫這一次、不存設定
    // （負值＝命令列沒指定）。補幀（vrSynth）開著時不作用
    double vrLatchWaitMs = 0.0;
    double cliLatchWaitMs = -1.0;
    double effectiveLatchWaitMs() const { return cliLatchWaitMs >= 0.0 ? cliLatchWaitMs : vrLatchWaitMs; }
    // §VR-LATCH-FLIGHT：延後挑影像之後，有一張串流影像已經送進 GPU、只差一點就做完的話多等它，最多幾毫秒
    // （0～1.0；0＝不等）；寫入設定（vrlatchflightms，預設 0；超出範圍當成 0）。--vr-latch-flight <ms> 只覆寫這一次、
    // 不存設定（負值＝命令列沒指定）。補幀（vrSynth）開著時也作用；設了它 vrLatchWaitMs 就不作用（兩種等待不疊加）
    double vrLatchFlightMs = 0.0;
    double cliLatchFlightMs = -1.0;
    double effectiveLatchFlightMs() const { return cliLatchFlightMs >= 0.0 ? cliLatchFlightMs : vrLatchFlightMs; }
    // §VR-REPAIR-RTT：client 願不願意讓補包的門檻、等待、重報跟著量到的往返時間走；寫入設定（vrrepairrtt，預設開
    // ＝跟著 host）。實際用不用由 host 的 vr_multilink_repair_rtt 決定。--vr-repair-rtt on|off 只覆寫這一次、不存設定
    // （-1＝命令列沒指定）
    bool vrRepairRtt = true;
    int cliRepairRtt = -1;
    bool effectiveRepairRtt() const { return cliRepairRtt >= 0 ? cliRepairRtt == 1 : vrRepairRtt; }
    // §VR-REPAIR-RTT 的等待上限（後面的封包最多被壓住幾毫秒）：0＝自動（跟著往返走、最多 33 ms），或 8～100；寫入設定
    // （vrrepairholdms，預設 0）。--vr-repair-hold <ms> 只覆寫這一次、不存設定（負值＝命令列沒指定）
    int vrRepairHoldMs = 0;
    int cliRepairHoldMs = -1;
    int effectiveRepairHoldMs() const { return cliRepairHoldMs >= 0 ? cliRepairHoldMs : vrRepairHoldMs; }
    // dev（§VR-REPAIR-RTT，都不寫入設定）：--vr-repair-ab <秒>＝同一場每這麼多秒在現行規則與 RTT 規則之間切換一次
    // （0＝不切換，20～600）；--vr-repair-idle＝第一份回報「多久沒有新封包」的做法（VrRepairRtt.h 的 VRRR_IDLE_*，
    // 0＝auto）；--vr-repair-ahead off＝後面整幀沒到的幀不預先回報（只給對照用）
    int cliRepairAbSec = 0;
    int cliRepairIdle = 0;
    bool cliRepairNoAhead = false;
    bool vrHalfRate = false;          // §VR-HALF-RATE：--vr-half-rate，串流跑顯示更新率的一半；寫入設定（vrhalfrate）
    bool vrRateAuto = true;           // §VR-RATE-AUTO（2026-11-08）：全速串流時網路不穩就自動降成半速、穩了再升回（vrrateauto）；
                                      // vrHalfRate 開著時不作用（那是開場就協商好的半速）
    double vrLatchDelayMs = 3.0;      // §VR-LATE-LATCH：--vr-latch-delay，frame thread 晚幾毫秒才挑影像（0～20）；寫入設定（vrlatchdelayms）。
                                      // 2026-10-29 預設 0→3（使用者指示；頭盔實測解碼→顯示 −3.1 ms），舊版存著的 0 遷移一次
    int vrBufferFrames = 1;           // §VR-BUFFER（2026-10-29）：--vr-buffer-frames，頭盔端多緩衝幾格（0＝關、1、2）；寫入設定（vrbufferframes）。
    bool vrBufferAuto = true;         // §VR-BUFFER-AUTO（2026-11-04）：緩衝開著時依重複幀自動在 1、2 格之間切換（vrbufferauto）；
                                      // --vr-buffer-frames auto 開、給數字＝固定格數。遠端桌球實測 2 格重複 76→26／10 s，MTP +4 ms
                                      // 預設開（使用者 10-29 指示；頭盔實測每張 0～7 ms 抖動時重複幀 13%→0.8%，MTP +3～7 ms）
    double vrOverscanDeg = 3.0;       // --vr-overscan（2.0.30 起預設 3）：每眼 FOV 四邊各放大幾度（0～10）。2026-10-07 起寫入設定（vroverscandeg），GUI 啟動的 VR 也吃得到
    bool vrTestHaptic = false;        // §VR M4a R2（dev）：--vr-test-haptic 本地注入 HAPTIC，不寫入設定
    QString xrTestKeyboard;           // §VR M3a（dev）：--xr-test-keyboard 的文字，不寫入設定
    QString xrDumpKeyboardPath;       // §VR M3a（dev）：--xr-dump-keyboard 的 PNG 路徑，不寫入設定
    QString xrTestFail;               // §VR M3a X5（dev）：--xr-test-fail bringup|loss|loss3|exit，不寫入設定

signals:
    void displayModeChanged();
    void bitrateChanged();
    void unlockBitrateChanged();
    void autoAdjustBitrateChanged();
    void adaptiveBitrateChanged();
    void enableVsyncChanged();
    void gameOptimizationsChanged();
    void playAudioOnHostChanged();
    void multiControllerChanged();
    void unsupportedFpsChanged();
    void enableMdnsChanged();
    void autoWakeOnLanChanged();
    void enableFrameInterpolationChanged();
    void frucBackendChanged();
    void rendererSelectionChanged();
    void linuxVideoFrontendChanged();
    void frucQualityChanged();
    void upscalingModeChanged();
    void vkfrucEnableNvOfChanged();
    void vkfrucEnableTripleChanged();
    void vkfrucPassiveModeChanged();
    void vkfrucEnableNativeRifeChanged();
    void vkfrucNativeRifeInferDimChanged();
    // §J.3.e.2.i.11 (v1.4.66) — auto-tier 偵測欄位 NOTIFY signals。
    void vkfrucDetectedTierChanged();
    void vkfrucDetectedGpuNameChanged();
    void vkfrucBenchmarkNsChanged();
    void vkfrucRifeAutoTierChanged();
    void vkfrucEdgeMvThresholdChanged();
    void designVariantChanged();
    void appSortModeChanged();
    void relayUrlChanged();
    void relayPskChanged();
    void forceRelayStreamChanged();
    void quitAppAfterChanged();
    void absoluteMouseModeChanged();
    void absoluteTouchModeChanged();
    void audioConfigChanged();
    void videoCodecConfigChanged();
    void enableHdrChanged();
    void enableYUV444Changed();
    void videoDecoderSelectionChanged();
    void uiDisplayModeChanged();
    void windowModeChanged();
    void framePacingChanged();
    void connectionWarningsChanged();
    void configurationWarningsChanged();
    void richPresenceChanged();
    void updateModeChanged();
    void gamepadMouseChanged();
    void detectNetworkBlockingChanged();
    void enableMpQuicChanged();
    void mpQuicSchedulerChanged();
    void showPerformanceOverlayChanged();
    void mouseButtonsChanged();
    void muteOnFocusLossChanged();
    void backgroundGamepadChanged();
    void reverseScrollDirectionChanged();
    void swapFaceButtonsChanged();
    void captureSysKeysModeChanged();
    void keepAwakeChanged();
    void showAdvancedSettingsChanged();
    void vrSettingsChanged();
    void languageChanged();

private:
    explicit StreamingPreferences(QQmlEngine *qmlEngine);

    // §NO-DML（2026-12-14）：設定檔裡的補幀方式整數 → 目前有效的值。2（已移除的 DirectML）與超出範圍的值
    // 轉成其他方式：Vulkan 渲染器原本就不吃這個設定（走內建補幀，等同 Generic），轉 Generic 保持原行為；
    // 其餘轉成預設的主機協力（主機不支援時自動退回 Generic）。logChange＝有轉換時寫一行 [VIPLE-FRUC-MIGRATE]。
    static FrucBackend migrateFrucBackend(int stored, RendererSelection renderer, bool logChange);

    QString getSuffixFromLanguage(Language lang);

    // §CLI-NOPERSIST：save() 會寫出去的全部鍵值（含 cliPersist 的對應）
    QVariantMap settingsMap() const;

    QQmlEngine* m_QmlEngine;
    QVariantMap m_CliBase;                                        // §CLI-NOPERSIST：begin 時的鍵值
    QMap<QString, std::pair<QVariant, QVariant>> m_CliPins;       // §CLI-NOPERSIST：鍵 → {命令列的值, 原本的值}
};

