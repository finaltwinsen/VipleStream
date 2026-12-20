// VipleStream §J.3.e.2.i — VkFrucRenderer
// See vkfruc.h header + docs/J.3.e.2.i_vulkan_native_renderer.md.

#if defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <cstdlib>
#endif
#include "vkfruc.h"
#include "vkfruc-aftermath.h"
#include "srvwarp_layout.h"  // §FLAT-FRUC-SRV — warp shader 的 mode 與信心不足時重複哪一張
#include "path.h"  // §J.3.e.X Path β — Path::getDataFilePath / getCacheFileInfo for RIFE model + pipeline cache
#include "modelfetcher.h"  // §SLIM 2026-05-23 — ensureRifeModelDir shared with NCNN backend (lazy flownet.bin fetch)
#include "settings/streamingpreferences.h"
#include "streaming/streamutils.h"  // v1.4.168 §R2-η-2 — StreamUtils::getDisplayRefreshRate
#include "../flatmvstore.h"         // §FLAT-FRUC-SRV — server 協力補幀向量 store
#include "../flatmvwire.h"          // §FLAT-FRUC-SRV-AUTO — 信心旗標

// VipleStream §K.1: strncpy_s + _TRUNCATE are MSVC bounds-checked CRT.
// snprintf is cross-platform, NUL-terminates, won't overflow dst buffer.
#ifndef _WIN32
#  include <cstdio>
#  define strncpy_s(dst, dstsz, src, _) snprintf((dst), (dstsz), "%s", (src))
#  define _TRUNCATE 0
#endif

#ifdef HAVE_LIBPLACEBO_VULKAN

// §J.3.e.2.i.57 (v1.4.122) — shared atomic: per-frame decode latency for throttle.
// §J.3.e.2.i.58 (v1.4.125) — ffmpeg.cpp 每幀 push 最近 8 幀 ring max (instant
// 反應 latency spike, 不是 1s 平均). vkfruc renderFrame() 讀此值 + chain_mean
// 取 max 做 adaptive frame drop. Initial 0.0 = warmup 期間不 throttle.
std::atomic<double> g_VkFrucDecodeLatencyMs{0.0};

// §R2-κ (v1.5.6) — vkfruc chain mean publish for ffmpeg.cpp PASSIVE controller's
// clientStruggling judgment.  ffmpeg.cpp 的 g_VkFrucDecodeLatencyMs 在 Vulkan
// hwaccel path 下不準 [avcodec_receive_frame 立即返回, GPU 還在背景 decode,
// 算出來的 latency < 1ms].  chainMs 是 VkFruc 自己用 VkQueryPool TIMESTAMP
// 量自己 FRUC compute pipeline 的 GPU time, 跟不上 frame budget 就是 client
// struggling 的直接 + 準確訊號.  60-frame mean, 由 hw / sw chain finish 兩條
// path 都 publish.  Initial 0.0 = warmup 或 d3d11va path 時 controller 應 ignore.
std::atomic<double> g_VkFrucChainMs{0.0};

#include <SDL.h>
#include <SDL_vulkan.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <mutex>
#include <vector>

// §B-NVOF Phase 3 — NVIDIA Optical Flow SDK 5.0.7 Vulkan interface.
// Header lives in libs/windows/nvofa/include/. Loaded from system
// nvofapi64.dll at runtime via LoadLibrary; no static link required.
#include "nvOpticalFlowVulkan.h"

// §B-DUMP 2026-05-07 — stb_image_write for PNG output (diagnostic frame
// dump path). ncnn ships v1.15 in ncnn/build/native/include/.
// IMPLEMENTATION defined here to inline the impl into vkfruc.cpp's TU.
// ncnn.dll may also include the header internally but its symbols are
// not exported, so no duplicate-symbol collision.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "ncnn/stb_image_write.h"

// §B-DUMP — mkdir for dump directory tree.  Windows uses _mkdir from
// <direct.h>; POSIX uses mkdir from <sys/stat.h>.
#ifdef Q_OS_WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

// SSE2 intrinsics for renderFrameSw's YUV420P→NV12 UV-plane interleave
// fast path.  All currently-supported moonlight-qt build targets are x86
// with SSE2 available.
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#endif

// §B Phase B 重啟 — pull d3d11_4.h (via d3d11_vk_bridge.h) BEFORE the
// extern "C" block.  hwcontext_d3d11va.h includes <d3d11.h> internally,
// and d3d11.h has C++ inline operator overloads that the compiler
// refuses to compile inside extern "C" linkage (C2733 on operator==/!=).
// By pulling d3d11.h's include-guard down here first (in C++ scope), the
// later include from hwcontext_d3d11va.h is a no-op.
#ifdef Q_OS_WIN32
#include "d3d11_vk_bridge.h"
#endif

// §K.linux — VAAPI→Vulkan bridge header (Linux only).
#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)
#include "vaapi_vk_bridge.h"
#include <unistd.h>
#endif

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#ifdef Q_OS_WIN32
#include <libavutil/hwcontext_d3d11va.h>
#endif
#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)
#include <libavutil/hwcontext_vaapi.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#endif
}

// §J.3.e.2.i.3.a — FFmpeg 6.1 (LIBAVCODEC_VERSION_MAJOR=60) used a
// MESA AV1 ext name; 7.0 (61+) uses official KHR.  AVVulkanDeviceContext
// also bumped its queue-family struct shape between the two.  We
// follow PlVkRenderer's compile-time gating.
#ifndef VK_KHR_video_decode_av1
#define VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME "VK_KHR_video_decode_av1"
#endif

// Shared lock for ffmpeg vkQueueSubmit serialisation (per AVVulkanDeviceContext
// contract).  ffmpeg may submit on multiple threads; our renderFrame is
// single-threaded, but ffmpeg can submit decode work concurrently.
//
// §J.3.e.2.i.16 (v1.4.81) — Changed from std::mutex to std::recursive_mutex:
// FFmpeg 7.x bypasses lock_queue callback by using vkQueueSubmit2 (the
// callback was designed for vkQueueSubmit v1.0 and is now marked deprecated
// — see libavutil/hwcontext_vulkan.h line 178 "Deprecated: use
// VK_KHR_internally_synchronized_queues").  We inject a custom get_proc_addr
// that returns wrapping versions of vkQueueSubmit / 2 / 2KHR.  Those wrappers
// acquire this lock — but our own code ALSO acquires it before calling
// m_RtPfn.QueueSubmit, so a recursive_mutex is needed to avoid deadlock when
// our path goes through the wrapped function pointer.
static std::recursive_mutex s_VkFrucQueueLock;

// §J.3.e.2.i.10 Phase 2B step 5-6 (v1.4.56) — separate lock for the compute
// queue submit path.  v1.4.56 ships all 3 chain submits on the graphics queue
// (cmpCmd through this lock would still serialise behind s_VkFrucQueueLock),
// so this lock is effectively dormant; v1.4.57 will switch the cmpCmd submit
// to m_ComputeQueue and hold this lock instead — keeping CPU thread off
// s_VkFrucQueueLock during compute submit so the two queues don't serialise.
static std::mutex s_VkFrucComputeLock;

// §B-NVOF / §B2 UI 整合 2026-05-07 — env var 跟 settings 的 OR 合併查詢.
// env var 優先 (dev escape hatch / regression bisect)，沒設 env var 才看
// StreamingPreferences (使用者在 Settings UI 勾的). RS_D3D11 path 完全
// ignore — 兩個 helper 只在 VkFrucRenderer 內部呼叫.
static bool vkfrucWantNvOfFromUserOrEnv()
{
    // §J.3.e.2.i.44 (v1.4.108) — 顯式設 env var 一律 override prefs (dev
    // escape hatch). 未設才看 prefs (使用者 Settings checkbox).
    // Mirror v1.4.84 VIPLE_VKFRUC_DYNAMIC_TIER 用 qEnvironmentVariableIsSet
    // 的 pattern. 之前用 IntValue() != 0 沒辦法區分「未設」跟「設為 0」,
    // =0 silently no-op (對 prefs ON 的使用者沒生效).
    if (qEnvironmentVariableIsSet("VIPLE_VKFRUC_NV_OF")) {
        return qEnvironmentVariableIntValue("VIPLE_VKFRUC_NV_OF") != 0;
    }
    auto* prefs = StreamingPreferences::get();
    return prefs && prefs->vkfrucEnableNvOf;
}
static bool vkfrucWantTripleFromUserOrEnv()
{
    if (qEnvironmentVariableIntValue("VIPLE_VKFRUC_TRIPLE") != 0) return true;
    auto* prefs = StreamingPreferences::get();
    return prefs && prefs->vkfrucEnableTriple;
}
// v1.4.153 §R2-γ — 主動 vs 被動補幀模式 (Vulkan only).
static bool vkfrucWantPassiveMode()
{
    if (qEnvironmentVariableIsSet("VIPLE_VKFRUC_PASSIVE")) {
        return qEnvironmentVariableIntValue("VIPLE_VKFRUC_PASSIVE") != 0;
    }
    auto* prefs = StreamingPreferences::get();
    return prefs && prefs->vkfrucPassiveMode;
}
// §J.3.e.X Path β — env var > auto-tier (if enabled) > manual prefs > default false.
//
// §J.3.e.2.i.11 (v1.4.69) — auto-tier 啟用後 (default true)，根據
// vkfrucDetectedTier 自動決定 RIFE on/off：
//   ENTRY        → RIFE OFF (no FRUC, native present)
//   PERFORMANCE  → RIFE OFF (block-match path only, chain ~4ms)
//   BALANCED     → RIFE ON  (β.5.1 path, inferDim=128, chain ~10ms)
//   QUALITY      → RIFE ON  (β.5.1 path, inferDim=256, chain ~14ms)
// VIPLE_VKFRUC_NATIVE_RIFE=1 env 仍當 escape hatch 強制開啟 (覆寫 auto-tier).
static bool vkfrucWantNativeRifeFromUserOrEnv()
{
    if (qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_RIFE") != 0) return true;
    auto* prefs = StreamingPreferences::get();
    if (!prefs) return false;
    if (prefs->vkfrucRifeAutoTier) {
        // Auto-tier 主控：BALANCED / QUALITY → RIFE ON；其他 → OFF
        return prefs->vkfrucDetectedTier == StreamingPreferences::VGT_BALANCED
            || prefs->vkfrucDetectedTier == StreamingPreferences::VGT_QUALITY;
    }
    return prefs->vkfrucEnableNativeRife;
}
static int vkfrucNativeRifeInferDimFromUserOrEnv()
{
    int env = qEnvironmentVariableIntValue("VIPLE_VKFRUC_RIFE_INFER_DIM");
    if (env > 0) return env;
    auto* prefs = StreamingPreferences::get();
    if (!prefs) return 128;
    if (prefs->vkfrucRifeAutoTier) {
        // Auto-tier 主控：BALANCED=128 (chain ~10ms fit slot), QUALITY=256
        // (chain ~14ms 略邊緣). ENTRY/PERFORMANCE 仍給 128 即便 RIFE OFF
        // (僅在 m_RifeNativeMode=true 時才會被讀).
        switch (prefs->vkfrucDetectedTier) {
            case StreamingPreferences::VGT_QUALITY: return 256;
            case StreamingPreferences::VGT_BALANCED: return 128;
            default:                                 return 128;
        }
    }
    if (prefs->vkfrucNativeRifeInferDim > 0) return prefs->vkfrucNativeRifeInferDim;
    return 256;  // legacy default for manual mode
}

// §J.3.e.2.i.6 — process-wide ref count for ncnn::create_gpu_instance.
// Multiple VkFrucRenderer instances (test probes + real) each call create
// in createFrucComputeResources; we must call destroy ONLY when the last
// instance tears down — otherwise teardown order vs ncnn's static dtors
// causes SIGSEGV on process exit (observed in v1.3.151 dual-present test).
// PlVkRenderer pattern (plvk.cpp:158): ncnn::destroy_gpu_instance() must
// run BEFORE the renderer's VkDevice is destroyed.
static std::atomic<int> s_NcnnRefCount(0);

VkFrucRenderer::VkFrucRenderer(int pass, CompositeMode compositeMode, bool swUpload)
    : IFFmpegRenderer(RendererType::Vulkan)
    , m_Pass(pass)
    , m_CompositeMode(compositeMode)
{
    // §B Phase B 重啟 — composite mode dispatch. None goes through the
    // existing constructor body unchanged.  D3D11_HEVC / ProbeOnly are
    // handled when initialize() runs (B6 onwards) — the ctor itself just
    // records the mode so initialize() can branch.
    if (compositeMode != CompositeMode::None) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] ctor pass=%d mode=%s",
                    pass,
                    compositeMode == CompositeMode::D3D11_HEVC ? "D3D11_HEVC" :
                    compositeMode == CompositeMode::ProbeOnly  ? "ProbeOnly"  :
                    compositeMode == CompositeMode::VAAPI_VK   ? "VAAPI_VK"   :
                                                                 "?");
    }

    // §J.3.e.2.i.3.e-SW — opt into software-decode upload path when 設定
    // 是 RS_VULKAN（v1.3.175 default）或 env var 是設的（dev / probe）.
    // Bypasses FFmpeg-Vulkan hwcontext entirely (currently broken; see
    // docs/J.3.e.2.i_vulkan_native_renderer.md).
    //
    // Preference path：當使用者在 Settings dropdown 選 Vulkan 渲染器，
    // m_FrucMode / m_DualMode 自動開（受 enableFrameInterpolation 控制
    // —— 沒勾補幀就只跑 single present）.  Env-var path 留給 dev/CI
    // 測試獨立子集.
    //
    // §J.3.f integration (2026-05-04) — m_SwMode 不再因 RS_VULKAN 自動
    // 開.  HW path 經 §J.3.f rebuild FFmpeg 8.1 + extra_hw_frames=1 +
    // overlay round-2 fix 後在 4K120 + FRUC + DUAL × 3 codec 全跑得乾淨
    // (H.264 92 / HEVC 100-104 / AV1 120fps，full-power GPU)，預設 HW
    // 比預設 SW 快 ~10ms decode + 省 CPU upload 工作.  保留
    // VIPLE_VKFRUC_SW=1 作 debug override (e.g. 比較解碼品質 / HW
    // driver broken 時 fallback).
    auto* prefs = StreamingPreferences::get(nullptr);
    bool prefsWantVulkan = prefs && prefs->rendererSelection == StreamingPreferences::RS_VULKAN;
    // §VR：VR session 不做 FRUC（幀與 0x81 pose 一一對應）
    bool prefsWantInterp = prefs && prefs->enableFrameInterpolation
                           && !(LiGetVrFlags() & VIPLE_VR_SF_ENABLED);
    // §FLAT-FRUC-SRV（2026-12-01）：Linux 端選了「主機協力」補幀時，即使 rendererSelection 是 RS_AUTO 也走 VkFrucRenderer
    const bool prefsWantSrvAssist = prefsWantInterp && prefs &&
        (prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST ||
         prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL);
#if !defined(Q_OS_WIN32)
    const bool srvAssistRoute = prefsWantSrvAssist;
#else
    const bool srvAssistRoute = false;
#endif
    // §B-DUMP — VIPLE_VKFRUC_DUMP_DIR implicitly enables FRUC + DUAL so the
    // dump path actually has interp frames to capture.  Without this, dump
    // wouldn't activate when user only sets DUMP_DIR (their RS_D3D11 default
    // disables FRUC, so m_FrucMode=false → createFrucComputeResources never
    // called → initFrameDump never called → no captures).
    bool envDumpDir = !qgetenv("VIPLE_VKFRUC_DUMP_DIR").isEmpty();
    // §FLAT-FRUC-SRV（2026-12-02）：server 協力的 Linux 後端由 ffmpeg.cpp
    // 直接指定 swUpload，避免依賴 VIPLE_VKFRUC_SW。Vulkan 硬解目前在
    // NVIDIA 驅動上會在 QueueSubmit2 崩潰，這條路徑固定走 CPU 解碼上傳。
    m_SwMode   = swUpload || qEnvironmentVariableIntValue("VIPLE_VKFRUC_SW") != 0 || envDumpDir;
    m_FrucMode = qEnvironmentVariableIntValue("VIPLE_VKFRUC_FRUC") != 0 || ((prefsWantVulkan || srvAssistRoute) && prefsWantInterp) || envDumpDir;
    m_DualMode = qEnvironmentVariableIntValue("VIPLE_VKFRUC_DUAL") != 0 || ((prefsWantVulkan || srvAssistRoute) && prefsWantInterp) || envDumpDir;
    // §J.3.e.2.i.8 Phase 3d.4i — diagnostic override: forces FRUC + dual mode
    // OFF so we can isolate whether the AV1 grey-green flicker comes from the
    // decode path or the FRUC interpolation/dual-present blending path.
    if (qEnvironmentVariableIntValue("VIPLE_VKFRUC_NO_FRUC") != 0) {
        m_FrucMode = false;
        m_DualMode = false;
    }
    // §J.3.e.2.i.8 Phase 1.5c — when running in ONLY mode (Pacer driven by
    // synth AVFrame from native decode, no FFmpeg avcodec_send_packet),
    // force FRUC + dual mode OFF.  Phase 2.5's graphics-queue image→buffer
    // copy of m_SwUploadImage races against the previous frame's fragment-
    // shader sample on cross-cmd-buf submissions when ONLY's high
    // submission rate (= network packet rate) is reached → DEVICE_LOST in
    // ~3 frames on NV 596.84 (v1.3.278 testing).  Until Phase 2.5
    // architectural fix moves the copy to the decode queue, ONLY mode is
    // exclusive of FRUC.  User can still get FRUC via PARALLEL mode (slower
    // FFmpeg-bound but FRUC works).  Allow override for forensics via
    // VIPLE_VKFRUC_ONLY_FORCE_FRUC=1 (testing-only — expect crash).
    // §J.3.e.2.i.8 Phase 1.7e — env name renamed to *_DANGEROUS so a stale
    // `setx VIPLE_VKFRUC_NATIVE_DECODE_ONLY=1` from prior debug sessions
    // doesn't silently flip into the known-broken NVDEC-fault path.
    static const bool s_onlyMode =
        qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_DECODE_ONLY_DANGEROUS") != 0;
    static const bool s_onlyForceFruc =
        qEnvironmentVariableIntValue("VIPLE_VKFRUC_ONLY_FORCE_FRUC") != 0;
    if (s_onlyMode && (m_FrucMode || m_DualMode) && !s_onlyForceFruc) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.5c — ONLY mode active, "
                    "auto-disabling FRUC + dual-present (Phase 2.5 image→buffer "
                    "copy collides with high-rate submissions → DEVICE_LOST). "
                    "Set VIPLE_VKFRUC_ONLY_FORCE_FRUC=1 to override (debug).");
        m_FrucMode = false;
        m_DualMode = false;
    }
    // §J.3.e.2.i.7 HW path：§J.3.f (2026-05-04) 後 HW 是預設，m_SwMode
    // 只在 VIPLE_VKFRUC_SW=1（dev debug）或 DUMP_DIR 模式下才 true。
    // §B2 2026-05-06 — TRIPLE 60→180 mode opt-in via env var or user pref.
    m_TripleMode = m_DualMode && m_FrucMode && vkfrucWantTripleFromUserOrEnv();

    // v1.4.153 §R2-γ-4 — passive mode 強制 m_TripleMode=true (swapchain alloc max).
    // m_EffectiveRatio 初始 1 (pass-through 不補幀), runtime 由 ffmpeg.cpp 升 2/3.
    m_PassiveMode = m_FrucMode && m_DualMode && vkfrucWantPassiveMode();
    if (m_PassiveMode) {
        m_TripleMode = true;  // 強制 swapchain 預配 5 image 給 runtime triple
        m_EffectiveRatio.store(1, std::memory_order_release);
    } else {
        // ACTIVE: 初始 ratio = m_TripleMode ? 3 : 2.
        m_EffectiveRatio.store(m_TripleMode ? 3 : (m_DualMode ? 2 : 1),
                               std::memory_order_release);
    }

    // §J.3.e.X Path β — native RIFE Vulkan integration.  Reads env var
    // OR prefs (env wins).  Default OFF (opt-in beta — known 30-60s
    // device-lost crash on RTX 3060 + NV 596.144 driver, root cause needs
    // Nsight Graphics analysis).
    if (m_FrucMode && srvAssistRoute) {
        if (FlatMv::expected()) {
            m_SrvAssistRequested = true;
            m_SrvExtrap = (prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL);
            m_TripleMode = false;
            m_PassiveMode = false;
            m_EffectiveRatio.store(2, std::memory_order_release);
        } else {
            m_SrvWantFallbackLog = true;
        }
    }
    m_RifeNativeMode = m_SrvAssistRequested ? false : vkfrucWantNativeRifeFromUserOrEnv();
    // §J.3.e.X Path β.5 — flow-extraction + native-res warp.  Always ON.
    m_Beta5Enabled = true;
    if (m_RifeNativeMode && !m_FrucMode) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] VIPLE_VKFRUC_NATIVE_RIFE=1 requires FRUC; ignoring");
        m_RifeNativeMode = false;
    }
    // §J.3.e.2.i.10c (2026-05-09) Phase β.9 — TRIPLE + Native RIFE 互斥鎖
    // 解除.  原 β.1/β.2 限制是因為當時 chain 14ms × 2 = 28ms > 60fps slot
    // 16.7ms 不 fit；β.5.2 + 4Y.7 + bicubic 後 chain @ 128 dim ≈ 10ms × 2 =
    // 20ms 仍超 16.7ms 但接近，搭 user UI fps=120 (server 60) + small dim
    // 可勉強進 budget.  使用者承擔效能風險，不再 force off.
    if (m_RifeNativeMode && m_TripleMode) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β9] TRIPLE + Native RIFE coexisting — chain "
            "runs RIFE inference twice per server frame (t=1/3 + t=2/3).  "
            "Recommended: inferDim=128 + UI fps=120 (server 60).");
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2 ctor (pass=%d, swMode=%d, frucMode=%d, dualMode=%d, tripleMode=%d, rifeNative=%d, passive=%d, effRatio=%d, prefs=%s)",
                pass, m_SwMode ? 1 : 0, m_FrucMode ? 1 : 0, m_DualMode ? 1 : 0,
                m_TripleMode ? 1 : 0, m_RifeNativeMode ? 1 : 0,
                m_PassiveMode ? 1 : 0,
                m_EffectiveRatio.load(std::memory_order_relaxed),
                prefsWantVulkan ? "RS_VULKAN" : "n/a");
}

// §J.3.e.2.i.3.e-SW — declare NV12 as preferred so FFmpeg get_format()
// picks software NV12 output when our renderer is selected via the
// software cascade.  In Vulkan-hwaccel mode (m_SwMode=false), we don't
// participate in the software cascade — return base default (will be
// ignored anyway because Vulkan path goes through createHwAccelRenderer).
AVPixelFormat VkFrucRenderer::getPreferredPixelFormat(int videoFormat)
{
    // §B Phase B 重啟 — composite path 用 D3D11VA HW decode, ffmpeg 把
    // frames 寫進 ID3D11Texture2D array, AV_PIX_FMT_D3D11 是慣例 hwfmt.
    if (m_CompositeMode == CompositeMode::D3D11_HEVC) {
        (void)videoFormat;
        return AV_PIX_FMT_D3D11;
    }
    // §K.linux — composite path 用 VAAPI HW decode.
    if (m_CompositeMode == CompositeMode::VAAPI_VK) {
        (void)videoFormat;
        return AV_PIX_FMT_VAAPI;
    }
    if (m_SwMode) {
        // FFmpeg software h264 / hevc / av1 decoders default to YUV420P
        // (3 planes: Y + U + V).  We accept both YUV420P and NV12 in
        // renderFrameSw() and re-pack into our NV12 multi-plane VkImage.
        return AV_PIX_FMT_YUV420P;
    }
    // §J.3.e.2.i.7 HW path: 告訴 FFmpeg get_format() 走 Vulkan HW decode
    // (AVVkFrame).  之前 v1.3.123-136 沒回這個 → FFmpeg 走 yuv420p CPU
    // path 反而 cascade 出問題.  m_SwMode=false 時必須 return AV_PIX_FMT_VULKAN.
    (void)videoFormat;
    return AV_PIX_FMT_VULKAN;
}

// §GPU-PICK-COMPOSITOR：問 X server（XWayland 也算）它用哪個 DRM 裝置繪圖，回傳裝置的 major:minor。
// 用 dlopen 取 libxcb／libxcb-dri3，不增加連結相依；問不到（沒有 X、沒有 DRI3、函式庫不在）就回 false。
static bool viple_query_x_render_device(unsigned* outMajor, unsigned* outMinor)
{
#if defined(__linux__) && !defined(__ANDROID__)
    struct XcbScreenIter { void* data; int rem; int index; };
    struct XcbCookie { unsigned int sequence; };
    void* xcb = dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
    void* dri3 = xcb ? dlopen("libxcb-dri3.so.0", RTLD_NOW | RTLD_LOCAL) : nullptr;
    bool ok = false;
    if (xcb && dri3) {
        auto fConnect = (void* (*)(const char*, int*))dlsym(xcb, "xcb_connect");
        auto fHasError = (int (*)(void*))dlsym(xcb, "xcb_connection_has_error");
        auto fDisconnect = (void (*)(void*))dlsym(xcb, "xcb_disconnect");
        auto fGetSetup = (const void* (*)(void*))dlsym(xcb, "xcb_get_setup");
        auto fRoots = (XcbScreenIter (*)(const void*))dlsym(xcb, "xcb_setup_roots_iterator");
        auto fOpen = (XcbCookie (*)(void*, uint32_t, uint32_t))dlsym(dri3, "xcb_dri3_open");
        auto fOpenReply = (void* (*)(void*, XcbCookie, void**))dlsym(dri3, "xcb_dri3_open_reply");
        auto fOpenFds = (int* (*)(void*, void*))dlsym(dri3, "xcb_dri3_open_reply_fds");
        if (fConnect && fHasError && fDisconnect && fGetSetup && fRoots && fOpen && fOpenReply && fOpenFds) {
            void* conn = fConnect(nullptr, nullptr);
            if (conn && !fHasError(conn)) {
                XcbScreenIter it = fRoots(fGetSetup(conn));
                if (it.data && it.rem > 0) {
                    const uint32_t root = *(const uint32_t*)it.data;  // xcb_screen_t 的第一個欄位是 root
                    void* reply = fOpenReply(conn, fOpen(conn, root, 0), nullptr);
                    if (reply) {
                        // 回覆結構的第 2 個位元組是 nfd；沒有附 fd 時 fds 指到回覆之後的記憶體，不可以讀
                        const bool hasFd = ((const uint8_t*)reply)[1] >= 1;
                        int* fds = hasFd ? fOpenFds(conn, reply) : nullptr;
                        if (fds && fds[0] >= 0) {
                            struct stat st;
                            if (fstat(fds[0], &st) == 0 && S_ISCHR(st.st_mode)) {
                                *outMajor = major(st.st_rdev);
                                *outMinor = minor(st.st_rdev);
                                ok = true;
                            }
                            close(fds[0]);
                        }
                        free(reply);
                    }
                }
            }
            if (conn) fDisconnect(conn);
        }
    }
    if (dri3) dlclose(dri3);
    if (xcb) dlclose(xcb);
    return ok;
#else
    (void)outMajor; (void)outMinor;
    return false;
#endif
}

bool VkFrucRenderer::isPixelFormatSupported(int videoFormat, AVPixelFormat pixelFormat)
{
    // §B Phase B 重啟 — composite path 只接 D3D11 hwfmt.
    if (m_CompositeMode == CompositeMode::D3D11_HEVC) {
        (void)videoFormat;
        return pixelFormat == AV_PIX_FMT_D3D11;
    }
    // §K.linux — composite path 只接 VAAPI hwfmt.
    if (m_CompositeMode == CompositeMode::VAAPI_VK) {
        (void)videoFormat;
        return pixelFormat == AV_PIX_FMT_VAAPI;
    }
    if (m_SwMode) {
        return pixelFormat == AV_PIX_FMT_YUV420P || pixelFormat == AV_PIX_FMT_NV12;
    }
    // §J.3.e.2.i.7 HW path
    (void)videoFormat;
    return pixelFormat == AV_PIX_FMT_VULKAN;
}

// v1.4.168 §R2-η-2 — return the swapchain target display's refresh rate
// (Hz).  ffmpeg.cpp's PASSIVE-mode ratio controller reads this so a 2x /
// 3x bump that would land target_fps above display_Hz (e.g. server
// 180fps × 2 = 360fps on a 180Hz panel — exactly what trashed perf in
// the v1.4.167 log, T5→T0 within ~3s) gets refused.
int VkFrucRenderer::getRendererDisplayHz() const
{
    if (!m_Window) {
        return 0;
    }
    return StreamUtils::getDisplayRefreshRate(m_Window);
}

VkFrucRenderer::~VkFrucRenderer()
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2 dtor");
    // §REVIEW-1215 R067：不修——teardownCompositeVAAPI() 在 wait idle 之前就銷毀匯入的影像（最後一幀的 GPU 工作可能還在讀）。
    // 在這裡先停 NVOF worker 再等 GPU 閒置會改變結束時的順序，這條路徑有退出卡住的前科（v1.4.112），沒有在 Linux 實機驗過不動。
    // §B Phase B 重啟 — tear down composite resources BEFORE the main
    // teardown() so the bridge can drop its imported VkImages while the
    // VkDevice is still alive (teardown destroys the VkDevice).
    teardownCompositeD3D11();
#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)
    teardownCompositeVAAPI();
#endif
    teardown();  // §REVIEW-1207：m_HwDeviceCtx 在 teardown 裡、vkDestroyDevice 之前就釋放
}

// AVVulkanDeviceContext lock_queue / unlock_queue callbacks.  ffmpeg
// uses these to serialise vkQueueSubmit calls on shared queues.  We
// only have one graphics queue family so a single mutex suffices.
void VkFrucRenderer::lockQueueStub(struct AVHWDeviceContext*, uint32_t, uint32_t)
{
    s_VkFrucQueueLock.lock();
}
void VkFrucRenderer::unlockQueueStub(struct AVHWDeviceContext*, uint32_t, uint32_t)
{
    s_VkFrucQueueLock.unlock();
}

// §J.3.e.2.i.16 (v1.4.81) — vkQueueSubmit2 lock injection.
//
// FFmpeg 7.x's hwcontext_vulkan uses vkQueueSubmit2 internally for Vulkan
// Video decode submission, but the deprecated lock_queue callback (above)
// only gets called around vkQueueSubmit v1.0 paths.  Result: FFmpeg's
// decode thread submits to the same VkQueue as our render thread without
// sync, triggering "[VVL] UNASSIGNED-Threading-MultipleThreads-Write"
// violations.  Race manifests under heavier compute pressure as fps→1.
//
// Fix: pass a custom get_proc_addr to FFmpeg via AVVulkanDeviceContext
// that returns OUR wrapping versions of vkQueueSubmit / 2 / 2KHR which
// acquire s_VkFrucQueueLock before dispatching to the real driver.
// s_VkFrucQueueLock is std::recursive_mutex to handle the case where our
// own code (which already locks manually) ends up calling a wrapped PFN.

static PFN_vkGetInstanceProcAddr s_RealGetInstanceProcAddr  = nullptr;
static PFN_vkGetDeviceProcAddr   s_RealGetDeviceProcAddr    = nullptr;
static PFN_vkQueueSubmit         s_RealQueueSubmit          = nullptr;
static PFN_vkQueueSubmit2        s_RealQueueSubmit2         = nullptr;
static PFN_vkQueueSubmit2KHR     s_RealQueueSubmit2KHR      = nullptr;
// §J.3.e.2.i.18 (v1.4.82) — Vulkan spec requires ALL VkQueue operations
// externally synchronised, not just Submit.  Wrap Present + WaitIdle too.
static PFN_vkQueuePresentKHR     s_RealQueuePresentKHR      = nullptr;
static PFN_vkQueueWaitIdle       s_RealQueueWaitIdle        = nullptr;
static PFN_vkQueueBindSparse     s_RealQueueBindSparse      = nullptr;

static VKAPI_ATTR VkResult VKAPI_CALL vkfrucWrappedQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence)
{
    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
    if (!s_RealQueueSubmit) return VK_ERROR_INITIALIZATION_FAILED;
    return s_RealQueueSubmit(queue, submitCount, pSubmits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL vkfrucWrappedQueueSubmit2(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence)
{
    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
    if (!s_RealQueueSubmit2) return VK_ERROR_INITIALIZATION_FAILED;
    return s_RealQueueSubmit2(queue, submitCount, pSubmits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL vkfrucWrappedQueueSubmit2KHR(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2KHR* pSubmits, VkFence fence)
{
    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
    if (!s_RealQueueSubmit2KHR) return VK_ERROR_INITIALIZATION_FAILED;
    return s_RealQueueSubmit2KHR(queue, submitCount, pSubmits, fence);
}

// §J.3.e.2.i.18 (v1.4.82) — Wrap remaining VkQueue ops to fully satisfy
// "VkQueue externally synchronised" Vulkan spec requirement.
static VKAPI_ATTR VkResult VKAPI_CALL vkfrucWrappedQueuePresentKHR(
    VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
    if (!s_RealQueuePresentKHR) return VK_ERROR_INITIALIZATION_FAILED;
    return s_RealQueuePresentKHR(queue, pPresentInfo);
}
static VKAPI_ATTR VkResult VKAPI_CALL vkfrucWrappedQueueWaitIdle(VkQueue queue)
{
    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
    if (!s_RealQueueWaitIdle) return VK_ERROR_INITIALIZATION_FAILED;
    return s_RealQueueWaitIdle(queue);
}
static VKAPI_ATTR VkResult VKAPI_CALL vkfrucWrappedQueueBindSparse(
    VkQueue queue, uint32_t bindInfoCount, const VkBindSparseInfo* pBindInfo, VkFence fence)
{
    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
    if (!s_RealQueueBindSparse) return VK_ERROR_INITIALIZATION_FAILED;
    return s_RealQueueBindSparse(queue, bindInfoCount, pBindInfo, fence);
}

// §V1 2026-12-02 — 不要跨 VkDevice 快取 device-level 進入點.
//
// 舊寫法（VKFRUC_PROC_WRAP_CACHE）在第一次查詢時把
// vkGetDeviceProcAddr(device, …) 的結果存進行程層級 static，之後永不更新.
// 那是「該 VkDevice 專屬」的指標（Mesa/RADV 的 dispatch stub 就是），
// 測試/probe 用的 VkDevice 銷毀後再開正式 device（每場串流、換解析度、
// 重試都會）就會呼叫到已釋放的進入點.  NVIDIA 的 device-proc 剛好對所有
// device 回同一個 wrapper，所以 NV 上不一定馬上看得到；Mesa 上則可能是
// use-after-free.
//
// 現在改成在 prepareDecoderContext 用 vkGetInstanceProcAddr(instance, …)
// 解析 loader trampoline.  Spec 保證 instance 版對「該 instance 建立的任何
// device」都有效，loader 會依 queue 的 dispatch table 轉送，因此不受
// VkDevice 銷毀影響.  真的拿不到（理論上不會）才在呼叫端回錯誤，不呼叫
// NULL.
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkfrucWrappedGetDeviceProcAddr(
    VkDevice device, const char* pName)
{
    if (pName != nullptr) {
        if (strcmp(pName, "vkQueueSubmit") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueSubmit);
        }
        if (strcmp(pName, "vkQueueSubmit2") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueSubmit2);
        }
        if (strcmp(pName, "vkQueueSubmit2KHR") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueSubmit2KHR);
        }
        if (strcmp(pName, "vkQueuePresentKHR") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueuePresentKHR);
        }
        if (strcmp(pName, "vkQueueWaitIdle") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueWaitIdle);
        }
        if (strcmp(pName, "vkQueueBindSparse") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueBindSparse);
        }
    }
    return s_RealGetDeviceProcAddr ? s_RealGetDeviceProcAddr(device, pName) : nullptr;
}

PFN_vkVoidFunction VkFrucRenderer::wrappedGetInstanceProcAddr(VkInstance instance, const char* pName)
{
    if (!s_RealGetInstanceProcAddr) {
        // Should never happen — we set s_RealGetInstanceProcAddr in
        // prepareDecoderContext before assigning this wrapper.
        return nullptr;
    }
    if (pName != nullptr) {
        // §J.3.e.2.i.16 (v1.4.81) — FFmpeg + libplacebo use vkGetDeviceProcAddr
        // for device-level functions (including vkQueueSubmit family).  Hand
        // them our wrapping version so submits get serialised.
        if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedGetDeviceProcAddr);
        }
        // §V1 — 這裡也直接回 wrapper；真正的進入點已由 prepareDecoderContext
        // 以 instance trampoline 解析（s_RealGetInstanceProcAddr / s_Real*）.
        if (strcmp(pName, "vkQueueSubmit") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueSubmit);
        }
        if (strcmp(pName, "vkQueueSubmit2") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueSubmit2);
        }
        if (strcmp(pName, "vkQueueSubmit2KHR") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueSubmit2KHR);
        }
        if (strcmp(pName, "vkQueuePresentKHR") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueuePresentKHR);
        }
        if (strcmp(pName, "vkQueueWaitIdle") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueWaitIdle);
        }
        if (strcmp(pName, "vkQueueBindSparse") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&vkfrucWrappedQueueBindSparse);
        }
    }
    return s_RealGetInstanceProcAddr(instance, pName);
}

// §J.3.e.2.i — FRUC status getters 給 perf overlay (ffmpeg.cpp:1073-1107) 跟
// Pacer::renderFrame (pacer.cpp:348) 用.  D3D11VARenderer 對應在
// d3d11va.cpp:2306-2322.  VkFruc 的 FRUC 走 native Vulkan compute (ME→
// median→warp) + dual-present，所以判斷條件是 m_FrucMode + m_FrucReady +
// m_DualMode 三者皆 true.  m_FRUCPaused 由 base class 提供 (renderer.h:310)，
// Ctrl+Alt+Shift+F 切換；renderFrameSw 一開頭快照成 frucPausedThisFrame，
// 跳過 dual-acquire + interp render pass + FRUC compute chain (5 sites).
bool VkFrucRenderer::isFRUCActive() const
{
    return m_FrucMode && m_FrucReady && m_DualMode;
}

bool VkFrucRenderer::lastFrameHadFRUCInterp() const
{
    // §J.3.e.2.i.60 (v1.4.127) — T-1 (DISABLED tier) 算 FRUC-paused 同效果.
    // Session / Pacer 看這個決定 effectiveFps; T-1 沒 interp 就照 server fps.
    //
    // v1.4.158 §R2-η: 加 m_EffectiveRatio >= 2 check. 被動模式 ratio=1x
    // (pass-through, 沒 dual/triple present) 不算 interp; ratio=2x/3x 才算.
    // 主動模式 effRatio 在 ctor 設成 2/3 不變, 行為等同舊邏輯.
    return m_FrucMode && m_FrucReady && m_DualMode
        && !m_FRUCPaused.load()
        && m_CurrentTier.load(std::memory_order_relaxed) != (int)VkFrucTier::DISABLED
        && m_EffectiveRatio.load(std::memory_order_acquire) >= 2;
}

// §B2 2026-05-06 — TRIPLE 60→180 推 2 張 interp/server frame，
// pacer.cpp:349 累加 frucInterpolatedFrames 要 +2 才符合 effectiveFps 計算.
// v1.4.158 §R2-η: 用 m_EffectiveRatio (runtime) 取代 m_TripleMode (ctor flag).
// 被動模式 m_TripleMode 強制 true 給 swapchain alloc, 但 ratio 仍可動態變
// 1/2/3 — count 必須跟 runtime ratio 一致, 不能看 ctor flag.
int VkFrucRenderer::lastFrameInterpolatedCount() const
{
    if (!lastFrameHadFRUCInterp()) return 0;
    const int eff = m_EffectiveRatio.load(std::memory_order_acquire);
    return (eff == 3) ? 2 : 1;  // 2x → 1 interp, 3x → 2 interp
}

const char* VkFrucRenderer::getUpscalerName() const
{
    // §UPSCALE-AUTO：由 Selector 回報實際選到的檔位與量到的成本。
    if (!m_UpscaleActive.load(std::memory_order_relaxed)) {
        return "bilinear";
    }
    return m_AutoUpscale.displayText();
}

const char* VkFrucRenderer::getFRUCBackendName() const
{
    if (m_SrvAssistActive) {
        return m_SrvExtrap ? "Server-assisted (extrapolate)" : "Server-assisted (interpolate)";
    }
    // §FRUC-XPLAT 2026-06-17 — report the ACTUAL interpolation method, not the
    // generic renderer name. The old "Vulkan compute" string hid whether NVOF /
    // RIFE / block-match was live, which made every diagnosis ambiguous. Derive
    // from the current tier (T3+ = RIFE, T2 = NVOF, T1/T0 = block-match) + the
    // runtime ready flags.
    const auto cfg = tierConfig((VkFrucTier)m_CurrentTier.load(std::memory_order_relaxed));
    if (cfg.useRife && m_RifeNativeReady) {
        return (m_RifeNativeInferW >= 256) ? "VkFruc-RIFE@256" : "VkFruc-RIFE@128";
    }
    if (cfg.useNvOf && m_NvOfReady.load(std::memory_order_relaxed)) {
        return "VkFruc-NVOF(HW flow)";
    }
    return "VkFruc-block-match";
}

// VipleStream: Ctrl+Alt+Shift+F hotkey 翻轉 m_FRUCPaused，下一幀
// renderFrameSw 快照後跳過 dual-present + FRUC compute.  Server FPS 在
// Session::toggleFRUC (session.cpp:1604) 讀回 m_FRUCPaused 後決定全速還
// 是減半發送.  D3D11VARenderer 對應 d3d11va.cpp:2324.
void VkFrucRenderer::toggleFRUC()
{
    bool paused = !m_FRUCPaused.load();
    m_FRUCPaused.store(paused);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] FRUC %s via hotkey", paused ? "PAUSED" : "RESUMED");
}

// §P2-A: Device Lost teardown bypass helper.
// 在 m_DeviceLost 已 set 的情況下跳過 vkDeviceWaitIdle，避免 GPU TDR 後
// 主執行緒永久 hang。callsite 字串用於 log 定位。
// 為什麼不用 function pointer hijack：libplacebo 內部也呼叫 vkDeviceWaitIdle，
// 攔截全域會破壞它的 cleanup，選擇只改 vkfruc 自身的 callsite。
static void waitDeviceIdleSafe(VkDevice device,
                                PFN_vkGetDeviceProcAddr pfnGetDevPa,
                                const std::atomic<bool>& deviceLost,
                                const char* callsite)
{
    if (deviceLost.load(std::memory_order_acquire)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TEARDOWN] %s: skip vkDeviceWaitIdle — m_DeviceLost set",
            callsite);
        return;
    }
    auto pfn = (PFN_vkDeviceWaitIdle)pfnGetDevPa(device, "vkDeviceWaitIdle");
    if (pfn) pfn(device);
}

void VkFrucRenderer::teardown()
{
    // §J.3.e.2.i.50 (v1.4.114) — teardown diagnostic log: 標記每個 destroy
    // 函式進入點 + vkDeviceWaitIdle 計時, 為 v1.4.112 quit-hang regression
    // 找確切位置. 下次再現 quit hang 時 grep [VIPLE-VKFRUC-TEARDOWN]
    // 看哪個 step 卡住.
    using TdClock = std::chrono::steady_clock;
    auto tdStart = TdClock::now();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] enter");
    auto tdMs = [&]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            TdClock::now() - tdStart).count();
    };

    // §J.3.e.2.i.3.e — drain GPU first.  Pending submits may still hold
    // image views / descriptor sets / cmd buffers; if we destroy them
    // mid-flight the driver will explode (or silently corrupt).
    // §REVIEW-1215 R067：不修——NVOF worker 要到 destroyOpticalFlowSession() 才停，wait idle 之後它還可能再送一筆工作。
    // 提前停會改變結束時的順序（見解構子的說明），沒有實機驗過不動。
    if (m_Device != VK_NULL_HANDLE && m_pfnGetInstanceProcAddr) {
        auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        if (pfnGetDevPa) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TEARDOWN] vkDeviceWaitIdle start (t+%lldms)", (long long)tdMs());
            waitDeviceIdleSafe(m_Device, pfnGetDevPa, m_DeviceLost, "teardown");
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TEARDOWN] vkDeviceWaitIdle done (t+%lldms)", (long long)tdMs());
        }
    }

    // Order: device-owned objects (descriptor pool → in-flight ring →
    // pipelines → render-pass → layouts → sampler) → swapchain → device
    // → surface → instance.  Pipelines reference render pass + descriptor
    // set layout, so they go first; sampler-conversion holds the
    // immutable sampler used in descriptor set layout, so layouts go
    // before the sampler.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyNvVideoParser (t+%lldms)", (long long)tdMs());
    destroyNvVideoParser();         // §J.3.e.2.i.8 native VK decode parser
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyDecodeCommandResources (t+%lldms)", (long long)tdMs());
    destroyDecodeCommandResources(); // §J.3.e.2.i.8 Phase 1.3c decode cmd
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyVideoSession (t+%lldms)", (long long)tdMs());
    destroyVideoSession();          // §J.3.e.2.i.8 native VK decode
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyOverlayResources (t+%lldms)", (long long)tdMs());
    destroyOverlayResources();      // §J.3.e.2.i overlay
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyInterpGraphicsPipeline (t+%lldms)", (long long)tdMs());
    destroyInterpGraphicsPipeline(); // §J.3.e.2.i.4.2
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyFrucComputeResources (含 destroyOpticalFlowSession) (t+%lldms)", (long long)tdMs());
    destroyFrucComputeResources(); // §J.3.e.2.i.4
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroySwUploadResources (t+%lldms)", (long long)tdMs());
    destroySwUploadResources();   // §J.3.e.2.i.3.e-SW
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] unloadNvOfApi (t+%lldms)", (long long)tdMs());
    unloadNvOfApi();              // §B-NVOF Phase 3 — release nvofapi64.dll handle
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyDescriptorPool (t+%lldms)", (long long)tdMs());
    destroyDescriptorPool();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyInFlightRing (t+%lldms)", (long long)tdMs());
    destroyInFlightRing();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyGraphicsPipeline (t+%lldms)", (long long)tdMs());
    destroyGraphicsPipeline();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyRenderPassAndFramebuffers (t+%lldms)", (long long)tdMs());
    destroyRenderPassAndFramebuffers();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroyYcbcrSamplerAndLayouts (t+%lldms)", (long long)tdMs());
    destroyYcbcrSamplerAndLayouts();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] destroySwapchain (t+%lldms)", (long long)tdMs());
    destroySwapchain();
    // §REVIEW-1203 #39：§UPSCALE-AUTO 的放大量測 query pool 不屬於 FRUC（沒開補幀也會建），
    // destroyFrucComputeResources() 在 FRUC 沒就緒時會提前 return，所以在這裡、vkDestroyDevice 之前銷毀。
    if (m_Device != VK_NULL_HANDLE && m_UpsTimerPool != VK_NULL_HANDLE && m_pfnGetInstanceProcAddr) {
        auto upsDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr");
        auto pfnDestroyUpsPool = upsDevPa ? (PFN_vkDestroyQueryPool)upsDevPa(m_Device, "vkDestroyQueryPool") : nullptr;
        if (pfnDestroyUpsPool) {
            pfnDestroyUpsPool(m_Device, m_UpsTimerPool, nullptr);
        }
    }
    m_UpsTimerPool = VK_NULL_HANDLE;
    m_UpsTimerReady = false;
    m_UpsTimerResetThisFrame = false;
    m_UpsTimerIndex = 0;
    for (int i = 0; i < 4; ++i) {
        m_UpsTimerActiveSlot[i] = false;
        m_UpsTimerCount[i] = 0;
        m_UpsTimerTier[i] = -1;
    }
    // §REVIEW-1207：FFmpeg 的 Vulkan device context 釋放時還會用 VkDevice（ff_vk_uninit 等），
    // 要在 vkDestroyDevice 之前；原本在解構子 teardown() 之後才 unref（上游 PlVkRenderer 也是先釋放它）
    if (m_HwDeviceCtx != nullptr) {
        av_buffer_unref(&m_HwDeviceCtx);
        m_HwDeviceCtx = nullptr;
    }
    if (m_Device != VK_NULL_HANDLE && m_pfnDestroyDevice) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] vkDestroyDevice start (t+%lldms)", (long long)tdMs());
        m_pfnDestroyDevice(m_Device, nullptr);
        m_Device = VK_NULL_HANDLE;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-TEARDOWN] vkDestroyDevice done (t+%lldms)", (long long)tdMs());
    }
    if (m_Surface != VK_NULL_HANDLE && m_pfnDestroySurfaceKHR) {
        m_pfnDestroySurfaceKHR(m_Instance, m_Surface, nullptr);
        m_Surface = VK_NULL_HANDLE;
    }
    if (m_DebugMessenger != VK_NULL_HANDLE && m_Instance != VK_NULL_HANDLE && m_pfnGetInstanceProcAddr) {
        auto pfn = (PFN_vkDestroyDebugUtilsMessengerEXT)m_pfnGetInstanceProcAddr(
            m_Instance, "vkDestroyDebugUtilsMessengerEXT");
        if (pfn) pfn(m_Instance, m_DebugMessenger, nullptr);
        m_DebugMessenger = VK_NULL_HANDLE;
    }
    if (m_Instance != VK_NULL_HANDLE && m_pfnDestroyInstance) {
        m_pfnDestroyInstance(m_Instance, nullptr);
        m_Instance = VK_NULL_HANDLE;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-TEARDOWN] exit (total t+%lldms)", (long long)tdMs());
}

bool VkFrucRenderer::createInstanceAndSurface(SDL_Window* window)
{
    // §J.3.e.2.i.8 Phase 1.6 — enable Nsight Aftermath GPU crash dump
    // collection BEFORE we create the Vulkan instance/device.  Idempotent;
    // first call wins, subsequent calls are no-ops.  When the device goes
    // into VK_ERROR_DEVICE_LOST (NV TDR / driver fault), Aftermath writes
    // a `.nv-gpudmp` to %TEMP% so we can post-mortem load in Nsight Graphics
    // and see which cmd buffer / which dispatch tipped the GPU over.  No-op
    // if SDK not compiled in (release builds without 3rdparty/aftermath_sdk
    // present remain SDK-free).  Only meaningful on NVIDIA cards.
    VipleAftermath::Ensure();

    m_pfnGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    if (!m_pfnGetInstanceProcAddr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 SDL_Vulkan_GetVkGetInstanceProcAddr failed: %s",
                     SDL_GetError());
        return false;
    }

    auto pfnCreateInstance =
        (PFN_vkCreateInstance)m_pfnGetInstanceProcAddr(nullptr, "vkCreateInstance");
    if (!pfnCreateInstance) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 getProc(vkCreateInstance) NULL");
        return false;
    }

    unsigned int extCount = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(window, &extCount, nullptr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 SDL_Vulkan_GetInstanceExtensions #1: %s",
                     SDL_GetError());
        return false;
    }
    std::vector<const char*> exts(extCount);
    if (!SDL_Vulkan_GetInstanceExtensions(window, &extCount, exts.data())) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 SDL_Vulkan_GetInstanceExtensions #2: %s",
                     SDL_GetError());
        return false;
    }

    // §J.3.e.2.i.8 Phase 1.3d.2 debug — opt-in VK_EXT_debug_utils so validation
    // layer messages route through SDL_Log into our log file.  Gated on
    // VIPLE_VKFRUC_VULKAN_DEBUG=1 so production builds stay extension-minimal.
    bool wantDebugUtils = qEnvironmentVariableIntValue("VIPLE_VKFRUC_VULKAN_DEBUG") != 0;
    if (wantDebugUtils) {
        // Verify the extension is exposed by the loader before requesting it
        // (would fail vkCreateInstance with VK_ERROR_EXTENSION_NOT_PRESENT
        // otherwise).
        auto pfnEnumExt = (PFN_vkEnumerateInstanceExtensionProperties)m_pfnGetInstanceProcAddr(
            nullptr, "vkEnumerateInstanceExtensionProperties");
        bool dbgUtilsAvail = false;
        if (pfnEnumExt) {
            uint32_t propCount = 0;
            pfnEnumExt(nullptr, &propCount, nullptr);
            std::vector<VkExtensionProperties> props(propCount);
            pfnEnumExt(nullptr, &propCount, props.data());
            for (auto& p : props) {
                if (strcmp(p.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                    dbgUtilsAvail = true;
                    break;
                }
            }
        }
        if (dbgUtilsAvail) {
            exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.8 debug: VK_EXT_debug_utils requested "
                        "(VIPLE_VKFRUC_VULKAN_DEBUG=1) — validation messages will route to log");
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.8 debug: VIPLE_VKFRUC_VULKAN_DEBUG=1 set "
                        "but VK_EXT_debug_utils not exposed (no validation layer loaded?)");
        }
    }

    VkApplicationInfo appInfo = {};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "VipleStreamFruc";
    appInfo.applicationVersion = 1;
    appInfo.pEngineName = "VipleStream";
    appInfo.engineVersion = 1;
    // §J.3.e.2.i.3.a CRITICAL — FFmpeg's hwcontext_vulkan.h documents
    // `VkInstance inst` requires "at least version 1.3" (libavutil 60+).
    // 1.1 here causes the NV driver dispatch table to NOT populate
    // 1.3-core PFNs (synchronization2, dynamic_rendering, etc.) that
    // FFmpeg's decoder calls at submitDecodeUnit time → NULL deref at
    // offset 0xF0 in nvoglv64 (verified via cdb on minidump
    // VipleStream-1777464748.dmp; root cause of v1.3.123-133 crashes).
    appInfo.apiVersion = VK_API_VERSION_1_3;

    // §J.3.e.2.i.8 Phase 1.5c — when VIPLE_VKFRUC_VULKAN_DEBUG=1 and the
    // Khronos validation layer is installed (LunarG SDK or
    // VK_LAYER_PATH set), enable it.  Routes spec violations + sync errors
    // through the debug messenger to SDL_Log, critical infra for diagnosing
    // DEVICE_LOST events that production driver hides as silent GPU faults.
    std::vector<const char*> layers;
    if (wantDebugUtils) {
        auto pfnEnumLayer = (PFN_vkEnumerateInstanceLayerProperties)m_pfnGetInstanceProcAddr(
            nullptr, "vkEnumerateInstanceLayerProperties");
        if (pfnEnumLayer) {
            uint32_t lcount = 0;
            pfnEnumLayer(&lcount, nullptr);
            std::vector<VkLayerProperties> lprops(lcount);
            pfnEnumLayer(&lcount, lprops.data());
            for (auto& l : lprops) {
                if (strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                    layers.push_back("VK_LAYER_KHRONOS_validation");
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC] §J.3.e.2.i.8 debug: VK_LAYER_KHRONOS_validation "
                                "enabled (spec=v%u impl=%u)", l.specVersion, l.implementationVersion);
                    break;
                }
            }
            if (layers.empty()) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.8 debug: VIPLE_VKFRUC_VULKAN_DEBUG=1 "
                            "set but VK_LAYER_KHRONOS_validation not found — install LunarG "
                            "Vulkan SDK or set VK_LAYER_PATH to the Khronos validation layer dir");
            }
        }
    }

    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = (uint32_t)exts.size();
    ici.ppEnabledExtensionNames = exts.data();
    ici.enabledLayerCount = (uint32_t)layers.size();
    ici.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

    VkResult rc = pfnCreateInstance(&ici, nullptr, &m_Instance);
    if (rc != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 vkCreateInstance rc=%d", (int)rc);
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2 VkInstance created (exts=%u)",
                (unsigned)exts.size());

    // §J.3.e.2.i.8 Phase 1.3d.2 debug — register debug messenger if extension
    // was enabled.  Errors / warnings flow through SDL_Log; verbose info is
    // suppressed by default to avoid drowning the log.
    if (wantDebugUtils) {
        auto pfnCreateMessenger = (PFN_vkCreateDebugUtilsMessengerEXT)m_pfnGetInstanceProcAddr(
            m_Instance, "vkCreateDebugUtilsMessengerEXT");
        if (pfnCreateMessenger) {
            VkDebugUtilsMessengerCreateInfoEXT mci = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT
                                | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
            mci.messageType     = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
                                | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
                                | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            mci.pfnUserCallback = &VkFrucRenderer::debugMessengerCallback;
            mci.pUserData       = this;
            if (pfnCreateMessenger(m_Instance, &mci, nullptr, &m_DebugMessenger) == VK_SUCCESS) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.8 debug messenger registered");
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.8 vkCreateDebugUtilsMessengerEXT failed");
            }
        }
    }

    m_pfnDestroyInstance = (PFN_vkDestroyInstance)m_pfnGetInstanceProcAddr(m_Instance, "vkDestroyInstance");
    m_pfnDestroySurfaceKHR = (PFN_vkDestroySurfaceKHR)m_pfnGetInstanceProcAddr(m_Instance, "vkDestroySurfaceKHR");
    if (!m_pfnDestroyInstance || !m_pfnDestroySurfaceKHR) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 instance proc table incomplete");
        return false;
    }

    if (!SDL_Vulkan_CreateSurface(window, m_Instance, &m_Surface)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 SDL_Vulkan_CreateSurface: %s",
                     SDL_GetError());
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2 VkSurfaceKHR created");
    return true;
}

bool VkFrucRenderer::pickPhysicalDeviceAndQueue()
{
    auto pfnEnumPDs = (PFN_vkEnumeratePhysicalDevices)m_pfnGetInstanceProcAddr(
        m_Instance, "vkEnumeratePhysicalDevices");
    auto pfnGetPDProps = (PFN_vkGetPhysicalDeviceProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceProperties");
    auto pfnGetQFP = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto pfnGetSurfSupport = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
    auto pfnEnumDevExts = (PFN_vkEnumerateDeviceExtensionProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkEnumerateDeviceExtensionProperties");
    (void)pfnEnumDevExts;
    if (!pfnEnumPDs || !pfnGetPDProps || !pfnGetQFP || !pfnGetSurfSupport) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 PD proc PFN load failed");
        return false;
    }

    uint32_t pdCount = 0;
    pfnEnumPDs(m_Instance, &pdCount, nullptr);
    if (pdCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 no Vulkan physical devices");
        return false;
    }
    std::vector<VkPhysicalDevice> pds(pdCount);
    // §REVIEW-1215 R067：第二次列舉失敗或回來的數量變少時，原本會拿沒填到的空 handle 去查屬性。
    // VK_INCOMPLETE（正值）算成功，照實際填入的數量用
    const VkResult pdEnumVr = pfnEnumPDs(m_Instance, &pdCount, pds.data());
    if (pdEnumVr < 0 || pdCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 vkEnumeratePhysicalDevices failed (%d, count=%u)",
                     (int)pdEnumVr, pdCount);
        return false;
    }
    pds.resize(pdCount);

    // Pick first device with a queue family that supports both graphics
    // and present on m_Surface.  Prefer DISCRETE_GPU; fall back to whatever
    // works.  PC NVIDIA / AMD / Intel typically have a "universal" queue
    // family — same pattern as Android's pick_physical_device_and_queue.
    int discreteIdx = -1, anyIdx = -1;
    uint32_t discreteQF = UINT32_MAX, anyQF = UINT32_MAX;
    // §GPU-PICK-COMPOSITOR：兩張以上顯卡時，選「桌面（X／XWayland）正在用的那一張」。選到另一張，每一幀都要
    // 跨顯卡複製才能顯示（兩張同型號 NVIDIA 實測每幀 30 ms、延遲堆到一秒以上）。哪一張是桌面用的會隨開機改變。
    int compIdx = -1;
    uint32_t compQF = UINT32_MAX;
    unsigned compMajor = 0, compMinor = 0;
    const bool haveCompDev = (pdCount > 1) && viple_query_x_render_device(&compMajor, &compMinor);
#ifdef VK_EXT_physical_device_drm
    auto pfnGetPDProps2 = (PFN_vkGetPhysicalDeviceProperties2)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceProperties2");
#endif
    for (uint32_t i = 0; i < pdCount; i++) {
        VkPhysicalDeviceProperties pdp = {};
        pfnGetPDProps(pds[i], &pdp);

        uint32_t qfCount = 0;
        pfnGetQFP(pds[i], &qfCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qfCount);
        pfnGetQFP(pds[i], &qfCount, qfs.data());

        for (uint32_t qf = 0; qf < qfCount; qf++) {
            VkBool32 surfaceOk = VK_FALSE;
            pfnGetSurfSupport(pds[i], qf, m_Surface, &surfaceOk);
            const bool gfxOk = (qfs[qf].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
            if (!surfaceOk || !gfxOk) continue;

            if (anyIdx < 0) { anyIdx = (int)i; anyQF = qf; }
#ifdef VK_EXT_physical_device_drm
            if (haveCompDev && pfnGetPDProps2 && compIdx < 0) {
                VkPhysicalDeviceDrmPropertiesEXT drm = {};
                drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
                VkPhysicalDeviceProperties2 p2 = {};
                p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                p2.pNext = &drm;
                pfnGetPDProps2(pds[i], &p2);
                const bool renderHit = drm.hasRender && (unsigned)drm.renderMajor == compMajor
                                       && (unsigned)drm.renderMinor == compMinor;
                const bool primaryHit = drm.hasPrimary && (unsigned)drm.primaryMajor == compMajor
                                        && (unsigned)drm.primaryMinor == compMinor;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-GPUPICK] PD[%u] drm render=%lld:%lld primary=%lld:%lld desktop=%u:%u%s",
                            i, (long long)drm.renderMajor, (long long)drm.renderMinor,
                            (long long)drm.primaryMajor, (long long)drm.primaryMinor,
                            compMajor, compMinor, (renderHit || primaryHit) ? " <- desktop GPU" : "");
                if (renderHit || primaryHit) { compIdx = (int)i; compQF = qf; }
            }
#endif
            if (pdp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                && discreteIdx < 0) {
                discreteIdx = (int)i; discreteQF = qf;
            }
            break;  // one queue family per device is enough for our pick
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.2 PD[%u] '%s' type=%d apiVer=%u",
                    i, pdp.deviceName, (int)pdp.deviceType, pdp.apiVersion);
    }

    if (compIdx >= 0) {
        m_PhysicalDevice = pds[compIdx];
        m_QueueFamily    = compQF;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-GPUPICK] using PD[%d]: the desktop renders on it", compIdx);
    } else if (discreteIdx >= 0) {
        m_PhysicalDevice = pds[discreteIdx];
        m_QueueFamily    = discreteQF;
    } else if (anyIdx >= 0) {
        m_PhysicalDevice = pds[anyIdx];
        m_QueueFamily    = anyQF;
    } else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 no PD with graphics+present queue");
        return false;
    }

    VkPhysicalDeviceProperties chosen = {};
    pfnGetPDProps(m_PhysicalDevice, &chosen);
    m_DeviceNameStr = chosen.deviceName;
    m_DeviceVendorId = chosen.vendorID;

    // §J.3.e.2.i.3.a — also locate a queue family with VIDEO_DECODE_BIT_KHR
    // so ffmpeg can decode H264/H265/AV1 into AVVkFrame on our device.
    // NV typically exposes this on QF=3 (separate from graphics QF=0).
    uint32_t qfCount = 0;
    pfnGetQFP(m_PhysicalDevice, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfCount);
    pfnGetQFP(m_PhysicalDevice, &qfCount, qfs.data());
    for (uint32_t qf = 0; qf < qfCount; qf++) {
        if (qfs[qf].queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) {
            m_DecodeQueueFamily = qf;
            m_DecodeQueueCount  = qfs[qf].queueCount;
            break;
        }
    }
    // §STARTUP-PERF: OF + async-compute probes only needed when FRUC is active.
    // When frucMode=false these queues are never used — skip the probe to save
    // ~100ms per VkFrucRenderer init (OF DLL load + compute queue alloc).
    constexpr VkQueueFlagBits OPTICAL_FLOW_BIT = (VkQueueFlagBits)0x00000100;
    uint32_t opticalFlowQF = UINT32_MAX;
    uint32_t opticalFlowQueueCount = 0;
    m_ComputeQueueFamily = UINT32_MAX;

    if ((m_FrucMode || m_DualMode) && !m_SrvAssistRequested) {
        for (uint32_t qf = 0; qf < qfCount; qf++) {
            if (qfs[qf].queueFlags & OPTICAL_FLOW_BIT) {
                opticalFlowQF = qf;
                opticalFlowQueueCount = qfs[qf].queueCount;
                break;
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] §B2-followup queue probe: optical flow QF=%s%u count=%u",
                    opticalFlowQF == UINT32_MAX ? "(none) " : "",
                    opticalFlowQF == UINT32_MAX ? 0 : opticalFlowQF,
                    opticalFlowQueueCount);

        for (uint32_t qf = 0; qf < qfCount; qf++) {
            const auto flags = qfs[qf].queueFlags;
            if ((flags & VK_QUEUE_COMPUTE_BIT) && !(flags & VK_QUEUE_GRAPHICS_BIT)) {
                m_ComputeQueueFamily = qf;
                break;
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2A async-compute QF probe: %s%u%s",
                    m_ComputeQueueFamily == UINT32_MAX ? "(none — fallback to graphics QF=" : "QF=",
                    m_ComputeQueueFamily == UINT32_MAX ? m_QueueFamily : m_ComputeQueueFamily,
                    m_ComputeQueueFamily == UINT32_MAX ? ")" : " (dedicated COMPUTE_BIT, no GRAPHICS_BIT)");
    }

    // §J.3.e.2.i.11 (v1.4.66) — cross-hardware FRUC auto-tier 偵測 (heuristic).
    // 啟動時根據 GPU 強度自動選 path + inferDim，避免使用者手動 tune setting。
    // v1.4.66 只做 deviceName / deviceType / limits 的 heuristic 粗判，存到
    // StreamingPreferences::vkfrucDetectedTier 給 v1.4.68 wire 自動套用用。
    // v1.4.67 會加 Conv2D micro-benchmark dispatch 細修這個結果。
    //
    // 分級邏輯 (粗略，accepts false-positive，benchmark 階段會修正)：
    //   - INTEGRATED_GPU / CPU type           → ENTRY      (內顯 / 老卡 / 沒 DGPU)
    //   - DISCRETE_GPU + deviceName 含 "RTX 40" / "RX 78" / "RX 79" / "Arc B"
    //                                         → QUALITY    (高階卡)
    //   - DISCRETE_GPU + deviceName 含 "RTX 30" / "RTX 20" / "RX 67" / "RX 6800"
    //                                         / "RX 6900" / "Arc A7" / "Arc A580"
    //                                         → BALANCED   (中階卡)
    //   - DISCRETE_GPU + deviceName 含 "GTX 16" / "GTX 10" / "RX 5" / "RX 6500"
    //                                         / "RX 6600" / "Arc A3" / "Arc A380"
    //                                         → PERFORMANCE (入門 dGPU)
    //   - 其他 DISCRETE_GPU 不識別            → BALANCED   (安全中位數)
    //   - 任何 fail / unknown                 → ENTRY      (保守 fallback)
    //
    // v1.4.67 micro-benchmark 會根據實測 GPU time 重新分級，所以這個 heuristic
    // 只是 v1.4.67 跑 benchmark 前的 placeholder + 給 v1.4.67 比對 sanity check。
    auto deduceTierFromDeviceName = [](const VkPhysicalDeviceProperties& p)
        -> StreamingPreferences::VkfrucGpuTier {
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU
            || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            return StreamingPreferences::VGT_ENTRY;
        }
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            return StreamingPreferences::VGT_ENTRY;
        }
        const QString name = QString::fromUtf8(p.deviceName);
        auto contains = [&](const char* s) { return name.contains(QLatin1String(s),
                                                                   Qt::CaseInsensitive); };
        // Quality candidates (RTX 40-series / RDNA3 high-end / Arc Battlemage)
        if (contains("RTX 40") || contains("RTX 50") || contains("RX 7800")
            || contains("RX 7900") || contains("RX 9070") || contains("RX 9080")
            || contains("RX 9090") || contains("Arc B")) {
            return StreamingPreferences::VGT_QUALITY;
        }
        // Balanced candidates (RTX 20/30 / RDNA2 high-mid / Arc A7)
        if (contains("RTX 30") || contains("RTX 20") || contains("RTX 16")
            || contains("RX 6700") || contains("RX 6800") || contains("RX 6900")
            || contains("RX 7600") || contains("RX 7700")
            || contains("Arc A7") || contains("Arc A580") || contains("Arc A770")) {
            return StreamingPreferences::VGT_BALANCED;
        }
        // Performance candidates (GTX 10/16-series / RDNA1 / RDNA2 low / Arc A3)
        if (contains("GTX 16") || contains("GTX 10") || contains("RX 5")
            || contains("RX 6500") || contains("RX 6600")
            || contains("Arc A380") || contains("Arc A3") || contains("Arc A580")) {
            return StreamingPreferences::VGT_PERFORMANCE;
        }
        // Unknown DISCRETE_GPU — assume Balanced (safe middle ground).  v1.4.67
        // benchmark will refine.
        return StreamingPreferences::VGT_BALANCED;
    };
    const StreamingPreferences::VkfrucGpuTier heuristicTier = deduceTierFromDeviceName(chosen);
    m_DetectedGpuTier = (int)heuristicTier;
    const char* tierName =
        heuristicTier == StreamingPreferences::VGT_ENTRY       ? "ENTRY"       :
        heuristicTier == StreamingPreferences::VGT_PERFORMANCE ? "PERFORMANCE" :
        heuristicTier == StreamingPreferences::VGT_BALANCED    ? "BALANCED"    :
        heuristicTier == StreamingPreferences::VGT_QUALITY     ? "QUALITY"     : "UNKNOWN";
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] §J.3.e.2.i.11 v1.4.66 heuristic: %s "
                "(deviceName='%s' deviceType=%d) — not yet wired to RIFE on/off "
                "or inferDim selection (v1.4.68 接通); v1.4.67 will refine via "
                "Conv2D micro-benchmark",
                tierName, chosen.deviceName, (int)chosen.deviceType);

    // §J.3.e.2.i.11 (v1.4.66) — 寫回 StreamingPreferences cache，下次啟動可
    // 跳過偵測直接讀 cache (除非 GPU name 變動).  GPU name 變動偵測 + cache
    // 重跑邏輯由 v1.4.67 benchmark 完成；本版只負責填 heuristic + GPU name +
    // save 一次.
    if (auto* prefs = StreamingPreferences::get()) {
        const QString currentGpuName = QString::fromUtf8(chosen.deviceName);
        const bool gpuChanged = (prefs->vkfrucDetectedGpuName != currentGpuName);
        const bool firstRun   = (prefs->vkfrucDetectedTier == StreamingPreferences::VGT_UNKNOWN);
        if (firstRun || gpuChanged) {
            prefs->vkfrucDetectedTier    = heuristicTier;
            prefs->vkfrucDetectedGpuName = currentGpuName;
            prefs->vkfrucBenchmarkNs     = 0;  // not measured yet (v1.4.67)
            prefs->save();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-TIER] cache write (firstRun=%d gpuChanged=%d): "
                        "tier=%s gpu='%s'",
                        firstRun, gpuChanged, tierName,
                        currentGpuName.toUtf8().constData());
        } else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-TIER] cache hit (gpu unchanged): tier=%s "
                        "gpu='%s' benchmarkNs=%lld",
                        tierName, currentGpuName.toUtf8().constData(),
                        (long long)prefs->vkfrucBenchmarkNs);
        }
    }
    // §J.3.e.2.i.8 — VK_KHR_video_decode capability probe.  Query whether
    // this device supports H.264 / H.265 / AV1 decode via raw Vulkan API
    // (跳過 FFmpeg).  Probe only — actual decode session 在 i.8.* sub-phase
    // 實作.  Log 結果讓使用者 + 後續 session 知道 driver 可走的 codec.
    //
    // v1.3.192 第一步：先 enumerate device extensions，看 driver 是否開放
    // VK_KHR_video_queue / video_decode_h264 / h265 / av1.  上一個 session
    // probe 全 NOT SUPPORTED (rc=-3) 可能就是因為 ext 根本沒開放，不是
    // profile struct 問題.
    {
        auto pfnEnumDevExts3 = (PFN_vkEnumerateDeviceExtensionProperties)m_pfnGetInstanceProcAddr(
            m_Instance, "vkEnumerateDeviceExtensionProperties");
        if (pfnEnumDevExts3) {
            uint32_t devExtCount = 0;
            pfnEnumDevExts3(m_PhysicalDevice, nullptr, &devExtCount, nullptr);
            std::vector<VkExtensionProperties> devExtProps(devExtCount);
            pfnEnumDevExts3(m_PhysicalDevice, nullptr, &devExtCount, devExtProps.data());
            const char* probeExts[] = {
                VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
                VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
                VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
                VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
                VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
                // §B2 follow-up 2026-05-06 — NVIDIA hardware optical flow
                // (Ampere+).  Used to replace block-matching ME (Stage 1 in
                // FRUC compute chain) with HW OF for higher-quality MV.
                "VK_NV_optical_flow",
            };
            for (const char* e : probeExts) {
                bool found = false;
                for (const auto& p : devExtProps) {
                    if (strcmp(p.extensionName, e) == 0) { found = true; break; }
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.8 ext %s: %s",
                            e, found ? "AVAILABLE" : "MISSING");
            }
        }
    }

    auto pfnGetVidCaps = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    if (pfnGetVidCaps) {
        struct CodecProbe {
            const char* name;
            VkVideoCodecOperationFlagBitsKHR op;
            uint32_t profile;  // codec-specific profile
        };
        // Profile values: H.264 Main=1, H.265 Main=0, AV1 Main=0
        const CodecProbe probes[] = {
            { "H.264 Main", VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR,
              STD_VIDEO_H264_PROFILE_IDC_MAIN },
            { "H.265 Main", VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
              STD_VIDEO_H265_PROFILE_IDC_MAIN },
#if LIBAVCODEC_VERSION_MAJOR >= 61
            { "AV1 Main",   VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR,
              STD_VIDEO_AV1_PROFILE_MAIN },
#endif
        };
        for (const auto& probe : probes) {
            // §J.3.e.2.i.8 v1.3.193: profile INPUT pNext + caps OUTPUT pNext
            // 都需要 codec-specific struct.  上一版只接 input 沒接 output，
            // NV driver 看到 caps 的 pNext 沒對應 codec struct → rc=-3.
            //
            // 標準鏈接:
            //   profileInput.pNext → VkVideoDecode<Codec>ProfileInfoKHR
            //   caps.pNext         → VkVideoDecodeCapabilitiesKHR
            //                            → VkVideoDecode<Codec>CapabilitiesKHR
            VkVideoDecodeH264ProfileInfoKHR h264In  = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR };
            VkVideoDecodeH265ProfileInfoKHR h265In  = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR };
            VkVideoDecodeAV1ProfileInfoKHR  av1In   = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR };
            VkVideoDecodeH264CapabilitiesKHR h264Out = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR };
            VkVideoDecodeH265CapabilitiesKHR h265Out = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR };
            VkVideoDecodeAV1CapabilitiesKHR  av1Out  = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR };
            VkVideoProfileInfoKHR profInfo = {};
            profInfo.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
            profInfo.videoCodecOperation = probe.op;
            profInfo.chromaSubsampling   = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
            profInfo.lumaBitDepth        = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
            profInfo.chromaBitDepth      = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

            VkVideoCapabilitiesKHR caps = { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR };
            VkVideoDecodeCapabilitiesKHR decCaps = { VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR };
            caps.pNext = &decCaps;

            if (probe.op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
                h264In.stdProfileIdc = (StdVideoH264ProfileIdc)probe.profile;
                h264In.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;
                profInfo.pNext = &h264In;
                decCaps.pNext = &h264Out;  // H.264-specific caps output
            } else if (probe.op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
                h265In.stdProfileIdc = (StdVideoH265ProfileIdc)probe.profile;
                profInfo.pNext = &h265In;
                decCaps.pNext = &h265Out;
            } else if (probe.op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
                av1In.stdProfile = (StdVideoAV1Profile)probe.profile;
                av1In.filmGrainSupport = VK_FALSE;
                profInfo.pNext = &av1In;
                decCaps.pNext = &av1Out;
            }
            VkResult vr = pfnGetVidCaps(m_PhysicalDevice, &profInfo, &caps);
            if (vr == VK_SUCCESS) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.8 codec %s: SUPPORTED "
                            "maxRefs=%u maxDPB=%u min=%ux%u max=%ux%u flags=%x "
                            "pictureGranularity=%ux%u",
                            probe.name,
                            caps.maxActiveReferencePictures, caps.maxDpbSlots,
                            caps.minCodedExtent.width, caps.minCodedExtent.height,
                            caps.maxCodedExtent.width, caps.maxCodedExtent.height,
                            (unsigned)decCaps.flags,
                            caps.pictureAccessGranularity.width,
                            caps.pictureAccessGranularity.height);
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.8 codec %s: NOT SUPPORTED (rc=%d)",
                            probe.name, (int)vr);
            }
        }
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 vkGetPhysicalDeviceVideoCapabilitiesKHR PFN missing — VK video decode probe skipped");
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2 picked '%s' (QF gfx=%u, decode=%u%s) %s",
                chosen.deviceName, m_QueueFamily,
                m_DecodeQueueFamily,
                m_DecodeQueueFamily == UINT32_MAX ? " — NO VIDEO DECODE QF!" : "",
                discreteIdx >= 0 ? "(DISCRETE_GPU)" : "(integrated/other)");
    return true;
}

bool VkFrucRenderer::createLogicalDevice()
{
    auto pfnCreateDevice = (PFN_vkCreateDevice)m_pfnGetInstanceProcAddr(
        m_Instance, "vkCreateDevice");
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    if (!pfnCreateDevice || !pfnGetDeviceProcAddr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 device proc PFN load failed");
        return false;
    }

    float queuePriority = 1.0f;
    std::vector<VkDeviceQueueCreateInfo> qcis;
    {
        VkDeviceQueueCreateInfo qci = {};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = m_QueueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &queuePriority;
        qcis.push_back(qci);
    }
    if (m_DecodeQueueFamily != UINT32_MAX && m_DecodeQueueFamily != m_QueueFamily) {
        VkDeviceQueueCreateInfo qci = {};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = m_DecodeQueueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &queuePriority;
        qcis.push_back(qci);
    }
    // §J.3.e.2.i.10 Phase 2A — request dedicated compute queue when probe at
    // pickPhysicalDeviceAndQueue() found one.  Skip when missing (fallback to
    // graphics queue) or coincidentally same as graphics/decode QF.
    if (m_ComputeQueueFamily != UINT32_MAX
        && m_ComputeQueueFamily != m_QueueFamily
        && m_ComputeQueueFamily != m_DecodeQueueFamily) {
        VkDeviceQueueCreateInfo qci = {};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = m_ComputeQueueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &queuePriority;
        qcis.push_back(qci);
    }
    // §B2 follow-up 2026-05-06 — Optical Flow queue create info (only when
    // VIPLE_VKFRUC_NV_OF=1 + driver advertises the queue family).  Saved at
    // m_OpticalFlowQueueFamily so subsequent OF session creation + cmd buf
    // submission knows which queue to use.  Stored in member here, fetched
    // queue handle below after vkCreateDevice.
    // §STARTUP-PERF: OF extension only useful when FRUC is active
    bool wantNvOfQ = (m_FrucMode || m_DualMode) && vkfrucWantNvOfFromUserOrEnv();
    m_OpticalFlowQueueFamily = UINT32_MAX;
    if (wantNvOfQ) {
        // Re-query queue family properties locally (qfs vector lives in
        // pickPhysicalDevice's scope, not visible here).
        auto pfnGetQFP_OF = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetPhysicalDeviceQueueFamilyProperties");
        if (pfnGetQFP_OF) {
            uint32_t qfCountOf = 0;
            pfnGetQFP_OF(m_PhysicalDevice, &qfCountOf, nullptr);
            std::vector<VkQueueFamilyProperties> qfsOf(qfCountOf);
            pfnGetQFP_OF(m_PhysicalDevice, &qfCountOf, qfsOf.data());
            constexpr VkQueueFlagBits kOFBit = (VkQueueFlagBits)0x00000100;
            for (uint32_t qf = 0; qf < qfCountOf; qf++) {
                if (qfsOf[qf].queueFlags & kOFBit) {
                    m_OpticalFlowQueueFamily = qf;
                    break;
                }
            }
        }
        // §REVIEW-1215 R067：不修——下面沒有排除「OF family 剛好就是上面選到的 compute family」，那種組合會對同一個 family
        // 放兩筆 VkDeviceQueueCreateInfo（vkCreateDevice 不允許）。NVOF 只有 NVIDIA 有，它的 optical flow family 沒有
        // COMPUTE 位元，不會被 compute 探測選中，所以目前不會發生；要確認看啟動 log 列出的各 queue family 旗標。
        // 加排除條件會讓那種組合改成兩條執行緒共用一個 queue，屬於 queue family 選法的改動，沒有那種硬體可驗。
        if (m_OpticalFlowQueueFamily != UINT32_MAX
            && m_OpticalFlowQueueFamily != m_QueueFamily
            && m_OpticalFlowQueueFamily != m_DecodeQueueFamily) {
            VkDeviceQueueCreateInfo qci = {};
            qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            qci.queueFamilyIndex = m_OpticalFlowQueueFamily;
            qci.queueCount = 1;
            qci.pQueuePriorities = &queuePriority;
            qcis.push_back(qci);
        }
    }

    // §J.3.e.2.i.7 HW path：mirror libplacebo's k_OptionalDeviceExtensions
    // (plvk.cpp:38-69) — FFmpeg hwcontext_vulkan 期待這些 ext 已 enable
    // 才能正確 build PFN dispatch table; v1.3.123-136 crash 的最可能 root
    // cause 就是我們提供的 ext list 缺東西，driver 內部 dispatch state mis-
    // init → NULL deref.
    //
    // 做法：query device 支援哪些，filter wanted ∩ available, enable 並把
    // 結果存到 m_EnabledDevExts class member —— populateAvHwDeviceCtx 會
    // 把這個傳給 vkCtx->enabled_dev_extensions, 必須完全一致.
    std::vector<const char*> wantedDevExts = {
        // Required for our own swapchain / ycbcr render path
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,

        // Video decode — FFmpeg-Vulkan hwcontext 必需
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
#if LIBAVCODEC_VERSION_MAJOR >= 61
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
#endif

        // Sync — FFmpeg 也會用
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,

        // libplacebo k_OptionalDeviceExtensions (plvk.cpp:38)：FFmpeg
        // hwcontext_vulkan 在 dispatch table 建構時會 lookup 這些 PFN.
        // 沒 enable 的話對應 PFN 是 NULL → NV driver dereference NULL.
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
#ifdef Q_OS_WIN32
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#elif defined(Q_OS_LINUX)
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
#endif
    };
    // §J.3.e.2.i.8 Phase 1.6 — opt-in NV device diagnostics extensions for
    // Aftermath crash dump.  Enables driver-side cmd buffer tracking so the
    // dump can pinpoint last in-flight work.  Only request when SDK is loaded
    // — otherwise the extra extensions just sit there inert.
    if (VipleAftermath::IsActive()) {
        wantedDevExts.push_back(VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME);
        wantedDevExts.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
    }
    // §B2 follow-up 2026-05-06 — VK_NV_optical_flow opt-in via env var.
    // Used to replace block-matching ME with HW optical flow on NV Ampere+.
    // Probe loop above already logged whether it's available — only enable
    // when env var set so default builds stay extension-minimal.
    bool wantNvOf = vkfrucWantNvOfFromUserOrEnv();
    if (wantNvOf) {
        wantedDevExts.push_back(VK_NV_OPTICAL_FLOW_EXTENSION_NAME);
    }

    // Query device extensions supported on this physical device, filter
    // wantedDevExts ∩ available.
    auto pfnEnumDevExts2 = (PFN_vkEnumerateDeviceExtensionProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkEnumerateDeviceExtensionProperties");
    std::vector<VkExtensionProperties> devExtProps;
    if (pfnEnumDevExts2) {
        uint32_t devExtCount = 0;
        pfnEnumDevExts2(m_PhysicalDevice, nullptr, &devExtCount, nullptr);
        devExtProps.resize(devExtCount);
        pfnEnumDevExts2(m_PhysicalDevice, nullptr, &devExtCount, devExtProps.data());
    }
    auto extSupported = [&](const char* name) -> bool {
        for (const auto& p : devExtProps) {
            if (strcmp(p.extensionName, name) == 0) return true;
        }
        return false;
    };
    m_EnabledDevExts.clear();
    for (const char* e : wantedDevExts) {
        if (extSupported(e)) m_EnabledDevExts.push_back(e);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.7 HW-ext filter: %zu wanted, %zu enabled",
                wantedDevExts.size(), m_EnabledDevExts.size());

    std::vector<const char*>& devExts = m_EnabledDevExts;  // alias for following code

    // §J.3.e.2.i.3.a — feature chain stored in members so it persists for
    // FFmpeg's lifetime (vkCtx->device_features.pNext walks this chain
    // long after createLogicalDevice returns).  Mirrors what libplacebo
    // does in PlVkRenderer: query EVERYTHING the device supports via
    // vkGetPhysicalDeviceFeatures2 and enable it all when creating the
    // device.  FFmpeg's hwcontext_vulkan internal code paths assume the
    // device has full feature set (shaderImageGatherExtended,
    // fragmentStoresAndAtomics, etc.); enabling only a minimal subset
    // causes NV driver NULL deref in submitDecodeUnit (v1.3.123-135).
    m_Sync2Feat = {};
    m_Sync2Feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;

    // §B-NVOF Phase 3c — VkPhysicalDeviceOpticalFlowFeaturesNV chain entry.
    // Linked into pNext only if user opted into VIPLE_VKFRUC_NV_OF=1 AND
    // device has OF queue family.  Otherwise skipped (extension not even
    // enabled, struct sType would be invalid).
    void* nextChain = (void*)&m_Sync2Feat;
    if (m_OpticalFlowQueueFamily != UINT32_MAX) {
        m_OfFeat = {};
        m_OfFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV;
        m_OfFeat.pNext = nextChain;
        nextChain = (void*)&m_OfFeat;
    }

    m_TimelineFeat = {};
    m_TimelineFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    m_TimelineFeat.pNext = nextChain;

    m_YcbcrFeat = {};
    m_YcbcrFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
    m_YcbcrFeat.pNext = &m_TimelineFeat;

    m_DevFeat2 = {};
    m_DevFeat2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    m_DevFeat2.pNext = &m_YcbcrFeat;

    // Query the physical device for all supported features — populate
    // m_DevFeat2 + chain in-place.  Then we enable everything the device
    // says it supports.
    auto pfnGetPhysFeat2 = (PFN_vkGetPhysicalDeviceFeatures2)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceFeatures2");
    if (pfnGetPhysFeat2) {
        pfnGetPhysFeat2(m_PhysicalDevice, &m_DevFeat2);
    } else {
        // Fallback: hardcode the minimum set we know we need.
        m_Sync2Feat.synchronization2         = VK_TRUE;
        m_TimelineFeat.timelineSemaphore     = VK_TRUE;
        m_YcbcrFeat.samplerYcbcrConversion   = VK_TRUE;
    }

    // §J.3.e.2.i.8 Phase 1.6 — Aftermath device diagnostics config.  When
    // the matching extension is enabled, this struct tells the NV driver to
    // track shader debug info, automatic cmd buffer markers + resource
    // tracking — all of which surface in the GPU crash dump.  Only attached
    // when Aftermath is active; otherwise harmless to leave detached.
    VkDeviceDiagnosticsConfigCreateInfoNV diagCfg = {
        VK_STRUCTURE_TYPE_DEVICE_DIAGNOSTICS_CONFIG_CREATE_INFO_NV
    };
    diagCfg.flags =
          VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_SHADER_DEBUG_INFO_BIT_NV
        | VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_RESOURCE_TRACKING_BIT_NV
        | VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_AUTOMATIC_CHECKPOINTS_BIT_NV;
    bool diagCfgEnabled = false;
    for (const auto* ext : devExts) {
        if (strcmp(ext, VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME) == 0) {
            diagCfgEnabled = true;
            break;
        }
    }
    if (diagCfgEnabled && VipleAftermath::IsActive()) {
        diagCfg.pNext = (void*)&m_DevFeat2;
    }

    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = (diagCfgEnabled && VipleAftermath::IsActive())
                    ? (const void*)&diagCfg
                    : (const void*)&m_DevFeat2;
    dci.queueCreateInfoCount = (uint32_t)qcis.size();
    dci.pQueueCreateInfos = qcis.data();
    dci.enabledExtensionCount = (uint32_t)devExts.size();
    dci.ppEnabledExtensionNames = devExts.data();

    VkResult rc = pfnCreateDevice(m_PhysicalDevice, &dci, nullptr, &m_Device);
    if (rc != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 vkCreateDevice rc=%d", (int)rc);
        return false;
    }

    m_pfnDestroyDevice = (PFN_vkDestroyDevice)pfnGetDeviceProcAddr(m_Device, "vkDestroyDevice");
    auto pfnGetDeviceQueue = (PFN_vkGetDeviceQueue)pfnGetDeviceProcAddr(m_Device, "vkGetDeviceQueue");
    if (!m_pfnDestroyDevice || !pfnGetDeviceQueue) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2 device proc table incomplete");
        return false;
    }
    // §PERF-R3（2026-11-26）：每幀錄製用的函式指標在這裡查一次（見 vkfruc.h 的 FrameCmdFns）
    m_FrameFns.CmdBindPipeline       = (PFN_vkCmdBindPipeline)pfnGetDeviceProcAddr(m_Device, "vkCmdBindPipeline");
    m_FrameFns.CmdBindDescriptorSets = (PFN_vkCmdBindDescriptorSets)pfnGetDeviceProcAddr(m_Device, "vkCmdBindDescriptorSets");
    m_FrameFns.CmdPushConstants      = (PFN_vkCmdPushConstants)pfnGetDeviceProcAddr(m_Device, "vkCmdPushConstants");
    m_FrameFns.CmdDispatch           = (PFN_vkCmdDispatch)pfnGetDeviceProcAddr(m_Device, "vkCmdDispatch");
    m_FrameFns.CmdPipelineBarrier    = (PFN_vkCmdPipelineBarrier)pfnGetDeviceProcAddr(m_Device, "vkCmdPipelineBarrier");
    m_FrameFns.CmdCopyBuffer         = (PFN_vkCmdCopyBuffer)pfnGetDeviceProcAddr(m_Device, "vkCmdCopyBuffer");
    m_FrameFns.CmdResetQueryPool     = (PFN_vkCmdResetQueryPool)pfnGetDeviceProcAddr(m_Device, "vkCmdResetQueryPool");
    m_FrameFns.CmdWriteTimestamp     = (PFN_vkCmdWriteTimestamp)pfnGetDeviceProcAddr(m_Device, "vkCmdWriteTimestamp");
    m_FrameFns.GetQueryPoolResults   = (PFN_vkGetQueryPoolResults)pfnGetDeviceProcAddr(m_Device, "vkGetQueryPoolResults");
    m_FrameFns.CmdCopyBufferToImage  = (PFN_vkCmdCopyBufferToImage)pfnGetDeviceProcAddr(m_Device, "vkCmdCopyBufferToImage");
    m_FrameFns.CmdCopyImageToBuffer  = (PFN_vkCmdCopyImageToBuffer)pfnGetDeviceProcAddr(m_Device, "vkCmdCopyImageToBuffer");
    pfnGetDeviceQueue(m_Device, m_QueueFamily, 0, &m_GraphicsQueue);
    // §B2 follow-up 2026-05-06 — fetch OF queue handle if extension enabled.
    if (m_OpticalFlowQueueFamily != UINT32_MAX) {
        pfnGetDeviceQueue(m_Device, m_OpticalFlowQueueFamily, 0, &m_OpticalFlowQueue);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] OF queue fetched (QF=%u handle=%p)",
                    m_OpticalFlowQueueFamily, (void*)m_OpticalFlowQueue);
        // §B-NVOF Phase 3 — load nvofapi64.dll + entry function list.
        // Failure non-fatal: vkfruc falls back to block-matching ME path.
        loadNvOfApi();
    }
    // §J.3.e.2.i.10 Phase 2A — fetch dedicated compute queue handle when
    // available + distinct from graphics/decode QFs.  m_ComputeQueue stays
    // VK_NULL_HANDLE otherwise; Phase 2B+ check that handle for fallback.
    if (m_ComputeQueueFamily != UINT32_MAX
        && m_ComputeQueueFamily != m_QueueFamily
        && m_ComputeQueueFamily != m_DecodeQueueFamily) {
        pfnGetDeviceQueue(m_Device, m_ComputeQueueFamily, 0, &m_ComputeQueue);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2A async-compute queue fetched (QF=%u handle=%p)",
                    m_ComputeQueueFamily, (void*)m_ComputeQueue);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2 VkDevice created (%s, QF=%u, queue=%p)",
                "KHR_swapchain + KHR_sampler_ycbcr_conversion",
                m_QueueFamily, (void*)m_GraphicsQueue);
    return true;
}

// §B-NVOF Phase 3b 2026-05-06 — load nvofapi64.dll + populate funcList.
// nvofapi64.dll is shipped by NVIDIA driver in C:\Windows\System32 (Linux:
// libnvidia-opticalflow.so.1). Returns true if all PFN slots populated.
// Non-fatal failure: caller falls back to block-matching ME path.
bool VkFrucRenderer::loadNvOfApi()
{
#ifdef Q_OS_WIN32
    // §REVIEW-1215 R067：不修——沒帶路徑的 LoadLibraryA 會先找程式目錄。這個 DLL 隨 NVIDIA 驅動裝在系統目錄、不隨程式出貨；
    // 能寫程式目錄的人本來就能換掉 exe 與其他 DLL，限定只搜系統目錄沒有多擋到什麼，卻可能讓驅動把它（或它的相依 DLL）
    // 放在別處的機器載不到、NVOF 無聲失效。要改得在幾版 NVIDIA 驅動上確認 NVOF 仍啟用。
    HMODULE hMod = LoadLibraryA("nvofapi64.dll");
    if (!hMod) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] LoadLibraryA(nvofapi64.dll) failed err=%lu — "
                    "falling back to block-matching ME",
                    GetLastError());
        return false;
    }
    typedef NV_OF_STATUS (NVOFAPI* PFNCreateInstanceVk)(uint32_t, NV_OF_VK_API_FUNCTION_LIST*);
    auto pfnCreate = (PFNCreateInstanceVk)GetProcAddress(hMod, "NvOFAPICreateInstanceVk");
    if (!pfnCreate) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] GetProcAddress(NvOFAPICreateInstanceVk) returned NULL");
        FreeLibrary(hMod);
        return false;
    }
    auto* funcList = new NV_OF_VK_API_FUNCTION_LIST{};
    NV_OF_STATUS st = pfnCreate(NV_OF_API_VERSION, funcList);
    if (st != NV_OF_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] NvOFAPICreateInstanceVk(apiVer=0x%x) failed status=%d",
                    (unsigned)NV_OF_API_VERSION, (int)st);
        delete funcList;
        FreeLibrary(hMod);
        return false;
    }
    m_NvOfApiModule = (void*)hMod;
    m_NvOfFuncList  = (void*)funcList;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-NVOF] loaded nvofapi64.dll OK — funcList populated "
                "(create=%p init=%p register=%p execute=%p destroy=%p)",
                (void*)funcList->nvCreateOpticalFlowVk,
                (void*)funcList->nvOFInit,
                (void*)funcList->nvOFRegisterResourceVk,
                (void*)funcList->nvOFExecuteVk,
                (void*)funcList->nvOFDestroy);
    return true;
#else
    // Linux: dlopen("libnvidia-opticalflow.so.1") path; deferred until §B-NVOF
    // ships on Linux (nvofapi.so distribution differs across NV driver flavours).
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-NVOF] Linux nvofapi loading not yet wired");
    return false;
#endif
}

void VkFrucRenderer::unloadNvOfApi()
{
    if (m_NvOfFuncList) {
        delete (NV_OF_VK_API_FUNCTION_LIST*)m_NvOfFuncList;
        m_NvOfFuncList = nullptr;
    }
#ifdef Q_OS_WIN32
    if (m_NvOfApiModule) {
        FreeLibrary((HMODULE)m_NvOfApiModule);
        m_NvOfApiModule = nullptr;
    }
#endif
}

// §B-NVOF Phase 3c 2026-05-06 — create OF session: nvCreateOpticalFlowVk +
// nvOFInit + alloc NV12 prev/curr input images + R16G16_S10_5_NV flow output
// image + nvOFRegisterResourceVk × 3.  Failure non-fatal: caller falls back.
//
// Image format choices follow SDK NvOFUtilsVulkan::NvOFBufferFormatToVkFormat:
//   NV_OF_BUFFER_FORMAT_NV12     → VK_FORMAT_G8_B8R8_2PLANE_420_UNORM
//   NV_OF_BUFFER_FORMAT_SHORT2   → VK_FORMAT_R16G16_S10_5_NV (Q10.5 fixed)
//
// Output grid 4 chosen per NV_OF_OUTPUT_VECTOR_GRID_SIZE_4 (4×4 px per MV).
// At 1080p → flow image 480×270 = 129 600 vectors × 4 B = 518 KB.
bool VkFrucRenderer::createOpticalFlowSession(uint32_t width, uint32_t height)
{
    if (!m_NvOfFuncList) return false;
    if (m_NvOfReady) return true;

    auto* funcList = (NV_OF_VK_API_FUNCTION_LIST*)m_NvOfFuncList;
    NvOFHandle hOf = nullptr;
    NV_OF_STATUS st = funcList->nvCreateOpticalFlowVk(m_Instance, m_PhysicalDevice, m_Device, &hOf);
    if (st != NV_OF_SUCCESS || !hOf) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] nvCreateOpticalFlowVk failed status=%d", (int)st);
        return false;
    }
    m_NvOfHandle = (void*)hOf;
    m_NvOfWidth  = width;
    m_NvOfHeight = height;

    // §B-NVOF Phase 7C 2026-05-06 — VIPLE_VKFRUC_NV_OF_PERF env var
    // (slow|medium|fast) maps to NV_OF_PERF_LEVEL.  SLOW=5 = best quality,
    // MEDIUM=10 = default balance, FAST=20 = lowest GPU cost.
    QByteArray perfEnv = qgetenv("VIPLE_VKFRUC_NV_OF_PERF");
    NV_OF_PERF_LEVEL perfLevel = NV_OF_PERF_LEVEL_MEDIUM;
    const char* perfLabel = "MEDIUM";
    if (perfEnv == "slow" || perfEnv == "SLOW") {
        perfLevel = NV_OF_PERF_LEVEL_SLOW;
        perfLabel = "SLOW";
    } else if (perfEnv == "fast" || perfEnv == "FAST") {
        perfLevel = NV_OF_PERF_LEVEL_FAST;
        perfLabel = "FAST";
    }
    // §B-NVOF Phase 7D 2026-05-06 — VIPLE_VKFRUC_NV_OF_GRID env var (1|2|4).
    // Smaller grid = more flow vectors per frame = higher precision but
    // more compute/bandwidth.  grid=4 default; grid=1 max precision (8x
    // staging buffer at 1080p, 8x8 average per mv cell in converter).
    QByteArray gridEnv = qgetenv("VIPLE_VKFRUC_NV_OF_GRID");
    // Default grid=2 from §B-NVOF Phase 7CD benchmark (best precision /
    // smoothing trade-off; beats both grid=1 and grid=4 on testufo).
    NV_OF_OUTPUT_VECTOR_GRID_SIZE outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_2;
    m_NvOfGridSize = 2;
    if (gridEnv == "1") {
        outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_1;
        m_NvOfGridSize = 1;
    } else if (gridEnv == "4") {
        outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
        m_NvOfGridSize = 4;
    }

    NV_OF_INIT_PARAMS initParams = {};
    initParams.width             = width;
    initParams.height            = height;
    initParams.outGridSize       = outGridSize;
    initParams.hintGridSize      = NV_OF_HINT_VECTOR_GRID_SIZE_8;  // unused unless enableExternalHints
    initParams.mode              = NV_OF_MODE_OPTICALFLOW;
    initParams.perfLevel         = perfLevel;
    initParams.predDirection     = NV_OF_PRED_DIRECTION_FORWARD;
    initParams.inputBufferFormat = NV_OF_BUFFER_FORMAT_NV12;

    st = funcList->nvOFInit(hOf, &initParams);
    if (st != NV_OF_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] nvOFInit (W=%u H=%u grid=%u perf=%s NV12) failed status=%d",
                    width, height, m_NvOfGridSize, perfLabel, (int)st);
        funcList->nvOFDestroy(hOf);
        m_NvOfHandle = nullptr;
        return false;
    }

    // §B-NVOF Phase 7F 2026-05-06 — query device caps post-init for log /
    // validation.  nvOFGetCaps requires nvOFInit to have completed first.
    // If caps mismatch (e.g. driver bumped after we cached unsupported grid),
    // log warn — session is already initialised so we don't reconfigure here,
    // just provide diagnostic for future driver / GPU compat issues.
    auto queryCaps = [&](NV_OF_CAPS capParam, std::vector<uint32_t>& out) -> bool {
        uint32_t sz = 0;
        if (funcList->nvOFGetCaps(hOf, capParam, nullptr, &sz) != NV_OF_SUCCESS || sz == 0) {
            return false;
        }
        out.resize(sz);
        return funcList->nvOFGetCaps(hOf, capParam, out.data(), &sz) == NV_OF_SUCCESS;
    };
    std::vector<uint32_t> supportedGrids;
    std::vector<uint32_t> capsWidth, capsHeight, capsRoiSupported, capsRoiMaxNum;
    if (queryCaps(NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, supportedGrids)
        && !supportedGrids.empty()) {
        std::string gridListStr;
        for (uint32_t g : supportedGrids) {
            if (!gridListStr.empty()) gridListStr += ",";
            gridListStr += std::to_string(g);
        }
        bool found = false;
        for (uint32_t g : supportedGrids) {
            if (g == m_NvOfGridSize) { found = true; break; }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF-CAPS] supported output grids [%s], using %u %s",
                    gridListStr.c_str(), m_NvOfGridSize, found ? "(in-list)" : "(MISMATCH!)");
    }
    if (queryCaps(NV_OF_CAPS_WIDTH_MAX, capsWidth) && !capsWidth.empty() &&
        queryCaps(NV_OF_CAPS_HEIGHT_MAX, capsHeight) && !capsHeight.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF-CAPS] device max input %ux%u; "
                    "stream %ux%u %s",
                    capsWidth[0], capsHeight[0], width, height,
                    (width <= capsWidth[0] && height <= capsHeight[0]) ? "OK" : "EXCEEDS!");
    }
    if (queryCaps(NV_OF_CAPS_SUPPORT_ROI, capsRoiSupported) && !capsRoiSupported.empty()) {
        if (queryCaps(NV_OF_CAPS_SUPPORT_ROI_MAX_NUM, capsRoiMaxNum) && !capsRoiMaxNum.empty()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF-CAPS] ROI support=%u maxNum=%u",
                        capsRoiSupported[0], capsRoiMaxNum[0]);
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-NVOF] OF session init OK (W=%u H=%u grid=%u perf=%s "
                "predFwd flowDims=%ux%u) — allocating image resources",
                width, height, m_NvOfGridSize, perfLabel,
                width / m_NvOfGridSize, height / m_NvOfGridSize);

    // §B-NVOF Phase 3d 2026-05-06 — allocate 3 VkImages and register them
    // with the OF session as NvOFGPUBufferHandle.
    //   m_NvOfInputCurr / m_NvOfInputPrev: NV12 (G8_B8R8_2PLANE_420_UNORM)
    //     full source size, TRANSFER_DST (we copy vkf->img[0] into them
    //     each frame). prev/curr swapped at end of chain.
    //   m_NvOfFlowImage: R16G16_SFIXED5_NV (Q10.5 fixed-point), flow grid
    //     dimensions, TRANSFER_SRC (we copy result to a staging buffer for
    //     the format converter compute shader to consume in Q1 form).
    auto getDevPaOf = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateImage  = (PFN_vkCreateImage)getDevPaOf(m_Device, "vkCreateImage");
    auto pfnGetImgMemReq = (PFN_vkGetImageMemoryRequirements)getDevPaOf(m_Device, "vkGetImageMemoryRequirements");
    auto pfnAllocMem     = (PFN_vkAllocateMemory)getDevPaOf(m_Device, "vkAllocateMemory");
    auto pfnBindImgMem   = (PFN_vkBindImageMemory)getDevPaOf(m_Device, "vkBindImageMemory");
    auto pfnGetPdMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateImage || !pfnGetImgMemReq || !pfnAllocMem || !pfnBindImgMem || !pfnGetPdMemProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] PFN load failed for image alloc");
        funcList->nvOFDestroy(hOf);
        m_NvOfHandle = nullptr;
        return false;
    }
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(m_PhysicalDevice, &memProps);
    auto findMemTypeOf = [&](uint32_t typeBits, VkMemoryPropertyFlags wantFlags) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & wantFlags) == wantFlags) {
                return (int)i;
            }
        }
        return -1;
    };
    auto allocImage = [&](VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage,
                          VkImage& outImage, VkDeviceMemory& outMem,
                          const uint32_t* concurrentQfs = nullptr,
                          uint32_t concurrentQfCount = 0) -> bool {
        VkImageCreateInfo ici = {};
        ici.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType     = VK_IMAGE_TYPE_2D;
        ici.format        = fmt;
        ici.extent        = { w, h, 1 };
        ici.mipLevels     = 1;
        ici.arrayLayers   = 1;
        ici.samples       = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling        = VK_IMAGE_TILING_OPTIMAL;
        ici.usage         = usage;
        // §J.3.e.2.i.52 (v1.4.117) — CONCURRENT sharing mode for flow images
        // 讓 driver 知道 image 允許多 QF 並發 access (OF QF 寫 + compute/
        // graphics QF 讀), 不再插入 implicit cross-QF ownership wait.
        // v1.4.115/116 bimodal handoff (134us 或 15ms) 推測是 driver
        // EXCLUSIVE mode 下保守的 cross-QF layout wait, CONCURRENT mode
        // 應消除. 代價: ~1-2% generic-path perf vs EXCLUSIVE-optimized,
        // 但 textbook 多 QF 並發 use case 用 CONCURRENT 正確.
        if (concurrentQfs && concurrentQfCount >= 2) {
            ici.sharingMode           = VK_SHARING_MODE_CONCURRENT;
            ici.queueFamilyIndexCount = concurrentQfCount;
            ici.pQueueFamilyIndices   = concurrentQfs;
        } else {
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (pfnCreateImage(m_Device, &ici, nullptr, &outImage) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr;
        pfnGetImgMemReq(m_Device, outImage, &mr);
        int idx = findMemTypeOf(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (idx < 0) return false;
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize  = mr.size;
        mai.memoryTypeIndex = (uint32_t)idx;
        if (pfnAllocMem(m_Device, &mai, nullptr, &outMem) != VK_SUCCESS) return false;
        if (pfnBindImgMem(m_Device, outImage, outMem, 0) != VK_SUCCESS) return false;
        return true;
    };

    // §J.3.e.2.i.52 (v1.4.117) — collect distinct QFs for flow image CONCURRENT
    // sharing. Always include graphics QF (chain read) + OF QF (NVOF write).
    // compute QF only if dedicated (跨 QF 才需要). Vulkan spec 要 distinct
    // values + count >= 2 才合法 CONCURRENT.
    uint32_t flowQfs[3];
    uint32_t flowQfCount = 0;
    flowQfs[flowQfCount++] = m_QueueFamily;
    if (m_OpticalFlowQueueFamily != UINT32_MAX
        && m_OpticalFlowQueueFamily != m_QueueFamily) {
        flowQfs[flowQfCount++] = m_OpticalFlowQueueFamily;
    }
    if (m_ComputeQueueFamily != UINT32_MAX
        && m_ComputeQueueFamily != m_QueueFamily
        && m_ComputeQueueFamily != m_OpticalFlowQueueFamily) {
        flowQfs[flowQfCount++] = m_ComputeQueueFamily;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-NVOF] §J.3.e.2.i.52 flow image CONCURRENT sharing: "
        "qfCount=%u qfs=[%u, %u, %u] (graphics=%u OF=%u compute=%u)",
        flowQfCount,
        flowQfCount > 0 ? flowQfs[0] : 0u,
        flowQfCount > 1 ? flowQfs[1] : 0u,
        flowQfCount > 2 ? flowQfs[2] : 0u,
        m_QueueFamily,
        m_OpticalFlowQueueFamily,
        m_ComputeQueueFamily);

    // §REVIEW-1215 R067：不修——兩張輸入影像是 EXCLUSIVE，卻由 graphics queue 寫、OF queue 讀，沒有所有權轉移（規格違規，
    // validation layer 會報）。NVOF 只在 NVIDIA 驅動上存在，長期這樣跑沒出過錯；改成 CONCURRENT 要重量 NVOF 的效能
    // （§J.3.e.2.i.52 當初就是為了效能只改 flow 影像），沒有量測不改。
    const VkFormat NV12_FMT = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkFormat FLOW_FMT = VK_FORMAT_R16G16_S10_5_NV;
    if (!allocImage(NV12_FMT, width, height, VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    m_NvOfInputCurr, m_NvOfInputCurrMem) ||
        !allocImage(NV12_FMT, width, height, VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    m_NvOfInputPrev, m_NvOfInputPrevMem) ||
        // §J.3.e.2.i.52 (v1.4.117) — flow images use CONCURRENT sharing mode
        !allocImage(FLOW_FMT, width / m_NvOfGridSize, height / m_NvOfGridSize,
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    m_NvOfFlowImage, m_NvOfFlowImageMem,
                    flowQfs, flowQfCount) ||
        // §J.3.e.2.i.48 (v1.4.112) — second flow image for ping-pong
        !allocImage(FLOW_FMT, width / m_NvOfGridSize, height / m_NvOfGridSize,
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    m_NvOfFlowImagePrev, m_NvOfFlowImagePrevMem,
                    flowQfs, flowQfCount)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] VkImage alloc failed");
        destroyOpticalFlowSession();
        return false;
    }

    auto registerImage = [&](VkImage img, VkFormat fmt, void*& outHandle) -> bool {
        NV_OF_REGISTER_RESOURCE_PARAMS_VK params = {};
        params.image       = img;
        params.format      = fmt;
        params.hOFGpuBuffer = (NvOFGPUBufferHandle*)&outHandle;
        NV_OF_STATUS s = funcList->nvOFRegisterResourceVk(hOf, &params);
        if (s != NV_OF_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] nvOFRegisterResourceVk(format=%d) failed status=%d",
                        (int)fmt, (int)s);
            return false;
        }
        return true;
    };
    if (!registerImage(m_NvOfInputCurr, NV12_FMT, m_NvOfHandleCurr) ||
        !registerImage(m_NvOfInputPrev, NV12_FMT, m_NvOfHandlePrev) ||
        !registerImage(m_NvOfFlowImage, FLOW_FMT, m_NvOfHandleFlow) ||
        // §J.3.e.2.i.48 (v1.4.112) — ping-pong second flow handle
        !registerImage(m_NvOfFlowImagePrev, FLOW_FMT, m_NvOfHandleFlowPrev)) {
        destroyOpticalFlowSession();
        return false;
    }

    // §B-NVOF Phase 4a — OF queue command pool + cmd buffer + timeline sem +
    // flow staging buffer.  Per-frame chain (Phase 4b) records the OF cmd
    // buffer once per server frame, submitted to m_OpticalFlowQueue.
    auto pfnCreateCmdPool   = (PFN_vkCreateCommandPool)getDevPaOf(m_Device, "vkCreateCommandPool");
    auto pfnAllocCmdBufs    = (PFN_vkAllocateCommandBuffers)getDevPaOf(m_Device, "vkAllocateCommandBuffers");
    auto pfnCreateSem       = (PFN_vkCreateSemaphore)getDevPaOf(m_Device, "vkCreateSemaphore");
    auto pfnCreateBuffer    = (PFN_vkCreateBuffer)getDevPaOf(m_Device, "vkCreateBuffer");
    auto pfnGetBufMemReq    = (PFN_vkGetBufferMemoryRequirements)getDevPaOf(m_Device, "vkGetBufferMemoryRequirements");
    auto pfnBindBufMem      = (PFN_vkBindBufferMemory)getDevPaOf(m_Device, "vkBindBufferMemory");
    if (!pfnCreateCmdPool || !pfnAllocCmdBufs || !pfnCreateSem
        || !pfnCreateBuffer || !pfnGetBufMemReq || !pfnBindBufMem) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] Phase 4a PFN load failed");
        destroyOpticalFlowSession();
        return false;
    }
    {
        VkCommandPoolCreateInfo cpi = {};
        cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpi.queueFamilyIndex = m_OpticalFlowQueueFamily;
        if (pfnCreateCmdPool(m_Device, &cpi, nullptr, &m_NvOfCmdPool) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] vkCreateCommandPool(OF queue) failed");
            destroyOpticalFlowSession();
            return false;
        }
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool        = m_NvOfCmdPool;
        cbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocCmdBufs(m_Device, &cbai, &m_NvOfCmdBuf) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] vkAllocateCommandBuffers(OF) failed");
            destroyOpticalFlowSession();
            return false;
        }
    }
    {
        VkSemaphoreTypeCreateInfo stci = {};
        stci.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        stci.initialValue  = 0;
        VkSemaphoreCreateInfo sci = {};
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        sci.pNext = &stci;
        if (pfnCreateSem(m_Device, &sci, nullptr, &m_NvOfTimelineSem) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] vkCreateSemaphore(timeline) failed");
            destroyOpticalFlowSession();
            return false;
        }
        m_NvOfTimeline.reset();
        // §NVOF-TIMELINE：光流執行失敗時由 worker 補 signal。補不了的話失敗一次就會永久卡住，所以沒有這兩個函式就不用 NVOF
        m_NvOfWaitSemaphores = (PFN_vkWaitSemaphores)getDevPaOf(m_Device, "vkWaitSemaphores");
        if (!m_NvOfWaitSemaphores) {
            m_NvOfWaitSemaphores = (PFN_vkWaitSemaphores)getDevPaOf(m_Device, "vkWaitSemaphoresKHR");
        }
        m_NvOfSignalSemaphore = (PFN_vkSignalSemaphore)getDevPaOf(m_Device, "vkSignalSemaphore");
        if (!m_NvOfSignalSemaphore) {
            m_NvOfSignalSemaphore = (PFN_vkSignalSemaphore)getDevPaOf(m_Device, "vkSignalSemaphoreKHR");
        }
        if (!m_NvOfWaitSemaphores || !m_NvOfSignalSemaphore) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] timeline semaphore host functions missing - NVOF disabled");
            destroyOpticalFlowSession();
            return false;
        }
    }
    // Flow staging buffer: receives vkCmdCopyImageToBuffer of m_NvOfFlowImage.
    // Size = flowW × flowH × 4 bytes (R16G16 = 2 × int16 = 4 B).
    {
        const uint32_t flowW = width / m_NvOfGridSize;
        const uint32_t flowH = height / m_NvOfGridSize;
        VkBufferCreateInfo bci = {};
        bci.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size        = (VkDeviceSize)flowW * flowH * 4;
        bci.usage       = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Device, &bci, nullptr, &m_NvOfFlowStaging) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] vkCreateBuffer(flow staging) failed");
            destroyOpticalFlowSession();
            return false;
        }
        VkMemoryRequirements mr;
        pfnGetBufMemReq(m_Device, m_NvOfFlowStaging, &mr);
        int idx = findMemTypeOf(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (idx < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] findMemType(flow staging) failed");
            destroyOpticalFlowSession();
            return false;
        }
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize  = mr.size;
        mai.memoryTypeIndex = (uint32_t)idx;
        if (pfnAllocMem(m_Device, &mai, nullptr, &m_NvOfFlowStagingMem) != VK_SUCCESS ||
            pfnBindBufMem(m_Device, m_NvOfFlowStaging, m_NvOfFlowStagingMem, 0) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] flow staging memory alloc/bind failed");
            destroyOpticalFlowSession();
            return false;
        }
    }

    // §B-NVOF Phase 5 — allocate + update converter desc set now that
    // m_NvOfFlowStaging exists.  Pool is m_FrucDescPool sized for 7 sets,
    // converter is the 7th (after NV12RGB normal + native + ME + Median +
    // Warp + Warp2).
    if (m_FrucNvOfConvertDsl != VK_NULL_HANDLE && m_FrucNvOfConvertPipeline != VK_NULL_HANDLE) {
        auto pfnAllocDescSets = (PFN_vkAllocateDescriptorSets)getDevPaOf(
            m_Device, "vkAllocateDescriptorSets");
        auto pfnUpdateDescSets = (PFN_vkUpdateDescriptorSets)getDevPaOf(
            m_Device, "vkUpdateDescriptorSets");
        if (pfnAllocDescSets && pfnUpdateDescSets) {
            VkDescriptorSetAllocateInfo asi = {};
            asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            asi.descriptorPool     = m_FrucDescPool;
            asi.descriptorSetCount = 1;
            asi.pSetLayouts        = &m_FrucNvOfConvertDsl;
            if (pfnAllocDescSets(m_Device, &asi, &m_FrucNvOfConvertDescSet) == VK_SUCCESS) {
                VkDescriptorBufferInfo bi[2] = {};
                bi[0].buffer = m_NvOfFlowStaging;
                bi[0].offset = 0;
                bi[0].range  = VK_WHOLE_SIZE;
                bi[1].buffer = m_FrucMvFilteredBuf;
                bi[1].offset = 0;
                bi[1].range  = VK_WHOLE_SIZE;
                VkWriteDescriptorSet wds[2] = {};
                for (int b = 0; b < 2; b++) {
                    wds[b].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    wds[b].dstSet          = m_FrucNvOfConvertDescSet;
                    wds[b].dstBinding      = (uint32_t)b;
                    wds[b].descriptorCount = 1;
                    wds[b].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    wds[b].pBufferInfo     = &bi[b];
                }
                pfnUpdateDescSets(m_Device, 2, wds, 0, nullptr);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-NVOF] NvOFConvert desc set alloc/update OK "
                            "(staging→mv_filtered)");
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-NVOF] vkAllocateDescriptorSets(NvOFConvert) failed — "
                            "OF result not consumed by chain");
            }
        }
    }

    m_NvOfReady.store(true);
    nvOfWorkerStart();  // §J.3.e.2.i.53 (v1.4.118) — start dispatch worker thread
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-NVOF] OF session READY — 3 images registered "
                "(curr=%p prev=%p flow=%p) + cmdPool/cmdBuf/timelineSem/flowStaging",
                m_NvOfHandleCurr, m_NvOfHandlePrev, m_NvOfHandleFlow);
    return true;
}

void VkFrucRenderer::destroyOpticalFlowSession()
{
    if (!m_NvOfFuncList) return;
    auto* funcList = (NV_OF_VK_API_FUNCTION_LIST*)m_NvOfFuncList;

    // §J.3.e.2.i.50 (v1.4.114) — NVOF teardown 細部 timing log,
    // 為 v1.4.112 quit-hang regression 找確切位置 (SDK call vs 純 Vulkan).
    using NofClock = std::chrono::steady_clock;
    auto nofStart = NofClock::now();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-TEARDOWN-NVOF] enter (m_NvOfHandle=%p Curr=%p Prev=%p Flow=%p)",
        m_NvOfHandle, m_NvOfHandleCurr, m_NvOfHandlePrev, m_NvOfHandleFlow);
    auto nofMs = [&]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            NofClock::now() - nofStart).count();
    };

    // §J.3.e.2.i.53 (v1.4.118) — stop NVOF dispatch worker FIRST. Drain queue
    // (worker finishes pending SDK calls), join worker thread. Must complete
    // BEFORE unregister + destroy resources to avoid worker accessing freed
    // SDK state.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-TEARDOWN-NVOF] nvOfWorkerStop start (t+%lldms)",
        (long long)nofMs());
    nvOfWorkerStop();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-TEARDOWN-NVOF] nvOfWorkerStop done (t+%lldms)",
        (long long)nofMs());

    // §B-NVOF Phase 3d — unregister resources before destroying handles.
    // Order: handles → images/memory → session.
    auto unregisterIfAny = [&](void*& h, const char* name) {
        if (!h || !m_NvOfHandle) return;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TEARDOWN-NVOF] nvOFUnregisterResourceVk(%s) start (t+%lldms)",
            name, (long long)nofMs());
        NV_OF_UNREGISTER_RESOURCE_PARAMS_VK params = {};
        params.hOFGpuBuffer = (NvOFGPUBufferHandle)h;
        funcList->nvOFUnregisterResourceVk(&params);
        h = nullptr;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TEARDOWN-NVOF] nvOFUnregisterResourceVk(%s) done (t+%lldms)",
            name, (long long)nofMs());
    };
    unregisterIfAny(m_NvOfHandleCurr, "Curr");
    unregisterIfAny(m_NvOfHandlePrev, "Prev");
    unregisterIfAny(m_NvOfHandleFlow, "Flow");
    unregisterIfAny(m_NvOfHandleFlowPrev, "FlowPrev");   // §J.3.e.2.i.48 v1.4.112

    if (m_Device != VK_NULL_HANDLE) {
        auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        if (getDevPa) {
            auto pfnDestroyImg     = (PFN_vkDestroyImage)getDevPa(m_Device, "vkDestroyImage");
            auto pfnDestroyView    = (PFN_vkDestroyImageView)getDevPa(m_Device, "vkDestroyImageView");
            auto pfnFreeMem        = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
            auto pfnDestroyBuf     = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
            auto pfnDestroySem     = (PFN_vkDestroySemaphore)getDevPa(m_Device, "vkDestroySemaphore");
            auto pfnDestroyCmdPool = (PFN_vkDestroyCommandPool)getDevPa(m_Device, "vkDestroyCommandPool");
            // §B-NVOF Phase 4a — release cross-queue execution resources.
            if (m_NvOfFlowStaging && pfnDestroyBuf) {
                pfnDestroyBuf(m_Device, m_NvOfFlowStaging, nullptr);
                m_NvOfFlowStaging = VK_NULL_HANDLE;
            }
            if (m_NvOfFlowStagingMem && pfnFreeMem) {
                pfnFreeMem(m_Device, m_NvOfFlowStagingMem, nullptr);
                m_NvOfFlowStagingMem = VK_NULL_HANDLE;
            }
            if (m_NvOfTimelineSem && pfnDestroySem) {
                pfnDestroySem(m_Device, m_NvOfTimelineSem, nullptr);
                m_NvOfTimelineSem = VK_NULL_HANDLE;
            }
            // m_NvOfCmdBuf freed implicitly when pool is destroyed.
            if (m_NvOfCmdPool && pfnDestroyCmdPool) {
                pfnDestroyCmdPool(m_Device, m_NvOfCmdPool, nullptr);
                m_NvOfCmdPool = VK_NULL_HANDLE;
                m_NvOfCmdBuf  = VK_NULL_HANDLE;
            }
            if (m_NvOfFlowImageView && pfnDestroyView) {
                pfnDestroyView(m_Device, m_NvOfFlowImageView, nullptr);
                m_NvOfFlowImageView = VK_NULL_HANDLE;
            }
#define DESTROY_IMG_MEM(img, mem)                                            \
            if (img && pfnDestroyImg) { pfnDestroyImg(m_Device, img, nullptr); img = VK_NULL_HANDLE; } \
            if (mem && pfnFreeMem)    { pfnFreeMem(m_Device, mem, nullptr);    mem = VK_NULL_HANDLE; }
            DESTROY_IMG_MEM(m_NvOfInputCurr,  m_NvOfInputCurrMem)
            DESTROY_IMG_MEM(m_NvOfInputPrev,  m_NvOfInputPrevMem)
            DESTROY_IMG_MEM(m_NvOfFlowImage,  m_NvOfFlowImageMem)
            DESTROY_IMG_MEM(m_NvOfFlowImagePrev, m_NvOfFlowImagePrevMem)  // §J.3.e.2.i.48 v1.4.112
#undef DESTROY_IMG_MEM
        }
    }

    if (m_NvOfHandle) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TEARDOWN-NVOF] nvOFDestroy start (t+%lldms)", (long long)nofMs());
        funcList->nvOFDestroy((NvOFHandle)m_NvOfHandle);
        m_NvOfHandle = nullptr;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TEARDOWN-NVOF] nvOFDestroy done (t+%lldms)", (long long)nofMs());
    }
    m_NvOfReady.store(false);
    m_NvOfWidth  = 0;
    m_NvOfHeight = 0;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-TEARDOWN-NVOF] exit (total t+%lldms)", (long long)nofMs());
}

// §J.3.e.2.i.53 (v1.4.118) — NVOF dispatch worker thread (Option B).
// Render thread push request 後立刻 return; worker pop + 呼叫 SDK +
// 更新 prof counters + 30-consec fail demote m_NvOfReady. 樂觀 swap
// 邏輯在 render thread 端 (Block B push 前 swap), 失敗時下幀 chain
// 讀 stale flow (1 frame artifact).
void VkFrucRenderer::nvOfWorkerStart()
{
    m_NvOfWorkerStop.store(false);
    m_NvOfWorker = std::thread(&VkFrucRenderer::nvOfWorkerLoop, this);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-NVOF] §J.3.e.2.i.53 worker thread started");
}

void VkFrucRenderer::nvOfWorkerStop()
{
    if (!m_NvOfWorker.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(m_NvOfWorkerMutex);
        m_NvOfWorkerStop.store(true);
    }
    m_NvOfWorkerCv.notify_all();
    m_NvOfWorker.join();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-NVOF] §J.3.e.2.i.53 worker thread joined");
}

// §J.3.e.2.i.60 (v1.4.127) — unified Vulkan FRUC autotier.
// Tier 決定 4 個 feature axis (NVOF/chainLv/ASYNC/RIFE). Pure lookup, no side effect.
// TRIPLE/DUAL 是 orthogonal axis 不在這裡決定 (chain_mean trigger, 既有邏輯).
VkFrucRenderer::VkFrucTierConfig VkFrucRenderer::tierConfig(VkFrucTier t)
{
    // §J.3.e.2.i.60 (v1.4.132) — redesigned. T2 改成 NVOF+chain_lv 1 (lightest
    // NVOF tier). T1 改成 no-NVOF+chain_lv 2 (for non-NVOF BALANCED).
    // NVOF GPU 降階路徑: T5→T4→T3→T2→T0→T-1 (skip T1, 不走 block-match).
    switch (t) {
        case VkFrucTier::T5:       return {true,  true,  3, true,  256};
        case VkFrucTier::T4:       return {true,  true,  3, true,  128};
        case VkFrucTier::T3:       return {true,  true,  2, true,  128};
        case VkFrucTier::T2:       return {true,  true,  1, false, 0};    // NEW: NVOF + chain_lv 1
        case VkFrucTier::T1:       return {false, true,  2, false, 0};    // NEW: no NVOF + chain_lv 2
        case VkFrucTier::T0:       return {false, false, 1, false, 0};
        case VkFrucTier::DISABLED:
        default:                   return {false, false, 0, false, 0};
    }
}

// §J.3.e.2.i.60 (v1.4.127) — detect initial tier cap from GPU capability.
// Called once at session init after capability probe done. Sets m_TierCap;
// runtime autotier 從 cap 開始往下走 (升 / 降 都受 cap 限制).
//
// 規則 (per docs/plans/J3e2i60_unified_autotier_v1.4.127.md):
//   - 沒 dedicated compute QF → 強制 T0 (single-cmd-buf SYNC only)
//   - vkfrucDetectedTier == QUALITY + 有 OF QF → T5
//   - vkfrucDetectedTier == QUALITY + 無 OF QF → T2 (no NVOF)
//   - vkfrucDetectedTier == BALANCED + 有 OF QF → T4
//   - vkfrucDetectedTier == BALANCED + 無 OF QF → T2
//   - vkfrucDetectedTier == PERFORMANCE → T2
//   - vkfrucDetectedTier == ENTRY → T1
//   - vkfrucDetectedTier == UNKNOWN → T1 (safe fallback)
//
// Env var override: VIPLE_VKFRUC_TIER_CAP=N (force cap, 0..5; -1=disable).
// Dev override 用, 不暴露 UI.
bool VkFrucRenderer::noOpticalFlow() const
{
    return (m_OpticalFlowQueueFamily == UINT32_MAX)
        || (qEnvironmentVariableIsSet("VIPLE_VKFRUC_NV_OF")
            && qEnvironmentVariableIntValue("VIPLE_VKFRUC_NV_OF") == 0);
}

void VkFrucRenderer::recordChainSampleMs(double chainMs, bool reportToOverlay)
{
    if (reportToOverlay) {
        FlatMv::noteFrucGpuMs(chainMs);
    }
    m_ChainMeanMsRing[m_ChainMeanMsRingIdx] = chainMs;
    m_ChainMeanMsRingIdx = (m_ChainMeanMsRingIdx + 1) % kChainRingSize;
    if (m_ChainMeanMsRingFilled < kChainRingSize) {
        m_ChainMeanMsRingFilled++;
    }
}

int VkFrucRenderer::detectInitialTierCap()
{
    // Cache lookup avoid 每次 init 都讀 env var.
    static const int s_EnvCapOverride = []() {
        if (qEnvironmentVariableIsSet("VIPLE_VKFRUC_TIER_CAP")) {
            return qEnvironmentVariableIntValue("VIPLE_VKFRUC_TIER_CAP");
        }
        return -2;  // sentinel: no override
    }();
    if (s_EnvCapOverride != -2) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TIER] §J.3.e.2.i.60 cap override via "
            "VIPLE_VKFRUC_TIER_CAP=%d (range -1..5)", s_EnvCapOverride);
        // Clamp 範圍以免亂值
        int v = s_EnvCapOverride;
        if (v < -1) v = -1;
        if (v >  5) v =  5;
        return v;
    }

    // 沒 dedicated compute QF → 連 ASYNC chain 都不能, cap = T0 (SYNC only).
    // 注意: m_FrucChainAsyncAvailable 在 createFrucComputeResources 後才會 set,
    // 此 helper 應該在 chain resources OK 之後叫.
    if (!m_FrucChainAsyncAvailable) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TIER] §J.3.e.2.i.60 no dedicated compute QF (or "
            "async chain setup failed), cap=T0 (single-cmd SYNC only)");
        return (int)VkFrucTier::T0;
    }

    // v1.4.154 §R2-δ-1: 拿掉 GPU heuristic tier mapping (硬體分類太粗),
    // 改成永遠從 T5 起跑, 讓 runtime autotier 依實測 chain_mean / chainBusy
    // / NVOF fails 動態降階. T2 → T1 → T0 → DISABLED 全部 latency-driven.
    // NVOF QF probe 仍是硬性 capability (沒 OF QF 就不能 NVOF), 不歸 tier 管.
    const bool hasOF = (m_OpticalFlowQueueFamily != UINT32_MAX);
    // §FRUC-XPLAT 2026-06-17 — non-NVOF (AMD/Intel, or NVOF env-disabled): RIFE is
    // the only felt path (no NVOF fast-path to prefer). Proven via NVOF-disabled
    // stream test that RIFE@128 stays engaged + healthy (30fps, no drops, decode
    // ~0.3ms), but RIFE@256 (T5, ~18ms TRIPLE) is too heavy → cap at T4 (RIFE@128)
    // so the autotier never promotes into the unshippable 256 path. (NVIDIA keeps
    // T5: NVOF dominates there anyway and RIFE is only a brief promote.)
    const bool noNvof = noOpticalFlow();
    const int cap = noNvof ? (int)VkFrucTier::T4 : (int)VkFrucTier::T5;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-TIER] §J.3.e.2.i.60 initial cap=T%d (latency-driven autotier, "
        "no hardware heuristic; hasOF=%d frucChainAsyncAvailable=%d)",
        cap, (int)hasOF, (int)m_FrucChainAsyncAvailable);
    return cap;
}

// §J.3.e.2.i.60 (v1.4.127) — unified autotier transition.
// 每 frame 在 chain measurement block 末叫一次. 讀 chain_mean / chainBusy /
// NVOF fails, 比對 thresholds + hysteresis, update m_CurrentTier.
// 取代之前 4 條獨立 autotier 分支 (DUAL↔TRIPLE 仍是 orthogonal 不在這).
//
// Downgrade thresholds (per docs/plans):
//   T5/T4 → T_{cur-1}: chain_mean > 8ms 持續 30 frame (chain_lv 降階 trigger)
//   T3 → T2: NVOF 連 fail 30 OR chainBusy mean > 14ms 持續 30 frame
//   T2 → T1: chain_mean > 8ms 持續 30 frame
//   T1 → T0: chainBusy mean > frameBudgetMs * 0.72 持續 30 frame
//   T0 → DISABLED: 60s 滾動視窗內進 T0 >= 3 次
// Upgrade: chain_mean < 2.5ms 持續 300 frame + 30s cool-down + cur < cap
// True-idle bypass: chain_mean < 1ms 連 600 frame → 直接跳到 cap
// DISABLED hold: 進入 5 分鐘後重試 cap
void VkFrucRenderer::runAutotierTransition()
{
    if (m_SrvAssistActive) {
        return;
    }
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();

    // Env var override: VIPLE_VKFRUC_TIER=N → 強制 tier, 跳過 autotier 邏輯
    static const int s_EnvTierForce = []() {
        if (qEnvironmentVariableIsSet("VIPLE_VKFRUC_TIER")) {
            return qEnvironmentVariableIntValue("VIPLE_VKFRUC_TIER");
        }
        return -2;
    }();
    // §REVIEW-1215 R067：不修——VIPLE_VKFRUC_TIER 強制檔位時直接 return，不會跑函式後段對 chain level／async／RIFE 的同步。
    // 只有開發用環境變數走得到（不是設定項）；把後段抽出來共用會動到檔位狀態機的轉移。
    if (s_EnvTierForce != -2) {
        int v = s_EnvTierForce;
        if (v < -1) v = -1;
        if (v >  5) v =  5;
        const int cur = m_CurrentTier.load();
        if (cur != v) {
            m_CurrentTier.store(v);
            m_TierEnteredMs = nowMs;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] T%d → T%d (env override "
                "VIPLE_VKFRUC_TIER=%d)", cur, v, s_EnvTierForce);
        }
        return;
    }

    const int cur = m_CurrentTier.load();
    int target = cur;

    // Compute chain_mean from existing ring (v1.4.84 既有).
    double chainMean = 0.0;
    if (m_ChainMeanMsRingFilled >= kChainRingSize) {
        double sum = 0.0;
        for (int i = 0; i < kChainRingSize; ++i) sum += m_ChainMeanMsRing[i];
        chainMean = sum / kChainRingSize;
    }
    // Compute chainBusy mean from existing ring (v1.4.121 既有).
    double chainBusy = 0.0;
    if (m_HandoffMsRingFilled >= kChainRingSize) {
        double sum = 0.0;
        for (int i = 0; i < kChainRingSize; ++i) sum += m_HandoffMsRing[i];
        chainBusy = sum / kChainRingSize;
    }
    const uint64_t nvOfFails = m_NvOfProfConsecFails.load(std::memory_order_relaxed);
    const double frameBudgetMs = 1000.0 / (double)m_StreamFps.load(std::memory_order_relaxed);

    // v1.4.155 §R2-ε-1: latency-driven autotier.
    // latencyMs = max(decodeMs, chainMs): 取兩者最大. decodeMs 反映 HEVC decoder
    // 壓力 (g_VkFrucDecodeLatencyMs 從 ffmpeg.cpp publish), chainMs 反映 FRUC
    // compute 壓力. 任一過大都該降階.
    const double decodeMsForTier = g_VkFrucDecodeLatencyMs.load(std::memory_order_relaxed);
    const double latencyMs = (decodeMsForTier > chainMean) ? decodeMsForTier : chainMean;
    const double demoteThreshMs  = frameBudgetMs * 0.40;
    const double promoteThreshMs = frameBudgetMs * 0.20;

    // DISABLED (T-1) hold: 5 分鐘後 retry cap.
    if (cur == (int)VkFrucTier::DISABLED) {
        if (nowMs - m_TierDisabledEnteredMs >= 300000) {
            target = m_TierCap;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] T-1 → T%d (5min hold passed, retry cap)",
                target);
            m_T0EnterTimes[0] = m_T0EnterTimes[1] = m_T0EnterTimes[2] = 0;
            m_T0EnterIdx = 0;
        }
        if (target != cur) {
            m_CurrentTier.store(target);
            m_TierEnteredMs = nowMs;
            m_TierTransitionCount.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }

    // v1.4.155 §R2-ε-1: 統一 latency-driven 升降階規則.
    //   Demote: latency > budget × 0.40 連 20 frame → cur - 1 (即時下降)
    //   Promote: latency < budget × 0.20 連 60 frame + 自上次 demote 10s 冷卻 → cur + 1
    //   NVOF SDK 30 連 fail → T0 (即時, capability 缺失非 latency)
    //   T0 → DISABLED: env var opt-in (R2-α-4 floor 規則)
    //
    // 計數器 (per-frame caller 維護):
    //   m_FramesAboveThreshold: latency > demote thresh
    //   m_FramesBelowThreshold: latency < promote thresh
    bool downgraded = false;
    // NVOF SDK fail 路徑 (T2/T3 需要 NVOF, fail 30 連 → T0)
    if ((cur == 2 || cur == 3) && nvOfFails >= 30) {
        target = 0;
        downgraded = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TIER] T%d → T0 (NVOF SDK 30 連 fail; nvofFails=%llu)",
            cur, (unsigned long long)nvOfFails);
    }
    // env-gated T0 → T-1 (急救)
    static const int s_AllowT1Demote = qEnvironmentVariableIntValue("VIPLE_VKFRUC_ALLOW_T1_DEMOTE");
    if (!downgraded && cur == 0 && s_AllowT1Demote != 0) {
        int hits = 0;
        for (int i = 0; i < 3; ++i) {
            if (m_T0EnterTimes[i] > 0 && nowMs - m_T0EnterTimes[i] < 60000) hits++;
        }
        if (hits >= 3) {
            target = (int)VkFrucTier::DISABLED;
            m_TierDisabledEnteredMs = nowMs;
            downgraded = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] T0 → T-1 (env-opt-in; 進 T0 三次/60s)");
        }
    }
    // §RIFE-TIER-BLIND：目前檔位開著 RIFE 時，chain 放不進一幀（rifetierpolicy.h：暖機之後連續兩個視窗都超標）
    // 才直接降到 T2，並把這場上限壓在 T2 不再升回。解碼延遲超標照舊走原本規則，不標記 RIFE 太慢。
    const bool rifeActive = (cur > 0)
        && tierConfig((VkFrucTier)cur).useRife
        && m_RifeNativeReady;
    // 三倍補幀一幀推論兩次，兩倍只推論一次（有非同步運算佇列時）：倍數一變，之前的樣本與數到的視窗都不能沿用。
    // 例：既有的動態降階（chain > 5 ms 連 30 幀就三倍退兩倍）剛生效時，樣本環裡還是三倍的耗時
    const bool rifeTripleNow = m_TripleMode && !m_DynamicDualDowngrade.load()
        && m_EffectiveRatio.load(std::memory_order_acquire) >= 3;
    if (rifeActive && rifeTripleNow != m_RifeJudgedTriple) {
        m_RifeJudge.restart(nowMs);
        m_ChainMeanMsRingFilled = 0;
        m_ChainMeanMsRingIdx = 0;
    }
    m_RifeJudgedTriple = rifeTripleNow;
    const bool chainSamplesReady = (m_ChainMeanMsRingFilled >= kChainRingSize);
    // §RIFE-TIER-FLAP：樣本還沒收滿時，把已收到的那幾筆的平均也交給判定（樣本環清掉後從第 0 格寫起，前 Filled 格就是新的）。
    // 一張就比一幀久的卡樣本收得慢，等到收滿之前解碼延遲早就把檔位打下去了
    double chainPartialMs = 0.0;
    if (!chainSamplesReady && m_ChainMeanMsRingFilled > 0) {
        double sum = 0.0;
        for (int i = 0; i < m_ChainMeanMsRingFilled; ++i) sum += m_ChainMeanMsRing[i];
        chainPartialMs = sum / m_ChainMeanMsRingFilled;
    }
    using RifeAction = RifeTierPolicy::Action;
    RifeAction rifeAction = m_RifeJudge.step({
        rifeActive,
        decodeMsForTier,
        chainMean,
        chainSamplesReady,
        m_ChainMeanMsRingFilled,
        chainPartialMs,
        frameBudgetMs,
        nowMs,
    });
    const double rifeSlowThreshMs = frameBudgetMs * RifeTierPolicy::kRifeChainDemoteRatio;
    // log 印判定實際看的數字：樣本收滿是 60 筆平均，等過頭還收不滿時是已收到那幾筆的平均
    const double rifeEvidenceMs = chainSamplesReady ? chainMean : chainPartialMs;
    if (rifeAction == RifeAction::DemoteToT2 && !downgraded && !m_RifeTripleFallbackTried && rifeTripleNow) {
        // 三倍補幀一幀推論兩次：先退回兩倍（有非同步運算佇列的卡就只推論一次）再重量，放得下就不必整場關掉 RIFE。
        // 只試一次：VIPLE_VKFRUC_DYNAMIC_TIER=0 會把兩倍又改回三倍，那種情況下一輪照常關掉
        m_RifeTripleFallbackTried = true;
        m_DynamicDualDowngrade.store(true);
        m_RifeJudgedTriple = false;  // 這次的重量由下面的 Remeasure 做，下一幀不必再重來一次
        m_LastDowngradeTime = now;
        m_FramesAboveThreshold = 0;
        m_FramesBelowThreshold = 0;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TIER] RIFE is too slow at 3x (chain %.2f ms > %.2f ms, frame budget %.2f ms) "
            "- dropping to 2x and measuring again",
            rifeEvidenceMs, rifeSlowThreshMs, frameBudgetMs);
        rifeAction = RifeAction::Remeasure;
    } else if (rifeAction == RifeAction::Remeasure) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TIER] RIFE looks slow (chain %.2f ms > %.2f ms, frame budget %.2f ms) "
            "- measuring again before deciding",
            rifeEvidenceMs, rifeSlowThreshMs, frameBudgetMs);
    }
    if (rifeAction == RifeAction::WarmingUp || rifeAction == RifeAction::Remeasure) {
        // 這段樣本不算（RIFE 剛打開時脈還沒升上來；或 60 筆平均可能只是被一次長停頓拉高）：丟掉重量。
        // 之後照 Hold 處理
        m_ChainMeanMsRingFilled = 0;
        m_ChainMeanMsRingIdx = 0;
        rifeAction = RifeAction::Hold;
    }

    if (!downgraded && rifeAction == RifeAction::DemoteToT2) {
        target = (int)VkFrucTier::T2;
        downgraded = true;
        if (m_TierCap > (int)VkFrucTier::T2) {
            m_TierCap = (int)VkFrucTier::T2;
        }
        // 清空舊 RIFE 樣本，避免降到 T2 後被誤判再降到 T0
        m_ChainMeanMsRingFilled = 0;
        m_ChainMeanMsRingIdx = 0;
        m_TierLatencyHighFrames = 0;
        m_TierLatencyLowFrames = 0;
        if (!m_RifeTooSlow) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] RIFE is too slow on this GPU "
                "(chain %.2f ms > %.2f ms, frame budget %.2f ms) "
                "- using block matching for the rest of this session",
                rifeEvidenceMs, rifeSlowThreshMs, frameBudgetMs);
            m_RifeTooSlow = true;
            // 三倍退成兩倍是為了讓 RIFE 放得下（上面那一次，或既有的「chain > 5 ms 連 30 幀」）。RIFE 這一場不再用了：
            // 放開，讓一般補幀從三倍重新評估——它一張只要 1～2 ms；太重時既有的規則會再退。不放開的話，檔位上限已經
            // 壓在 T2，升回三倍的條件（chain level 回到起始值）永遠不成立，選三倍的人整場只剩兩倍
            m_DynamicDualDowngrade.store(false);
            m_FramesAboveThreshold = 0;
            m_FramesBelowThreshold = 0;
        }
    } else if (rifeAction == RifeAction::Hold) {
        // RIFE 放得進一幀或樣本尚未收滿，跳過 0.40 降級與 §R2-ζ-3 extreme floor；
        // promote 低延遲計數仍照常累積——但樣本還沒收滿時 chainMean 是 0，不能拿來數（暖機與重量期間樣本環是空的）。
        // RIFE 開著時 T3～T5 的成本相同（chain level 只影響一般補幀那條路、推論尺寸在建立時就固定），升不升檔不影響耗時
        m_TierLatencyHighFrames = 0;
        if (chainSamplesReady && latencyMs < promoteThreshMs) {
            if (m_TierLatencyLowFrames < 1000) m_TierLatencyLowFrames++;
        } else {
            m_TierLatencyLowFrames = 0;
        }
    } else {
        // 維護 latency-driven counters (per-call increment, 每 frame call 一次).
        if (latencyMs > demoteThreshMs) {
            if (m_TierLatencyHighFrames < 1000) m_TierLatencyHighFrames++;
            m_TierLatencyLowFrames = 0;
        } else if (latencyMs < promoteThreshMs) {
            if (m_TierLatencyLowFrames < 1000) m_TierLatencyLowFrames++;
            m_TierLatencyHighFrames = 0;
        } else {
            // 中間地帶 — 兩邊 counter 都不漲, 但也不重置 (保持 hysteresis)
        }

        // §R2-ζ-3: extreme latency floor.
        // 正常降階（>budget×0.40 連 20 frame）從 T5 到 T0 最多需要 80×4=320 frame。
        // 極端過載（>budget×2.0）時等 320 frame 太久，直接 floor T0。
        // m_TierLatencyHighFrames 在 latency>demoteThreshMs（>0.40）時遞增，
        // 超過 2.0×budget 一定也超過 0.40×budget，所以可直接複用同一計數器。
        // §R2-ζ-3b (v1.5.249, startup grace): 啟動前 3s 的 decode-warmup spike
        // (例如首 IDR ~481ms) 會讓 latencyMs=max(decode,chain) 暴衝觸發 immediate
        // floor T→T0；但 (a) 那是瞬態、(b) 降 FRUC tier 只減 chain、救不了 decoder
        // warmup → 白白掉 ~12s 畫質才爬回。grace 內「只」跳過即時 floor；真正過載
        // 仍由下方 >=20 frame 的漸進 demote 接住 (gentle path 在 grace 內照跑)，故
        // 弱 GPU 不會失去保護，只是不再被單次啟動尖峰一步打到 T0。
        const bool inStartupGrace =
            (m_AutotierStartMs > 0) && (nowMs - m_AutotierStartMs < 3000);
        if (!downgraded && cur > 0
            && !inStartupGrace
            && latencyMs > frameBudgetMs * 2.0
            && m_TierLatencyHighFrames >= 3) {
            target = 0;
            downgraded = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] §R2-ζ-3 extreme floor T%d → T0 "
                "(latency=%.2fms > budget×2=%.2fms 連 3 frame; decode=%.2f chain=%.2f budget=%.2f)",
                cur, latencyMs, frameBudgetMs * 2.0, decodeMsForTier, chainMean, frameBudgetMs);
            m_TierLatencyHighFrames = 0;
            m_TierLatencyLowFrames = 0;
        }
        // 統一 latency-driven demote (cur > T0, 不降到 disable; T0 floor 由 R2-α-4 保護).
        // v1.4.156 §R2-ζ-2: 跳過 T1 (config 是 chainLv 2 + no NVOF, 比 T2 chainLv 1 還重,
        // demote 經過 T1 反向增加負擔). T2 直接 → T0, T1→T0 仍照走.
        if (!downgraded && cur > 0
            && latencyMs > demoteThreshMs
            && m_TierLatencyHighFrames >= 20) {
            target = (cur == 2) ? 0 : (cur - 1);  // T2 skip T1 直接 T0
            downgraded = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] T%d → T%d (latency=%.2fms > %.2fms (budget*0.40) "
                "連 20 frame; decode=%.2f chain=%.2f budget=%.2f)",
                cur, target, latencyMs, demoteThreshMs,
                decodeMsForTier, chainMean, frameBudgetMs);
            m_TierLatencyHighFrames = 0;
            m_TierLatencyLowFrames = 0;
        }
    }

    // 統一 latency-driven promote (cur < cap, 冷卻 10s 自上次 demote).
    // v1.4.156 §R2-ζ-2: 跳過 T1 (T0 直接 → T2). T1 永遠不會被 active 用到, 但仍
    // 保留 enum 給 cap 計算正確.
    if (!downgraded && cur < m_TierCap) {
        const auto sinceLastDemoteMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - m_LastDowngradeTime).count();
        const bool coolDownOk = (sinceLastDemoteMs >= 10000);
        if (coolDownOk && latencyMs < promoteThreshMs && m_TierLatencyLowFrames >= 60) {
            // §REVIEW-1215 R067：不修——上限是 T1 時（入門顯卡、未知顯卡，或主機協力補幀逾時退回），T0 會直接升到 T2、超過上限。
            // 這是 §R2-ζ-2 刻意的「跳過 T1」與上限之間的衝突：夾到上限就等於讓這些機器停在「永遠不會被用到」的 T1，
            // 夾回 T0 則永遠升不回去。哪一種對要有入門顯卡實測才能定，屬於檔位狀態機的轉移，不在這裡改。
            target = (cur == 0) ? 2 : (cur + 1);  // T0 skip T1 直接 T2
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-TIER] T%d → T%d (promote: latency=%.2fms < %.2fms "
                "(budget*0.20) 連 60 frame; decode=%.2f chain=%.2f budget=%.2f)",
                cur, target, latencyMs, promoteThreshMs,
                decodeMsForTier, chainMean, frameBudgetMs);
            m_TierLatencyHighFrames = 0;
            m_TierLatencyLowFrames = 0;
        }
    }

    // Apply transition
    if (target != cur) {
        m_CurrentTier.store(target);
        m_TierEnteredMs = nowMs;
        m_TierTransitionCount.fetch_add(1, std::memory_order_relaxed);
        // 進 T0 → 記錄到 T0 entry ring (給 T0→T-1 trigger 用)
        if (target == 0) {
            m_T0EnterTimes[m_T0EnterIdx] = nowMs;
            m_T0EnterIdx = (m_T0EnterIdx + 1) % 3;
        }
        // v1.4.155 §R2-ε-1: 只在 demote (target < cur) 才 stamp 冷卻時間,
        // promote 不重置 — promote 後若 latency 再升, demote 應立即 fire 不需冷卻.
        if (target < cur) {
            m_LastDowngradeTime = now;
        }
        // 任何 tier transition 都重置 latency counter (新 tier 換新觀察起點).
        m_TierLatencyHighFrames = 0;
        m_TierLatencyLowFrames = 0;
    }

    // §J.3.e.2.i.60 (v1.4.130) — sync m_EffectiveChainLevel + ASYNC/SYNC from tier
    // 每 frame. Tier 是 authoritative source; 舊 autotier (chain_lv 3→2→1 +
    // frucChainAsync→SYNC) 仍會獨立寫這些 state vars 但下幀就被 tier 覆寫.
    // 確保 render path 讀到的 chain_level + TempDisabled 跟 tier 結果一致.
    // T_DISABLED 不 sync (FRUC off, render 走 fallback).
    //
    // v1.4.154 §R2-δ-2: tier 同步同時 toggle m_RifeNativeReady.
    //   T3+ + RIFE pipeline 載入過 (m_RifeNative != nullptr) → ready=true.
    //   T2 以下 → ready=false (跳過 RIFE dispatch, 救 weak GPU 像 780M).
    //   Tier 升回 T3+ 時自動恢復 (pipeline 仍駐留, 不需要 re-init).
    const int finalTier = m_CurrentTier.load(std::memory_order_relaxed);
    if (finalTier != (int)VkFrucTier::DISABLED) {
        const auto cfgSync = tierConfig((VkFrucTier)finalTier);
        if (cfgSync.chainLevel >= 1) {
            m_EffectiveChainLevel.store(cfgSync.chainLevel, std::memory_order_relaxed);
        }
        // useAsync=false (T0) → TempDisabled=true (走 SYNC single-cmd);
        // useAsync=true (T1+) → TempDisabled=false (走 ASYNC 3-cmd chain).
        // 取代舊 chainBusy > 12ms 30 frame trigger; tier 控制更精準.
        m_FrucChainAsyncTempDisabled.store(!cfgSync.useAsync, std::memory_order_relaxed);
        // RIFE auto-toggle: tier 想要 RIFE + pipeline 已載入過 → ready.
        if (m_RifeNative != nullptr) {
            // §REVIEW-1104：RIFE 這場失敗過就不再打開（原本 tier 每格又設回 true，每格重試一次失敗的 RIFE）
            // §RIFE-TIER-BLIND：RIFE 太慢降回 T2 後這場也不再打開
            const bool newRifeReady = cfgSync.useRife && !m_RifeNativeFailed && !m_RifeTooSlow;
            if (m_RifeNativeReady != newRifeReady) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-TIER] tier=T%d → RIFE %s (auto by tier)",
                    finalTier, newRifeReady ? "ON" : "OFF");
                m_RifeNativeReady = newRifeReady;
                // §RIFE-TIER-BLIND：換了補幀方法，前一種方法的耗時樣本不能拿來判斷新的
                // （RIFE 約 10 ms 的樣本會讓剛降到 T2 的一般補幀被誤判再降到 T0）
                m_ChainMeanMsRingFilled = 0;
                m_ChainMeanMsRingIdx = 0;
            }
        }
    }
}

// §J.3.e.2.i.57 (v1.4.122) — adaptive latency-aware frame drop throttle.
// 偵測 latency 過某 threshold → 每 N frame 主動 skip chain (return true =
// renderFrame 立刻 early-return, decoder pull + display 不變).
// Latency = max(decodeMeanMs, chain_mean_ms): decodeMeanMs 來自 ffmpeg.cpp 每秒
// 更新的 atomic (反映 decoder + Pacer queue 累積延遲), chain_mean 來自 m_HandoffMsRing
// (本檔 chainBusy = partA + cmpDur + partC, 反映本 frame chain GPU 重不重).
// 5 階梯 + recovery hysteresis (5 秒內不降回較輕 step).
// User feedback: 「達到某個閥值時，每60幀丟1幀，達到下一個閥值變45幀丟1幀」.
// 實作 6 step (含 step 0 不 drop):
//    Step 0: latency <40ms  → N=0 (no drop)
//    Step 1: latency 40-60ms → N=120 (~0.83% drop, 5fps loss @ 60fps server)
//    Step 2: latency 60-100ms → N=60  (~1.67% drop, 10fps @ 60fps)
//    Step 3: latency 100-140ms → N=30 (~3.33% drop, 20fps @ 60fps)
//    Step 4: latency 140-180ms → N=20 (5.00% drop, 30fps @ 60fps)
//    Step 5: latency >180ms → N=10 (10.00% drop, 60fps @ 60fps, last-resort)
// Recovery: 升 step 無 hold (對 latency spike 立刻反應); 降 step 要 5s hold
// (avoid 在 threshold 邊界抖動).
bool VkFrucRenderer::computeLatencyThrottleDrop()
{
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();

    // §J.3.e.2.i.57.warmup v1.5.200 (Fix Q.3)：startup grace。第一批影格的
    // "decode latency" = (now - enqueueTimeUs) 含 ~1-2s 解碼器/Vulkan 初始化
    // 等待 + 排空 init 期間積壓的 catch-up → 一次性 spike（實測 ~1584ms），
    // 會把 throttle 誤推到 step 5 + 5s recovery hold → 啟動前 ~5 秒虛假丟幀
    // （畫面間歇性模糊/judder）。pipeline 在實時跑滿 grace 視窗前不啟用
    // throttle。grace 結束後 latency 已恢復穩態，throttle 才開始正常評估。
    constexpr int64_t kStartupGraceMs = 3000;
    if (m_ThrottleStartMs < 0) m_ThrottleStartMs = nowMs;
    if (nowMs - m_ThrottleStartMs < kStartupGraceMs) {
        m_LatencyThrottleStep = 0;
        m_LatencyThrottleCounter = 0;
        return false;  // grace 期間不丟幀
    }

    // --- 1) 算 latency = max(decodeMeanMs, chain_mean_ms) ---
    const double decodeMs = g_VkFrucDecodeLatencyMs.load(std::memory_order_relaxed);
    // chain_mean: m_HandoffMsRing 目前存 chainBusy ms (v1.4.121). 取已填的 ring
    // 算平均, 不夠就用 0 (warmup 不 throttle).
    double chainMs = 0.0;
    if (m_HandoffMsRingFilled >= kChainRingSize) {
        double sum = 0.0;
        for (int i = 0; i < kChainRingSize; ++i) sum += m_HandoffMsRing[i];
        chainMs = sum / kChainRingSize;
    }
    // Use parens around (std::max) to defeat Windows.h max macro contamination.
    const double latencyMs = (decodeMs > chainMs) ? decodeMs : chainMs;

    // §J.3.e.2.i.59 (v1.4.126) — slope-based step boost predictive throttle.
    // 把當前 latency 推進 8-entry ring, slope = (current - 8 frame 前) / 8.
    // ring 必須先填滿才算 slope, 避免 warmup 期間 (entries 預設 0) 誤判 spike.
    const double oldestLatencyMs = m_LatencyHistMs[m_LatencyHistIdx];
    m_LatencyHistMs[m_LatencyHistIdx] = latencyMs;
    m_LatencyHistIdx = (m_LatencyHistIdx + 1) & 7u;  // mod 8
    // §REVIEW-1215 R067：不修——ring 第一次繞回的那一次呼叫（暖機後第 8 幀），oldestLatencyMs 讀到的是還沒寫過的 0，
    // 斜率會被算成 latency/8，延遲高於 40 ms 時多升一級並進入 5 秒保持。只發生一次；但這是丟幀判定的輸入，
    // 改了會動到節流的行為，要跑串流對照丟幀統計才能確認沒有別的影響。
    if (!m_LatencyHistFilled && m_LatencyHistIdx == 0) m_LatencyHistFilled = true;
    const double slopeMsPerFrame = m_LatencyHistFilled
        ? (latencyMs - oldestLatencyMs) / 8.0
        : 0.0;

    // --- 2) latency → target step ---
    int targetStep;
    int dropEveryN;
    if      (latencyMs <  40.0) { targetStep = 0; dropEveryN = 0;   }
    else if (latencyMs <  60.0) { targetStep = 1; dropEveryN = 120; }
    else if (latencyMs < 100.0) { targetStep = 2; dropEveryN = 60;  }
    else if (latencyMs < 140.0) { targetStep = 3; dropEveryN = 30;  }
    else if (latencyMs < 180.0) { targetStep = 4; dropEveryN = 20;  }
    else                        { targetStep = 5; dropEveryN = 10;  }

    // §J.3.e.2.i.59 (v1.4.126) — slope-based step boost.
    // latency 快速上升時 (slope > 5ms/frame ≈ 300ms/sec) base step + 1;
    // 超陡 (> 10ms/frame ≈ 600ms/sec) + 2. cap step ≤ 5. 抓 transient
    // spike, 搶在 server-side 200ms IDR threshold 觸發前 ramp 上 throttle.
    // Env override: VIPLE_VKFRUC_THROTTLE_SLOPE_BOOST=0 退回 v1.4.125.
    static const int s_SlopeBoostEnabled = []() {
        return qEnvironmentVariableIsSet("VIPLE_VKFRUC_THROTTLE_SLOPE_BOOST")
            ? qEnvironmentVariableIntValue("VIPLE_VKFRUC_THROTTLE_SLOPE_BOOST") : 1;
    }();
    int stepBoost = 0;
    if (s_SlopeBoostEnabled != 0) {
        if      (slopeMsPerFrame > 10.0) stepBoost = 2;
        else if (slopeMsPerFrame >  5.0) stepBoost = 1;
    }
    if (stepBoost > 0) {
        int boostedStep = targetStep + stepBoost;
        if (boostedStep > 5) boostedStep = 5;
        if (boostedStep > targetStep) {
            targetStep = boostedStep;
            dropEveryN = (targetStep == 1) ? 120 :
                         (targetStep == 2) ? 60  :
                         (targetStep == 3) ? 30  :
                         (targetStep == 4) ? 20  : 10;
        }
    }

    // --- 3) Apply step transition with recovery hysteresis ---
    // 升 step (targetStep > current): 立即更新, stamp 新 enter time.
    // 降 step (targetStep < current): 只在進入 current step 已 >5s 才允許下降.
    constexpr int64_t kRecoveryHoldMs = 5000;
    int newStep = m_LatencyThrottleStep;
    if (targetStep > m_LatencyThrottleStep) {
        newStep = targetStep;
        m_LatencyThrottleStepEnteredMs = nowMs;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-THROTTLE] §J.3.e.2.i.57 step %d → %d "
            "(latency=%.1fms decodeRingMax=%.1f chain=%.1f slope=%+.2fms/frame "
            "boost=%d, drop every N=%d frame)",
            m_LatencyThrottleStep, newStep, latencyMs, decodeMs, chainMs,
            slopeMsPerFrame, stepBoost, dropEveryN);
    } else if (targetStep < m_LatencyThrottleStep) {
        const int64_t sinceEntered = nowMs - m_LatencyThrottleStepEnteredMs;
        if (sinceEntered >= kRecoveryHoldMs) {
            newStep = targetStep;
            m_LatencyThrottleStepEnteredMs = nowMs;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-THROTTLE] §J.3.e.2.i.57 step %d → %d "
                "(latency=%.1fms recovered, %lldms hold passed, drop every N=%d frame)",
                m_LatencyThrottleStep, newStep, latencyMs,
                (long long)sinceEntered,
                newStep == 0 ? 0 :
                newStep == 1 ? 120 : newStep == 2 ? 60 :
                newStep == 3 ? 30  : newStep == 4 ? 20 : 10);
        }
        // 還在 hold: 維持當前 step
    }
    m_LatencyThrottleStep = newStep;

    // --- 4) Drop decision based on CURRENT step (after transition) ---
    bool drop = false;
    if (newStep == 0) {
        m_LatencyThrottleCounter = 0;  // reset counter when not throttling
    } else {
        const int activeDropN = (newStep == 1) ? 120 :
                                (newStep == 2) ? 60  :
                                (newStep == 3) ? 30  :
                                (newStep == 4) ? 20  : 10;
        const uint32_t cnt = m_LatencyThrottleCounter++;
        drop = (cnt % activeDropN == 0);
        if (drop) {
            m_LatencyThrottleDroppedCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // --- 5) Periodic PROF log (60s window) ---
    // 在 helper 內印, 不被 drop / early-return 影響. 每 60s 印一次,
    // 不論 step / drops 有沒. 提供 user 看 throttle 狀態 + recovery 動向.
    static thread_local int64_t s_ThrottleLogLastMs = 0;
    if (s_ThrottleLogLastMs == 0) s_ThrottleLogLastMs = nowMs;
    if (nowMs - s_ThrottleLogLastMs >= 60000) {
        const uint64_t snapDrop = m_LatencyThrottleDroppedCount.exchange(0,
            std::memory_order_relaxed);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-THROTTLE-PROF] period=60s step=%d drops=%llu "
            "latency=%.1fms (decodeRingMax=%.1f chain=%.1f) "
            "slope=%+.2fms/frame (v1.4.126 boost: >5→+1, >10→+2) "
            "ladder: <40/40-60/60-100/100-140/140-180/>180ms → "
            "N=0/120/60/30/20/10",
            m_LatencyThrottleStep, (unsigned long long)snapDrop,
            latencyMs, decodeMs, chainMs, slopeMsPerFrame);
        s_ThrottleLogLastMs = nowMs;
    }
    return drop;
}

// §J.3.e.2.i.55 (v1.4.120) — Option E: NVOF skip throttling.
// 每 N 幀只 1 幀跑 NVOF (default N=2, env VIPLE_VKFRUC_NVOF_EVERY_N_FRAMES).
// 整合 4 個 gate: m_NvOfReady, worker in-flight (race guard v1.4.119), throttle
// counter (Option E), first-frame init exception (還沒交出去過工作時必須跑 partA
// copy init barrier UNDEFINED→GENERAL).
// 3 個 partA NvOf copy site (path D / HW chain / single-cmd, 互斥) 都呼叫此
// helper, counter 每 frame 在 1 個 site 加 1, throttle 行為一致.
bool VkFrucRenderer::computeNvOfActiveThisFrame()
{
    static const uint32_t s_NvOfEveryN = []() {
        int v = qEnvironmentVariableIntValue("VIPLE_VKFRUC_NVOF_EVERY_N_FRAMES");
        return v > 0 ? (uint32_t)v : 2u;  // default 2
    }();
    static std::atomic<bool> s_logged{false};
    bool exp = false;
    if (s_logged.compare_exchange_strong(exp, true)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-NVOF] §J.3.e.2.i.55 (v1.4.120) Option E NVOF throttle: "
            "every-N=%u frames (env VIPLE_VKFRUC_NVOF_EVERY_N_FRAMES, default 2). "
            "Goal: GPU 低 clock 時 chain_mean 穩定 <1ms (不依賴 GPU clock).",
            s_NvOfEveryN);
    }
    const uint32_t cnt = m_NvOfThrottleCounter++;
    const bool tickThisFrame = (cnt % s_NvOfEveryN == 0u);
    // §J.3.e.2.i.60 (v1.4.130) — tier gate: T0-T2 不用 NVOF, T-1 完全停用 FRUC.
    // 只有 T3-T5 走 NVOF path. tier=DISABLED 不會到這 (renderFrame top 已 early
    // return), 但保險也檢查一次. cfg.useNvOf 是 pure lookup, no atomic 開銷.
    const auto cfg = tierConfig((VkFrucTier)m_CurrentTier.load(std::memory_order_relaxed));
    if (!cfg.useNvOf) {
        return false;
    }
    return m_NvOfReady.load() &&
           (m_NvOfWorkerInFlight.load(std::memory_order_acquire) == 0
            || !m_NvOfTimeline.everHandedOff()) &&
           (tickThisFrame || !m_NvOfTimeline.everHandedOff());
}

// §J.3.e.2.i.54 (v1.4.119) — Bounded queue (drop-when-busy). 上一筆還在 in-flight
// (queue 內 OR worker SDK 正在跑) 就 drop 這筆 push. 避免無限堆積 + 避免 partA
// NvOf copy 跟 worker SDK call 跨 QF race (worker 還在讀 image, partA 又寫).
// Caller (render thread) 應該在 push 前先檢查 m_NvOfWorkerInFlight.load()==0,
// 並依結果 skip 整個 NVOF flow (含 partA 的 NvOf copy); 這裡也保留雙重 guard.
bool VkFrucRenderer::nvOfWorkerSubmit(const NvOfTimeline::Ticket& ticket,
                                       void* curr, void* prev, void* flow)
{
    {
        std::lock_guard<std::mutex> lk(m_NvOfWorkerMutex);
        if (m_NvOfWorkerInFlight.load(std::memory_order_acquire) != 0) {
            m_NvOfProfDroppedCount.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        m_NvOfWorkerQueue.push({ticket, curr, prev, flow});
        m_NvOfWorkerInFlight.store(1, std::memory_order_release);
    }
    m_NvOfWorkerCv.notify_one();
    return true;
}

namespace {
// §NVOF-TIMELINE：releaseAfterFailure() 要的三個動作，接到真的 timeline semaphore
struct NvOfTimelineHost {
    VkDevice                 device;
    VkSemaphore              semaphore;
    PFN_vkWaitSemaphores     pfnWait;
    PFN_vkSignalSemaphore    pfnSignal;
    const std::atomic<bool>& stop;

    NvOfTimeline::Wait waitValue(uint64_t value, uint64_t timeoutNs)
    {
        VkSemaphoreWaitInfo wi = {};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = 1;
        wi.pSemaphores = &semaphore;
        wi.pValues = &value;
        const VkResult vr = pfnWait(device, &wi, timeoutNs);
        return vr == VK_SUCCESS ? NvOfTimeline::Wait::Reached
             : vr == VK_TIMEOUT ? NvOfTimeline::Wait::TimedOut
                                : NvOfTimeline::Wait::Error;
    }
    bool signalValue(uint64_t value)
    {
        VkSemaphoreSignalInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        si.semaphore = semaphore;
        si.value = value;
        return pfnSignal(device, &si) == VK_SUCCESS;
    }
    bool stopRequested() const { return stop.load(); }
};
} // namespace

void VkFrucRenderer::nvOfWorkerLoop()
{
    auto* funcList = (NV_OF_VK_API_FUNCTION_LIST*)m_NvOfFuncList;
    if (!funcList) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-NVOF] §J.3.e.2.i.53 worker exit: null funcList");
        return;
    }
    while (true) {
        NvOfRequest req;
        {
            std::unique_lock<std::mutex> lk(m_NvOfWorkerMutex);
            m_NvOfWorkerCv.wait(lk, [this]() {
                return m_NvOfWorkerStop.load() || !m_NvOfWorkerQueue.empty();
            });
            if (m_NvOfWorkerStop.load() && m_NvOfWorkerQueue.empty()) {
                break;  // shutdown + drained
            }
            req = m_NvOfWorkerQueue.front();
            m_NvOfWorkerQueue.pop();
        }
        // Outside lock — actual SDK call.
        NV_OF_SYNC_VK waitSync = {};
        waitSync.semaphore = m_NvOfTimelineSem;
        waitSync.value     = req.ticket.in;
        NV_OF_SYNC_VK signalSync = {};
        signalSync.semaphore = m_NvOfTimelineSem;
        signalSync.value     = req.ticket.out;
        NV_OF_EXECUTE_INPUT_PARAMS_VK ofIn = {};
        ofIn.inputFrame      = (NvOFGPUBufferHandle)req.capturedCurr;
        ofIn.referenceFrame  = (NvOFGPUBufferHandle)req.capturedPrev;
        ofIn.disableTemporalHints = NV_OF_FALSE;
        ofIn.numWaitSyncs    = 1;
        ofIn.pWaitSyncs      = &waitSync;
        NV_OF_EXECUTE_OUTPUT_PARAMS_VK ofOut = {};
        ofOut.outputBuffer = (NvOFGPUBufferHandle)req.capturedFlow;
        ofOut.pSignalSync  = &signalSync;
        NV_OF_STATUS s = funcList->nvOFExecuteVk(
            (NvOFHandle)m_NvOfHandle, &ofIn, &ofOut);
        if (s == NV_OF_SUCCESS) {
            m_NvOfProfDispatchCount.fetch_add(1, std::memory_order_relaxed);
            m_NvOfProfConsecFails.store(0, std::memory_order_relaxed);
        } else {
            // §NVOF-TIMELINE（§REVIEW-1215 R067）：繪製執行緒送單後，下一幀的 submit 就在 GPU 上等 ticket.out。執行失敗時
            // 沒有人 signal，那個 submit 永遠不會跑，輪回同一個 slot 的 vkWaitForFences 也不會返回。這裡補上 signal
            // （順序與理由見 nvof_timeline.h）；那一幀用的是上一次的光流。成功的路徑沒有改。
            NvOfTimelineHost host{m_Device, m_NvOfTimelineSem, m_NvOfWaitSemaphores,
                                  m_NvOfSignalSemaphore, m_NvOfWorkerStop};
            const NvOfTimeline::Release rel = NvOfTimeline::releaseAfterFailure(host, req.ticket);
            if (rel == NvOfTimeline::Release::Failed || rel == NvOfTimeline::Release::Stopped) {
                // 補不上（裝置遺失）或正在結束：之後的 submit 不要再等這個 timeline
                m_NvOfReady.store(false);
            }
            m_NvOfProfFailCount.fetch_add(1, std::memory_order_relaxed);
            uint64_t newConsec = m_NvOfProfConsecFails.fetch_add(1, std::memory_order_relaxed) + 1;
            if (newConsec <= 3) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] nvOFExecuteVk failed (status=%d, V_in=%llu V_out=%llu): timeline %s, "
                    "using the previous flow", (int)s,
                    (unsigned long long)req.ticket.in, (unsigned long long)req.ticket.out,
                    NvOfTimeline::releaseName(rel));
            }
            if (newConsec >= 30 && m_NvOfReady.load()) {
                m_NvOfReady.store(false);
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF-PROF] §J.3.e.2.i.53 worker thread: 30 consecutive "
                    "nvOFExecuteVk fails (last status=%d), demoting m_NvOfReady=false, "
                    "本 session 改走 block-match", (int)s);
            }
        }
        // §J.3.e.2.i.54 (v1.4.119) — clear in-flight only AFTER SDK call returns.
        // 這是 render thread 用來判斷可不可以 push 下一筆 + 可不可以 partA 寫
        // NvOfInputCurr 的依據; 必須等 SDK call 真的回來才能 release.
        // §NVOF-TIMELINE：失敗時也要等補完 signal 才放行, 否則下一個 marker 可能先到.
        m_NvOfWorkerInFlight.store(0, std::memory_order_release);
    }
}

// §B-DUMP 2026-05-07 — fp32 planar RGB → uint8 packed RGBA.  Source layout:
// 3 contiguous planes [R-plane (W*H fp32)] [G-plane] [B-plane], each value
// nominally 0..1 (clamped here).  Output layout: W*H × RGBA (4 bytes / pixel),
// suitable for stbi_write_png.
void VkFrucRenderer::planarFp32RgbToUint8Rgba(const float* src, uint8_t* dst,
                                              uint32_t w, uint32_t h)
{
    const uint32_t plane = w * h;
    const float* rPlane = src;
    const float* gPlane = src + plane;
    const float* bPlane = src + 2u * plane;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t i = y * w + x;
            float r = rPlane[i];
            float g = gPlane[i];
            float b = bPlane[i];
            r = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
            g = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
            b = b < 0.0f ? 0.0f : (b > 1.0f ? 1.0f : b);
            const uint32_t o = i * 4u;
            dst[o + 0] = (uint8_t)(r * 255.0f + 0.5f);
            dst[o + 1] = (uint8_t)(g * 255.0f + 0.5f);
            dst[o + 2] = (uint8_t)(b * 255.0f + 0.5f);
            dst[o + 3] = 0xFF;
        }
    }
}

// §B-DUMP 2026-05-07 — best-effort init: read env var, alloc per-slot
// host-visible staging buffers, mkdir dump dir, spawn writer thread.
// Returns true if dump enabled (caller can short-circuit per-frame copy when
// false).  Failure non-fatal — disables m_DumpEnabled and lets the rest of
// the renderer run unaffected.
//
// Layout note: 2026-05-07 unified to flat single-dir naming
// (`frame_NNNN_real.bmp` / `frame_NNNN_interp.bmp`, or `_interp1` /
// `_interp2` for TRIPLE) to match D3D11VARenderer's dump format.  Older
// `all/` + `real/` subdir pair removed — caused asymmetric drops under
// writer-thread backpressure (real always pushed first, all/ entries
// systematically lost).
bool VkFrucRenderer::initFrameDump()
{
    QByteArray dirEnv = qgetenv("VIPLE_VKFRUC_DUMP_DIR");
    if (dirEnv.isEmpty()) {
        m_DumpEnabled = false;
        return false;
    }
    m_DumpDir = dirEnv.constData();
    int n = qEnvironmentVariableIntValue("VIPLE_VKFRUC_DUMP_FRAMES");
    if (n > 0) m_DumpFramesTotal = n;
    int delay = qEnvironmentVariableIntValue("VIPLE_VKFRUC_DUMP_DELAY_MS");
    if (delay > 0) m_DumpDelayMs = delay;
    using namespace std::chrono;
    m_DumpSessionStartMs = duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count();

    // mkdir dump dir (Windows _mkdir).  Tolerate "exists".  Flat layout
    // — no subdirs (see note in dtor comment above).
    auto mkdirIgnoreExists = [](const std::string& p) {
#ifdef Q_OS_WIN32
        _mkdir(p.c_str());
#else
        mkdir(p.c_str(), 0755);
#endif
    };
    mkdirIgnoreExists(m_DumpDir);

    // Reset flat-dir counter so each capture session starts at 0000.
    m_DumpDisplayCounter = 0;

    // Allocate staging buffers — sized for 1080p RGB fp32 (W*H*3*4 ≈ 25 MB).
    // Same alloc helper as createOpticalFlowSession but bound to
    // HOST_VISIBLE_COHERENT memory (no flush needed).
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateBuffer  = (PFN_vkCreateBuffer)getDevPa(m_Device, "vkCreateBuffer");
    auto pfnGetBufMemReq  = (PFN_vkGetBufferMemoryRequirements)getDevPa(m_Device, "vkGetBufferMemoryRequirements");
    auto pfnAllocMem      = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnBindBufMem    = (PFN_vkBindBufferMemory)getDevPa(m_Device, "vkBindBufferMemory");
    auto pfnMapMem        = (PFN_vkMapMemory)getDevPa(m_Device, "vkMapMemory");
    auto pfnGetPdMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateBuffer || !pfnGetBufMemReq || !pfnAllocMem || !pfnBindBufMem
        || !pfnMapMem || !pfnGetPdMemProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-DUMP] PFN load failed — disabling dump");
        return false;
    }
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(m_PhysicalDevice, &memProps);
    // §B-DUMP — CRUCIAL: prefer HOST_CACHED.  Without HOST_CACHED, NV
    // driver maps coherent-only memory as Write-Combine, where CPU reads
    // are ~200MB/s (uncached burst).  Reading 25MB staging at WC speed =
    // 125ms — render thread chokes at 1-3fps during capture.  HOST_CACHED
    // gives ~10GB/s reads (50× faster).  Most dGPUs expose CACHED+COHERENT;
    // fall back to coherent-only (slow but correct) if not.
    auto findHostVisibleType = [&](uint32_t bits) -> int {
        const VkMemoryPropertyFlags preferred =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        const VkMemoryPropertyFlags fallback =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & preferred) == preferred) {
                return (int)i;
            }
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-DUMP] no HOST_CACHED memory available — "
                    "falling back to WC; expect render-thread slowdown during dump");
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & fallback) == fallback) {
                return (int)i;
            }
        }
        return -1;
    };

    // Use exact source dimensions (matching m_FrucCurrRgbBuf alloc size in
    // createFrucComputeResources).  Fall back to 1080p if not yet stamped.
    uint32_t srcW = m_FrucSrcWidth  ? m_FrucSrcWidth  : 1920;
    uint32_t srcH = m_FrucSrcHeight ? m_FrucSrcHeight : 1080;
    m_DumpStagingSize = (VkDeviceSize)srcW * srcH * 3 * sizeof(float);

    auto allocStaging = [&](VkBuffer& outBuf, VkDeviceMemory& outMem, void*& outMap) -> bool {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size  = m_DumpStagingSize;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Device, &bci, nullptr, &outBuf) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        pfnGetBufMemReq(m_Device, outBuf, &mr);
        int idx = findHostVisibleType(mr.memoryTypeBits);
        if (idx < 0) return false;
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize  = mr.size;
        mai.memoryTypeIndex = (uint32_t)idx;
        if (pfnAllocMem(m_Device, &mai, nullptr, &outMem) != VK_SUCCESS) return false;
        if (pfnBindBufMem(m_Device, outBuf, outMem, 0) != VK_SUCCESS) return false;
        if (pfnMapMem(m_Device, outMem, 0, VK_WHOLE_SIZE, 0, &outMap) != VK_SUCCESS) return false;
        return true;
    };
    bool ok = true;
    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
        ok = ok && allocStaging(m_DumpStagingReal[s],    m_DumpStagingRealMem[s],    m_DumpStagingRealMap[s]);
        ok = ok && allocStaging(m_DumpStagingInterp1[s], m_DumpStagingInterp1Mem[s], m_DumpStagingInterp1Map[s]);
        ok = ok && allocStaging(m_DumpStagingInterp2[s], m_DumpStagingInterp2Mem[s], m_DumpStagingInterp2Map[s]);
    }

    // §B-DUMP MV — separate alloc with smaller size (mvW*mvH*2*int).
    m_DumpStagingMvSize = (VkDeviceSize)m_FrucMvWidth * m_FrucMvHeight * 2u * sizeof(int);
    auto allocMvStaging = [&](VkBuffer& outBuf, VkDeviceMemory& outMem, void*& outMap) -> bool {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size  = m_DumpStagingMvSize;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Device, &bci, nullptr, &outBuf) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        pfnGetBufMemReq(m_Device, outBuf, &mr);
        int idx = findHostVisibleType(mr.memoryTypeBits);
        if (idx < 0) return false;
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize  = mr.size;
        mai.memoryTypeIndex = (uint32_t)idx;
        if (pfnAllocMem(m_Device, &mai, nullptr, &outMem) != VK_SUCCESS) return false;
        if (pfnBindBufMem(m_Device, outBuf, outMem, 0) != VK_SUCCESS) return false;
        if (pfnMapMem(m_Device, outMem, 0, VK_WHOLE_SIZE, 0, &outMap) != VK_SUCCESS) return false;
        return true;
    };
    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
        ok = ok && allocMvStaging(m_DumpStagingMv[s], m_DumpStagingMvMem[s], m_DumpStagingMvMap[s]);
    }
    if (!ok) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-DUMP] staging buffer alloc failed — disabling dump");
        teardownFrameDump();
        return false;
    }

    // Spawn writer thread.
    m_DumpWriterStop.store(false, std::memory_order_release);
    m_DumpWriterThread = std::thread([this]() {
        for (;;) {
            DumpJob job;
            {
                std::unique_lock<std::mutex> lk(m_DumpQueueMutex);
                m_DumpQueueCv.wait(lk, [&] {
                    return !m_DumpQueue.empty()
                        || m_DumpWriterStop.load(std::memory_order_acquire);
                });
                if (m_DumpQueue.empty()) break;  // stop requested
                job = std::move(m_DumpQueue.front());
                m_DumpQueue.pop();
            }
            // §B-DUMP — BMP not PNG.  PNG @ level 8 = 100-200ms / 1080p frame
            // → writer thread can't keep up at 60fps × 2-3 buffers = 120-180
            // BMPs/sec.  BMP is uncompressed (~5ms encode, file ~8MB).  Disk
            // usage trade-off acceptable for short diagnostic capture.
            int rc = stbi_write_bmp(job.path.c_str(),
                                    (int)job.width, (int)job.height, 4,
                                    job.rgba.data());
            if (rc == 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-DUMP] stbi_write_bmp failed for %s",
                            job.path.c_str());
            } else {
                // Log every write for visibility (volume is low: <= ~30 BMPs).
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-DUMP] wrote %s",
                            job.path.c_str());
            }
            ++m_DumpFramesWritten;
        }
    });

    m_DumpEnabled = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-DUMP] enabled — dir='%s' frames=%d delay=%lldms "
                "format=BMP queueCap=%zu (staging %u×%u fp32 RGB ≈ %llu MB × "
                "%u buffers, mem-type=HOST_CACHED preferred)",
                m_DumpDir.c_str(), m_DumpFramesTotal,
                (long long)m_DumpDelayMs, kDumpQueueCap,
                srcW, srcH,
                (unsigned long long)(m_DumpStagingSize / (1024 * 1024)),
                kFrucFramesInFlight * 3u);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-DUMP] NOTE: dump captures the EXACT same "
                "interp output as live streaming.  For low-motion content "
                "(static desktop, sub-pixel motion) the production Balanced "
                "mode collapses interp to curr, so 'interp ≈ real' is expected. "
                "To see clear ghosting proof FRUC chain runs, add "
                "VIPLE_VKFRUC_WARP_NO_MV=1 (forces 50/50 cross-fade, ignores MV).");
    return true;
}

void VkFrucRenderer::teardownFrameDump()
{
    // Signal writer thread to drain + stop.
    if (m_DumpWriterThread.joinable()) {
        m_DumpWriterStop.store(true, std::memory_order_release);
        m_DumpQueueCv.notify_all();
        m_DumpWriterThread.join();
    }
    // Free GPU resources.
    if (m_Device != VK_NULL_HANDLE && m_pfnGetInstanceProcAddr) {
        auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnDestroyBuf = getDevPa ? (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer") : nullptr;
        auto pfnFreeMem    = getDevPa ? (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory") : nullptr;
        auto pfnUnmap      = getDevPa ? (PFN_vkUnmapMemory)getDevPa(m_Device, "vkUnmapMemory") : nullptr;
        for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
#define DESTROY_DUMP_STAGING(buf, mem, map)                                 \
            if (map && pfnUnmap) { pfnUnmap(m_Device, mem); map = nullptr; } \
            if (buf && pfnDestroyBuf) { pfnDestroyBuf(m_Device, buf, nullptr); buf = VK_NULL_HANDLE; } \
            if (mem && pfnFreeMem)    { pfnFreeMem(m_Device, mem, nullptr);    mem = VK_NULL_HANDLE; }
            DESTROY_DUMP_STAGING(m_DumpStagingReal[s],    m_DumpStagingRealMem[s],    m_DumpStagingRealMap[s])
            DESTROY_DUMP_STAGING(m_DumpStagingInterp1[s], m_DumpStagingInterp1Mem[s], m_DumpStagingInterp1Map[s])
            DESTROY_DUMP_STAGING(m_DumpStagingInterp2[s], m_DumpStagingInterp2Mem[s], m_DumpStagingInterp2Map[s])
            DESTROY_DUMP_STAGING(m_DumpStagingMv[s],       m_DumpStagingMvMem[s],       m_DumpStagingMvMap[s])
#undef DESTROY_DUMP_STAGING
        }
    }
    // Reset slot records.
    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
        m_DumpSlotRec[s] = { -1, false };
    }
    m_DumpEnabled = false;
}

// §B-DUMP — flush pending dump record at slot fence-wait reuse point.
// Caller has just done WaitForFences(m_SlotInFlightFence[slotIdx]) → GPU
// finished writing m_DumpStaging*[slotIdx]; host-coherent so no flush.
//
// Cost: ~3-8ms per call on render thread (fp32→uint8 conversion of 2-3
// 1080p planes).  Runs only N times during 1s capture window — after
// capture done, m_DumpFramesQueued >= total and we still flush remaining
// pending records (drain ring), then quietly skip on subsequent calls.
void VkFrucRenderer::flushDumpSlotIfPending(uint32_t slotIdx)
{
    if (!m_DumpEnabled) return;
    if (slotIdx >= kFrucFramesInFlight) return;
    DumpSlotRec rec = m_DumpSlotRec[slotIdx];
    if (rec.serverFrameIdx < 0) return;

    const uint32_t srcW = m_FrucSrcWidth  ? m_FrucSrcWidth  : 1920;
    const uint32_t srcH = m_FrucSrcHeight ? m_FrucSrcHeight : 1080;
    const size_t  rgbaBytes = (size_t)srcW * srcH * 4u;
    char nbuf[64] = {};

    // §B-DUMP layout (matches D3D11VARenderer.dumpBackbufferIfActive
    // 2026-05-07): single flat dir, monotonic counter, suffix tells type.
    // Sorted by name → display order:
    //   DUAL   (60→120): file 2N = real_N,            file 2N+1 = interp(N,N+1)
    //   TRIPLE (60→180): file 3N = real_N,            file 3N+1 = interp1, file 3N+2 = interp2
    // analyze_fruc_compare.py's existing D3D11 forward-indexing path
    // (interp at slot 2N+1 = mid(real_2N, real_2N+2)) just works with
    // this layout — no vkfruc-specific code path needed downstream.
    //
    // First-cycle skip: we drop the interp(s) on the very first cycle
    // (when counter == 0 going in, i.e. no real has been committed yet)
    // because prev is undefined at that point so the warp output is
    // garbage.  This mirrors NvOFFRUC's behavior (`hasInterp=false` on
    // its first call) — D3D11 dump skips the first interp the same way.
    // Result: file 0 is always real_0.
    //
    // Atomicity: previous design enqueued 3 (DUAL: 1 real + 2 all/) jobs
    // independently into the queue.  When writer-thread couldn't keep up,
    // each enqueue's `size >= cap` check made an independent drop decision,
    // and because real/ was always pushed first it would systematically
    // succeed while subsequent all/ jobs got dropped — so users saw
    // real=55 / all=38 even though both should have been the same multiple
    // of server-frame count.  Fix: build all candidates outside the queue
    // lock, then take the lock once and either commit them all or drop
    // them all.  Counter only advances on commit.
    DumpJob candidates[3];
    // §REVIEW-1215 R067：不修——dump 是 VIPLE_VKFRUC_DUMP_DIR 才啟用的開發診斷功能，三件事都只影響 dump 的輸出：
    // (1) 這裡與上面 nbuf 的固定長度緩衝區在目錄很長時會截斷檔名（snprintf 不會寫出界）；(2) planarFp32RgbToUint8Rgba 與
    // MV 統計遇到 NaN／INT_MIN 的結果未定義；(3) 是否 triple 只看 m_TripleMode，沒看動態降級。不影響串流；
    // 檔名格式與數值是離線驗測在用的輸出，改了要先核對讀這些檔案的工具，這一輪不動。
    char    candPaths[3][96] = {};
    int     candCount = 0;

    auto buildCandidate = [&](const float* src, const char* path) {
        DumpJob& job = candidates[candCount];
        job.width  = srcW;
        job.height = srcH;
        job.rgba.resize(rgbaBytes);
        planarFp32RgbToUint8Rgba(src, job.rgba.data(), srcW, srcH);
        job.path = path;
        ++candCount;
    };

    int        tentativeCounter = m_DumpDisplayCounter;
    const bool firstCycle       = (m_DumpDisplayCounter == 0);

    // Within each non-first cycle: interp(s) FIRST, then real — matches
    // display order (interp shows between prev real and curr real, then
    // curr real shows last).  Sorted by filename this produces the
    // alternating pattern downstream tools expect:
    //   firstCycle (no prev → no interp): file 0 = real_0
    //   cycle 1: file 1 = interp(0,1),                file 2 = real_1
    //   cycle 2: file 3 = interp(1,2),                file 4 = real_2
    //   ...
    // → file 2N = real_N, file 2N+1 = interp(real_2N, real_2N+2).  Same
    // forward-indexing convention as D3D11VARenderer dumps.

    if (!firstCycle) {
        if (rec.wasTriple) {
            snprintf(candPaths[0], sizeof(candPaths[0]),
                     "%s/frame_%04d_interp1.bmp", m_DumpDir.c_str(), tentativeCounter++);
            buildCandidate((const float*)m_DumpStagingInterp1Map[slotIdx], candPaths[0]);

            snprintf(candPaths[1], sizeof(candPaths[1]),
                     "%s/frame_%04d_interp2.bmp", m_DumpDir.c_str(), tentativeCounter++);
            buildCandidate((const float*)m_DumpStagingInterp2Map[slotIdx], candPaths[1]);
        } else {
            snprintf(candPaths[0], sizeof(candPaths[0]),
                     "%s/frame_%04d_interp.bmp", m_DumpDir.c_str(), tentativeCounter++);
            buildCandidate((const float*)m_DumpStagingInterp1Map[slotIdx], candPaths[0]);
        }
    }

    // Real (always — present last in the cycle).
    char* realPath = candPaths[candCount];
    snprintf(realPath, sizeof(candPaths[0]),
             "%s/frame_%04d_real.bmp", m_DumpDir.c_str(), tentativeCounter++);
    buildCandidate((const float*)m_DumpStagingRealMap[slotIdx], realPath);

    // Atomic commit-or-drop under the queue lock.
    bool dropped = false;
    size_t queueSizeForLog = 0;
    {
        std::lock_guard<std::mutex> lk(m_DumpQueueMutex);
        if (m_DumpQueue.size() + (size_t)candCount > kDumpQueueCap) {
            dropped = true;
            queueSizeForLog = m_DumpQueue.size();
        } else {
            for (int i = 0; i < candCount; ++i) {
                m_DumpQueue.push(std::move(candidates[i]));
            }
            m_DumpDisplayCounter = tentativeCounter;
        }
    }
    if (dropped) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-DUMP] queue full (%zu/%zu) — dropping whole "
            "frame (%d entries; counter held at %d, server frame=%d)",
            queueSizeForLog, kDumpQueueCap, candCount,
            m_DumpDisplayCounter, rec.serverFrameIdx);
    } else {
        m_DumpQueueCv.notify_all();
    }

    // §B-DUMP MV — analyze MV buffer + write summary.  Format: int32 pairs
    // (mvX, mvY) in Q1 (×2 of pixel value, so mv=2 means 1 pixel actual).
    if (m_DumpStagingMvMap[slotIdx] && m_FrucMvWidth && m_FrucMvHeight) {
        const int32_t* mvData = (const int32_t*)m_DumpStagingMvMap[slotIdx];
        const uint32_t mvCount = m_FrucMvWidth * m_FrucMvHeight;
        int zeros = 0, nonzeros = 0;
        int maxAbsX = 0, maxAbsY = 0;
        long long sumAbsX = 0, sumAbsY = 0;
        for (uint32_t i = 0; i < mvCount; ++i) {
            int x = mvData[i * 2 + 0];
            int y = mvData[i * 2 + 1];
            if (x == 0 && y == 0) ++zeros; else ++nonzeros;
            int ax = x < 0 ? -x : x;
            int ay = y < 0 ? -y : y;
            sumAbsX += ax; sumAbsY += ay;
            if (ax > maxAbsX) maxAbsX = ax;
            if (ay > maxAbsY) maxAbsY = ay;
        }
        double meanAbsX = (double)sumAbsX / mvCount;
        double meanAbsY = (double)sumAbsY / mvCount;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-DUMP-MV] frame=%d mv=%ux%u zero=%d/%d (%.1f%%) "
            "nonzero=%d mean|x|=%.2f mean|y|=%.2f max|x|=%d max|y|=%d "
            "(Q1 units: 1 LSB = 0.5 pixel; >=2 needed for warp to engage)",
            rec.serverFrameIdx, m_FrucMvWidth, m_FrucMvHeight,
            zeros, mvCount, 100.0 * zeros / mvCount, nonzeros,
            meanAbsX, meanAbsY, maxAbsX, maxAbsY);

        // Also save the raw MV buffer as a binary file for later analysis.
        snprintf(nbuf, sizeof(nbuf), "%s/mv_frame_%04d.bin",
                 m_DumpDir.c_str(), rec.serverFrameIdx);
        FILE* fp = fopen(nbuf, "wb");
        if (fp) {
            fwrite(mvData, 1, (size_t)m_DumpStagingMvSize, fp);
            fclose(fp);
        }
    }

    // Slot consumed — clear so we don't re-enqueue if writer thread is slow.
    m_DumpSlotRec[slotIdx] = { -1, false };

    // Done log: when both queue full + ring drained.
    if (!m_DumpDoneLogged
        && m_DumpFramesQueued >= m_DumpFramesTotal) {
        bool allDrained = true;
        for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
            if (m_DumpSlotRec[s].serverFrameIdx >= 0) { allDrained = false; break; }
        }
        if (allDrained) {
            m_DumpDoneLogged = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-DUMP] capture complete — %d server frames "
                "queued for PNG encode (PNG writer thread continues to drain "
                "queue in background)", m_DumpFramesQueued);
        }
    }
}

bool VkFrucRenderer::createSwapchain()
{
    auto pfnGetSurfCaps = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    auto pfnGetSurfFmts = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    auto pfnGetSurfModes = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    if (!pfnGetSurfCaps || !pfnGetSurfFmts || !pfnGetSurfModes || !pfnGetDeviceProcAddr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b PFN load (instance) failed");
        return false;
    }
    auto pfnCreateSwapchain = (PFN_vkCreateSwapchainKHR)pfnGetDeviceProcAddr(
        m_Device, "vkCreateSwapchainKHR");
    auto pfnGetSwapImgs = (PFN_vkGetSwapchainImagesKHR)pfnGetDeviceProcAddr(
        m_Device, "vkGetSwapchainImagesKHR");
    auto pfnCreateImgView = (PFN_vkCreateImageView)pfnGetDeviceProcAddr(
        m_Device, "vkCreateImageView");
    if (!pfnCreateSwapchain || !pfnGetSwapImgs || !pfnCreateImgView) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b PFN load (device) failed");
        return false;
    }

    VkSurfaceCapabilitiesKHR caps = {};
    if (pfnGetSurfCaps(m_PhysicalDevice, m_Surface, &caps) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed");
        return false;
    }

    // Image count.  Default: minImageCount + 1 for triple buffering.
    // Dual-present (i.4.2/i.5) needs at least 4 images so vkAcquireNextImageKHR
    // doesn't block — we acquire 2 per frame, present 2 per frame, with FIFO
    // only ~3 in flight at a time leaves no headroom for source-rate jitter.
    //
    // §J.3.e.2.i.8 Phase 1.5c — ONLY mode (synth-frame Pacer drive at network
    // packet rate, ~60-90fps) needs deeper swapchain to absorb submission /
    // present rate variance.  3 images @ IMMEDIATE present caused
    // vkAcquireNextImageKHR to fail with NOT_READY after ~60 frames in
    // v1.3.279 testing (no spare images while previous presents in flight).
    // Bump to minImageCount + 4 → typically 5-6 images with maxImageCount cap.
    uint32_t imageCount = caps.minImageCount + 1;
    if (m_DualMode) {
        // (std::max) parens defeat Windows.h max() macro pollution.
        uint32_t want = caps.minImageCount + 2;  // = 4 typically
        if (want > imageCount) imageCount = want;
    }
    if (m_TripleMode) {
        // §B2 2026-05-06 — TRIPLE 60→180 acquires 3 images per frame →
        // need minImageCount + 3 (typically 5) to keep vkAcquireNextImageKHR
        // from blocking when previous frame's 3 presents still in flight.
        uint32_t want = caps.minImageCount + 3;  // = 5 typically
        if (want > imageCount) imageCount = want;
    }
    // §J.3.e.2.i.8 Phase 1.7e — see ctor comment; env renamed to *_DANGEROUS.
    static const bool s_onlyModeForSwapDepth =
        qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_DECODE_ONLY_DANGEROUS") != 0;
    if (s_onlyModeForSwapDepth) {
        uint32_t want = caps.minImageCount + 4;  // = ~6 typically
        if (want > imageCount) imageCount = want;
    }
    if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount)
        imageCount = caps.maxImageCount;

    // Extent: prefer surface's currentExtent; fall back to SDL's window
    // size if currentExtent is { 0xFFFFFFFF, 0xFFFFFFFF } (some drivers
    // signal "renderer chooses" with that value).
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) {
        int w = 0, h = 0;
        SDL_Vulkan_GetDrawableSize(m_Window, &w, &h);
        extent.width  = (uint32_t)w;
        extent.height = (uint32_t)h;
    }
    m_SwapchainExtent = extent;

    // Format: pick BGRA8 SRGB / UNORM if available, else first.
    uint32_t fmtCount = 0;
    pfnGetSurfFmts(m_PhysicalDevice, m_Surface, &fmtCount, nullptr);
    if (fmtCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b no supported surface formats");
        return false;
    }
    std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
    // §REVIEW-1215 R067：第二次查詢失敗時 fmts 是全 0（VK_FORMAT_UNDEFINED），原本照樣拿去建 swapchain；改成直接走失敗路徑
    const VkResult fmtVr = pfnGetSurfFmts(m_PhysicalDevice, m_Surface, &fmtCount, fmts.data());
    if (fmtVr < 0 || fmtCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b vkGetPhysicalDeviceSurfaceFormatsKHR failed (%d)", (int)fmtVr);
        return false;
    }
    fmts.resize(fmtCount);
    VkSurfaceFormatKHR chosen = fmts[0];
    for (const auto& f : fmts) {
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM
            && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = f; break;
        }
    }
    m_SwapchainFormat     = chosen.format;
    m_SwapchainColorSpace = chosen.colorSpace;

    // Present mode selection.
    //   • Single-present (no DUAL):    IMMEDIATE → MAILBOX → FIFO (low latency)
    //   • Dual-present (m_DualMode):   FIFO REQUIRED — IMMEDIATE makes the
    //     second present overwrite the first almost instantly, killing
    //     the interp+real alternation.  FIFO locks 2 presents to 2
    //     consecutive vsync slots → 60 Hz panel sees true 60fps display.
    //   • ONLY mode:                   MAILBOX → FIFO (avoid IMMEDIATE — at
    //     synth-frame submission rate of 60-90fps, IMMEDIATE backlogs the
    //     swapchain since each present is queued without replacing.  MAILBOX
    //     keeps the latest frame and discards older ones, so acquire never
    //     starves.  Falls back to FIFO if MAILBOX unsupported on this
    //     surface — also fine, lower latency penalty than IMMEDIATE backlog.)
    //   • VIPLE_VK_FRUC_VSYNC=1 forces FIFO regardless (legacy).
    uint32_t modeCount = 0;
    pfnGetSurfModes(m_PhysicalDevice, m_Surface, &modeCount, nullptr);
    std::vector<VkPresentModeKHR> modes(modeCount);
    // §REVIEW-1215 R067：查詢失敗時 modes 是全 0，而 0 剛好是 VK_PRESENT_MODE_IMMEDIATE_KHR，會被當成有支援；
    // 失敗就清空，下面自然落到一定支援的 FIFO（不新增失敗點）
    if (pfnGetSurfModes(m_PhysicalDevice, m_Surface, &modeCount, modes.data()) < 0) {
        modeCount = 0;
    }
    modes.resize(modeCount);
    VkPresentModeKHR pmode = VK_PRESENT_MODE_FIFO_KHR;  // always supported per spec
    bool wantVsync = m_DualMode || qEnvironmentVariableIntValue("VIPLE_VK_FRUC_VSYNC");
    // §J.3.e.2.i.8 Phase 1.7e — see ctor comment; env renamed to *_DANGEROUS.
    static const bool s_onlyModeForPresent =
        qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_DECODE_ONLY_DANGEROUS") != 0;
    if (s_onlyModeForPresent && !wantVsync) {
        // ONLY mode: prefer MAILBOX (no backlog) over IMMEDIATE (backlogs at
        // high submit rate → swapchain over-acquire).  FIFO as fallback.
        for (auto m : modes) {
            if (m == VK_PRESENT_MODE_MAILBOX_KHR) { pmode = m; break; }
        }
    } else if (!wantVsync) {
        for (auto m : modes) {
            if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) { pmode = m; break; }
            if (m == VK_PRESENT_MODE_MAILBOX_KHR && pmode == VK_PRESENT_MODE_FIFO_KHR) {
                pmode = m;  // mailbox as 2nd choice
            }
        }
    } else if (m_DualMode) {
        // §J.3.e.2.i.7 R1: dual mode 試 FIFO_RELAXED — 跟 FIFO 一樣 vsync
        // 鎖定每個 present 到 slot，但 frame 遲到時允許 tearing 而非等下
        // 個 vsync.  目標降 p99/p99.9 jitter (baseline p99=21.57 ~2× mean,
        // 表示 1% cycles miss vsync slot).  FIFO_RELAXED 不一定所有 driver
        // 支援，找不到就 fallback 回普通 FIFO.
        for (auto m : modes) {
            if (m == VK_PRESENT_MODE_FIFO_RELAXED_KHR) { pmode = m; break; }
        }
    }
    m_SwapchainPresentMode = pmode;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2.b chose present mode %d (%s)",
                (int)pmode,
                pmode == VK_PRESENT_MODE_IMMEDIATE_KHR    ? "IMMEDIATE (no vsync)" :
                pmode == VK_PRESENT_MODE_MAILBOX_KHR      ? "MAILBOX (vsync, no tearing)" :
                pmode == VK_PRESENT_MODE_FIFO_KHR         ? "FIFO (vsync locked)" :
                pmode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "FIFO_RELAXED (vsync, late tearing)" :
                "other");

    VkSwapchainCreateInfoKHR sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = m_Surface;
    sci.minImageCount = imageCount;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                   | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.queueFamilyIndexCount = 0;
    sci.preTransform = caps.currentTransform;
    // §REVIEW-1215 R067：不修——沒有檢查 caps.supportedCompositeAlpha，surface 只回 VK_FORMAT_UNDEFINED 的特例也沒處理。
    // 目前支援的平台（Windows、Linux X11／Wayland 的 NVIDIA／AMD／Intel）都支援 OPAQUE 並回具體格式；不支援時
    // vkCreateSwapchainKHR 會失敗，走既有的初始化失敗路徑退到別的 renderer。改選法會動到 swapchain 的 format 與色彩空間選擇。
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = pmode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = VK_NULL_HANDLE;

    if (pfnCreateSwapchain(m_Device, &sci, nullptr, &m_Swapchain) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b vkCreateSwapchainKHR failed");
        return false;
    }

    uint32_t imgCnt = 0;
    pfnGetSwapImgs(m_Device, m_Swapchain, &imgCnt, nullptr);
    m_SwapchainImages.resize(imgCnt);
    // §REVIEW-1215 R067：第二次查詢失敗或數量變少時，原本會用沒填到的空 image 建 view／framebuffer。
    // 失敗走既有的失敗路徑（呼叫端 teardown 會銷毀已建的 swapchain）；VK_INCOMPLETE 照實際數量用
    const VkResult swImgVr = pfnGetSwapImgs(m_Device, m_Swapchain, &imgCnt, m_SwapchainImages.data());
    if (swImgVr < 0 || imgCnt == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b vkGetSwapchainImagesKHR failed (%d, count=%u)",
                     (int)swImgVr, imgCnt);
        m_SwapchainImages.clear();
        return false;
    }
    m_SwapchainImages.resize(imgCnt);

    m_SwapchainViews.resize(imgCnt, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < imgCnt; i++) {
        VkImageViewCreateInfo ivCi = {};
        ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivCi.image = m_SwapchainImages[i];
        ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivCi.format = chosen.format;
        ivCi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivCi.subresourceRange.levelCount = 1;
        ivCi.subresourceRange.layerCount = 1;
        if (pfnCreateImgView(m_Device, &ivCi, nullptr, &m_SwapchainViews[i]) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.2.b vkCreateImageView failed (i=%u)", i);
            return false;
        }
    }

    // §J.3.e.2.i.8 Phase 1.5c-final — per-image renderDone binary semaphore.
    // One per swapchain image, indexed by image idx returned by
    // vkAcquireNextImageKHR.  Submit signals m_SwapchainRenderDoneSem[idx],
    // present waits the same sem.  Vulkan's swapchain reuse rule guarantees
    // image idx X won't be re-acquired until present consumed sem[X], so
    // sem reuse is naturally serialized — fixes VUID-vkQueueSubmit-
    // pSignalSemaphores-00067 in ONLY mode.
    auto pfnCreateSemaphore2 = (PFN_vkCreateSemaphore)pfnGetDeviceProcAddr(m_Device, "vkCreateSemaphore");
    if (!pfnCreateSemaphore2) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.2.b vkCreateSemaphore PFN missing");
        return false;
    }
    m_SwapchainRenderDoneSem.assign(imgCnt, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < imgCnt; i++) {
        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (pfnCreateSemaphore2(m_Device, &sci, nullptr, &m_SwapchainRenderDoneSem[i]) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.5c-final per-image renderDone sem[%u] create failed", i);
            return false;
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.2.b VkSwapchainKHR created "
                "(format=%d colorSpace=%d extent=%ux%u images=%u presentMode=%d)",
                (int)chosen.format, (int)chosen.colorSpace,
                extent.width, extent.height, imgCnt, (int)pmode);
    return true;
}

// §SWAPCHAIN-WATCH：重建會銷毀整個 renderer，退避次數要跨實例記
static SwapchainWatch::Backoff s_SwapchainBackoff;

// swapchain 或 surface 已經不能用、重建才會好的結果。裝置遺失、記憶體不足不在內（照舊只記錄）
static bool isSwapchainStale(int vr)
{
    return vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_ERROR_SURFACE_LOST_KHR
        || vr == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT;
}

// 視窗最小化時（Windows）surface 是 0×0，這時建不出 swapchain
bool VkFrucRenderer::isSurfaceHidden() const
{
    auto pfnGetSurfCaps = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    VkSurfaceCapabilitiesKHR caps = {};
    // 查不到（surface 已遺失）不算隱藏，那正是要重建的情況
    return pfnGetSurfCaps
        && pfnGetSurfCaps(m_PhysicalDevice, m_Surface, &caps) == VK_SUCCESS
        && (caps.currentExtent.width == 0 || caps.currentExtent.height == 0);
}

// §SWAPCHAIN-WATCH（§REVIEW-1215 R067）：第一張 acquire 就回 OUT_OF_DATE／SURFACE_LOST 而視窗大小沒變時，原本三條路徑都只
// return，session 也只在視窗大小或所在螢幕改變時重建（這支 renderer 沒有覆寫 notifyWindowChanged()），畫面就一直停著。
// 什麼時候由這裡請 session 重建、最小化時怎麼等、怎麼不和 session 自己的重建重複，規則與理由見 swapchain_watch.h。
void VkFrucRenderer::checkSwapchainFailure(const char* where, int vr)
{
    const uint64_t now = SDL_GetTicks64();
    switch (m_SwapchainWatch.onFailure(isSurfaceHidden(), now, s_SwapchainBackoff)) {
    case SwapchainWatch::Event::Failing:
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SWAPCHAIN] %s returned %d: swapchain (%ux%u) no longer matches the window; "
                    "recreating the renderer if it stays this way for %llu ms",
                    where, vr, m_SwapchainExtent.width, m_SwapchainExtent.height,
                    (unsigned long long)s_SwapchainBackoff.graceMs(now, false));
        break;
    case SwapchainWatch::Event::Hidden:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SWAPCHAIN] %s returned %d: window is minimized (surface 0x0), waiting until it is visible",
                    where, vr);
        break;
    case SwapchainWatch::Event::Recreate: {
        SDL_Event event = {};
        event.type = SDL_RENDER_DEVICE_RESET;
        if (SDL_PushEvent(&event) != 1) {
            m_SwapchainWatch.requestFailed();  // 事件佇列滿了，下一幀再試
            break;
        }
        s_SwapchainBackoff.noteRecreate(now);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SWAPCHAIN] %s returned %d: unusable for %llu ms (%u attempts), recreating the renderer "
                    "(recent recreations: %u)",
                    where, vr, (unsigned long long)m_SwapchainWatch.failingForMs(now), m_SwapchainWatch.failures(),
                    s_SwapchainBackoff.streakAt(now));
        break;
    }
    case SwapchainWatch::Event::Nothing:
    case SwapchainWatch::Event::Recovered:
        break;
    }
}

void VkFrucRenderer::noteAcquireFailure(const char* where, VkResult vr)
{
    if (isSwapchainStale(vr)) {
        checkSwapchainFailure(where, (int)vr);
        return;
    }
    // 裝置遺失這類錯誤之後每一幀都會失敗，不要每幀寫一行
    const uint64_t n = m_AcquireErrors++;
    if (n < 3 || n % 600 == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] %s: vkAcquireNextImageKHR failed (%d) (#%llu)",
                     where, (int)vr, (unsigned long long)(n + 1));
    }
}

void VkFrucRenderer::notePresentResult(const char* where, VkResult vr)
{
    if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR) {
        if (m_SwapchainWatch.onPresented() == SwapchainWatch::Event::Recovered) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SWAPCHAIN] swapchain works again, no recreation needed");
        }
    } else if (isSwapchainStale(vr)) {
        checkSwapchainFailure(where, (int)vr);
    }
}

bool VkFrucRenderer::swapchainUnusable()
{
    if (!m_SwapchainWatch.abandoned()) return false;
    if (!m_SwapchainWatch.requested()) {
        checkSwapchainFailure("abandoned swapchain", 0);  // 放棄時視窗看不到：看得到了才請求重建
    }
    return true;
}

// §REVIEW-1213 H20：雙張／三張 acquire 的後一張失敗時，前面已取得的 image 沒畫過（layout 不對）不能直接 present，
// acquire semaphore 也已 signaled。這支 renderer 沒有就地重建 swapchain 的路徑，所以標記放棄、只推一次
// SDL_RENDER_DEVICE_RESET 讓 session 整個重建 decoder／renderer（銷毀 swapchain 時已取得的 image 一併歸還）。
// §SWAPCHAIN-WATCH：剛好在最小化的那一刻發生時要等視窗回來再請求，不然新的 swapchain 是 0×0、建不起來。
// §REVIEW-1215 R067：不修——acquire 成功後的其他失敗分支（建 view、record、Begin／End、submit 失敗，含 async 鏈的
// 「demote 後下一幀退回單一 cmd」）沒有歸還已取得的 image，也沒有走這支函式。那些分支本意是下一幀繼續畫，接上這裡
// 就變成整個 renderer 重建（改了 swapchain 重建的時機），而且散在三條渲染路徑、每一處的 frame lock 與 cmd buffer
// 狀態都不同，沒辦法注入這些失敗來驗。
void VkFrucRenderer::abandonSwapchainAfterPartialAcquire(const char* where, int vr)
{
    if (m_SwapchainWatch.abandoned()) return;
    m_SwapchainWatch.abandon();
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[VIPLE-VKFRUC] %s acquire failed (%d) after an earlier image was acquired - "
                 "the renderer has to be recreated",
                 where, vr);
    checkSwapchainFailure(where, vr);
}

void VkFrucRenderer::destroySwapchain()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyImgView = (PFN_vkDestroyImageView)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyImageView");
    auto pfnDestroySwapchain = (PFN_vkDestroySwapchainKHR)pfnGetDeviceProcAddr(
        m_Device, "vkDestroySwapchainKHR");
    auto pfnDestroySem = (PFN_vkDestroySemaphore)pfnGetDeviceProcAddr(
        m_Device, "vkDestroySemaphore");
    // §J.3.e.2.i.8 Phase 1.5c-final — per-image renderDone sems
    for (auto s : m_SwapchainRenderDoneSem) {
        if (s != VK_NULL_HANDLE && pfnDestroySem)
            pfnDestroySem(m_Device, s, nullptr);
    }
    m_SwapchainRenderDoneSem.clear();
    for (auto v : m_SwapchainViews) {
        if (v != VK_NULL_HANDLE && pfnDestroyImgView)
            pfnDestroyImgView(m_Device, v, nullptr);
    }
    m_SwapchainViews.clear();
    m_SwapchainImages.clear();
    if (m_Swapchain != VK_NULL_HANDLE && pfnDestroySwapchain) {
        pfnDestroySwapchain(m_Device, m_Swapchain, nullptr);
        m_Swapchain = VK_NULL_HANDLE;
    }
}

// §UPSCALE-AUTO：建立 present-draw 用的 timestamp query pool。
// 每個 frame slot 8 個 timestamp（最多 4 對），失敗只關閉自適應、不影響串流。
void VkFrucRenderer::createUpscaleTimer()
{
    auto instProc = (PFN_vkGetInstanceProcAddr)m_pfnGetInstanceProcAddr;
    if (!instProc) {
        return;
    }
    auto devProc = (PFN_vkGetDeviceProcAddr)instProc(m_Instance, "vkGetDeviceProcAddr");
    if (!devProc) {
        return;
    }
    auto pfnCreateQueryPool = (PFN_vkCreateQueryPool)devProc(m_Device, "vkCreateQueryPool");
    auto pfnGetPhysProps = (PFN_vkGetPhysicalDeviceProperties)instProc(m_Instance, "vkGetPhysicalDeviceProperties");
    if (!pfnCreateQueryPool || !pfnGetPhysProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto VkFruc-present: timestamp entry points missing; "
                    "adaptive probing disabled");
        return;
    }

    VkPhysicalDeviceProperties props = {};
    pfnGetPhysProps(m_PhysicalDevice, &props);
    m_UpsNsPerTick = (double)props.limits.timestampPeriod;
    if (m_UpsNsPerTick <= 0.0) {
        m_UpsNsPerTick = 1.0;
    }

    VkQueryPoolCreateInfo qpCi = {};
    qpCi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpCi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpCi.queryCount = 8 * kFrucFramesInFlight;
    if (pfnCreateQueryPool(m_Device, &qpCi, nullptr, &m_UpsTimerPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto VkFruc-present: vkCreateQueryPool failed; "
                    "adaptive probing disabled");
        m_UpsTimerPool = VK_NULL_HANDLE;
        return;
    }
    m_UpsTimerReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-UPSCALE] auto VkFruc-present: GPU timestamp timer ready "
                "(%.2f ns/tick, %u queries)",
                m_UpsNsPerTick, qpCi.queryCount);
}

// 在放大 render pass 的前後各寫一個 timestamp。reset 只在每幀第一次寫之前
// 做一次，避免同一幀有多個 present 時把前一個 timestamp 清掉。
void VkFrucRenderer::writeUpscaleTimestamp(VkCommandBuffer cmd, bool begin)
{
    if (!m_UpsTimerReady || m_UpsTimerPool == VK_NULL_HANDLE ||
        m_FrameFns.CmdWriteTimestamp == nullptr) {
        return;
    }
    const uint32_t base = m_UpsTimerSlot * 8;
    if (!m_UpsTimerResetThisFrame) {
        if (m_FrameFns.CmdResetQueryPool) {
            m_FrameFns.CmdResetQueryPool(cmd, m_UpsTimerPool, base, 8);
        }
        m_UpsTimerResetThisFrame = true;
        m_UpsTimerIndex = 0;
        m_UpsTimerActiveSlot[m_UpsTimerSlot] = true;
        m_UpsTimerTier[m_UpsTimerSlot] = m_AutoUpscale.currentTier();
    }
    if (m_UpsTimerIndex + 1 >= 8) {
        return;
    }
    const uint32_t q = base + m_UpsTimerIndex;
    if (begin) {
        m_FrameFns.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, m_UpsTimerPool, q);
    }
    else {
        m_FrameFns.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_UpsTimerPool, q + 1);
        m_UpsTimerIndex += 2;
        m_UpsTimerCount[m_UpsTimerSlot] = (int)m_UpsTimerIndex;
    }
}

// slot 的 fence 剛 signaled，表示上一個用到這個 slot 的 frame 已完成，
// 把每一對 timestamp 的時間加總（一般 1～3 個放大 draw）。
void VkFrucRenderer::pollUpscaleTimer(uint32_t slot)
{
    if (!m_UpsTimerReady || m_UpsTimerPool == VK_NULL_HANDLE || slot >= 4 ||
        !m_UpsTimerActiveSlot[slot] ||
        m_UpsTimerTier[slot] != m_AutoUpscale.currentTier()) {
        return;
    }
    auto instProc = (PFN_vkGetInstanceProcAddr)m_pfnGetInstanceProcAddr;
    auto devProc = instProc ? (PFN_vkGetDeviceProcAddr)instProc(m_Instance, "vkGetDeviceProcAddr") : nullptr;
    auto pfnGetResults = devProc ? (PFN_vkGetQueryPoolResults)devProc(m_Device, "vkGetQueryPoolResults") : nullptr;
    if (!pfnGetResults) {
        return;
    }
    const int count = m_UpsTimerCount[slot];
    if (count <= 0) {
        return;
    }
    uint64_t data[8] = {};
    const VkResult vr = pfnGetResults(m_Device, m_UpsTimerPool, slot * 8, (uint32_t)count,
                                      sizeof(data), data, sizeof(uint64_t),
                                      VK_QUERY_RESULT_64_BIT);
    if (vr != VK_SUCCESS) {
        return;
    }
    uint64_t totalTicks = 0;
    int pairs = 0;
    for (int i = 0; i < 8; i += 2) {
        if (data[i + 1] > data[i]) {
            totalTicks += data[i + 1] - data[i];
            pairs++;
        }
    }
    if (pairs > 0) {
        m_AutoUpscale.reportCost((uint64_t)((double)totalTicks * m_UpsNsPerTick));
    }
}

bool VkFrucRenderer::initialize(PDECODER_PARAMETERS params)
{
    m_Window = params->window;

    // §STARTUP-PERF（2026-12-19）：只拿來解測試幀的實例不會補幀，不必載入 RIFE 模型與它的記憶體
    m_TestFrameOnly = params->testFrameOnly;
    if (m_TestFrameOnly) {
        m_RifeNativeMode = false;
    }

    if (!createInstanceAndSurface(m_Window)) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!pickPhysicalDeviceAndQueue()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!createLogicalDevice()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!createSwapchain()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    m_VideoFormat = params->videoFormat;
    // §J.3.e.2.i.56 (v1.4.121) — capture server stream fps for chainBusy threshold.
    // params->frameRate 是 server fps (Sunshine 端推流速率), autotier 用
    // 1000/m_StreamFps 算 frame budget, chainBusy > budget*0.72 視為 chain 太重.
    if (params->frameRate > 0) {
        m_StreamFps.store(params->frameRate, std::memory_order_relaxed);
    }

    // §J.3.e.2.i.3.e-SW — skip AVHWDeviceContext + AVVulkanDeviceContext
    // setup when in software-upload mode; we don't bridge ffmpeg to our
    // VkDevice in that path (frames come in CPU memory as AV_PIX_FMT_NV12).
    if (!m_SwMode) {
        if (!populateAvHwDeviceCtx(m_VideoFormat)) {
            m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
            teardown();
            return false;
        }
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW skipping AVHWDeviceContext "
                    "(software upload mode active)");
    }

    // §J.3.e.2.i.8 — native VK_KHR_video_decode setup is INDEPENDENT of the
    // FFmpeg-Vulkan bridge path (m_SwMode flag).  SW mode does FFmpeg→staging
    // upload for the *display* path, while native decode replaces the *decode*
    // step entirely (NAL bytes → vkCmdDecodeVideoKHR).  These two pipelines
    // don't share VkImages.
    //
    // Until v1.3.221 this whole block lived inside `if (!m_SwMode)`.  v1.3.221
    // lifted it out so SW display pipeline could also reach native decode.
    //
    // v1.4.140 §J.3.e.2.i.55b — REAL fix for AMD APU concurrent-session crash:
    // 之前 vsci.maxCodedExtent 寫死 {4096, 4096}, AMD APU video decode HW
    // 用 maxCodedExtent 配 internal context (VRAM / SRAM blocks). 我們 4K
    // 加上 FFmpeg vulkan hwaccel 它自己也創一個 ≈226 MB 4K session, 加起來
    // 超過 AMD APU video decode IP 的 context budget → vkBindVideoSessionMemoryKHR
    // 那刻 driver crash (process abort 無 stack, kernel log: segfault at 0).
    // 修法: 把 maxCodedExtent 收成實際 stream 尺寸 (round up 到 codec
    // pictureGranularity, 通常 16x16 / 128x128). 1080p stream → 1920×1088,
    // session memory ~10× 小, 跟 FFmpeg 並存能 fit AMD APU context budget.
    //
    // v1.4.161 §R2-ι-3: lazy createVideoSession.
    // 預設 VIPLE_VKFRUC_NATIVE_DECODE 沒設, native decode path 不會被啟用,
    // 但若 session 已建, 即便 dormant 仍會跟 ffmpeg's vulkan hwaccel session
    // 在 AMD APU 上競爭 device context budget → vkBindVideoSessionMemoryKHR
    // 在 ffmpeg 端 access violation (§J.3.e.2.i.55b 同類別 bug, 之前用
    // maxCodedExtent fix 緩解, 但 dormant session 仍佔位).
    // 改成只在 env=1 時建 session, 預設保持 m_VideoSession = VK_NULL_HANDLE,
    // ffmpeg av1_vulkan / hevc_vulkan / h264_vulkan 獨佔 device, 不再 crash.
    static const bool wantNativeSession =
        qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_DECODE") != 0;
    if (!wantNativeSession) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §R2-ι: native VkVideoSession skipped "
                    "(VIPLE_VKFRUC_NATIVE_DECODE not set; ffmpeg vulkan hwaccel "
                    "獨佔 device — avoids AMD APU concurrent-session crash).");
        // m_VideoSession 保持 VK_NULL_HANDLE, acceptsNativeDecode() 自然回 false.
        // parser / DPB pool / cmd buffers 也不需要建 (它們只在 native decode
        // path active 時有用), 但為簡化 revert 範圍, 暫不動那些 — session 是
        // 真 crash 點, session 不建就不會碰到 driver bug.
    } else if (!createVideoSession(m_VideoFormat, params->width, params->height)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 createVideoSession failed — Phase 1 native decode 路徑 skip");
        destroyVideoSession();
    } else if (!createVideoSessionParameters(m_VideoFormat)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 createVideoSessionParameters failed");
        destroyVideoSession();
    } else if (!createDecodeCommandResources()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 createDecodeCommandResources failed");
        destroyDecodeCommandResources();
        destroyVideoSession();
    } else if (!createNvVideoParser()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 createNvVideoParser failed — fallback to legacy NAL type counter");
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 native decode chain READY "
                    "— session+params+cmd+parser+DPB-pool. VIPLE_VKFRUC_NATIVE_DECODE=1, "
                    "awaiting NAL packets.");
    }
    if (!createYcbcrSamplerAndLayouts()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!createRenderPassAndFramebuffers()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!createGraphicsPipeline()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!createInFlightRing()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!createDescriptorPool()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }
    if (!loadRenderTimePfns()) {
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        teardown();
        return false;
    }

    // §UPSCALE-AUTO（2026-12-02）：這個 renderer 的 present 只實作雙線性／
    // Catmull-Rom／Catmull-Rom+CAS 三檔，候選就這三檔。實際選哪一檔由
    // present draw 的 timestamp 量測決定，不再依「是不是內顯」。
    createUpscaleTimer();
    {
        const int fps = m_StreamFps.load(std::memory_order_relaxed);
        static const UpscaleAuto::Candidate kCands[] = {
            { UpscaleAuto::TIER_CATMULL_ROM_CAS, "Catmull-Rom + CAS" },
            { UpscaleAuto::TIER_CATMULL_ROM,     "Catmull-Rom" },
            { UpscaleAuto::TIER_BILINEAR,        "bilinear" },
        };
        const int mode = []() {
            auto* p = StreamingPreferences::get();
            return p ? (int)p->upscalingMode : (int)StreamingPreferences::US_QUALITY;
        }();
        m_AutoUpscale.configure(mode, fps, kCands,
                                (int)(sizeof(kCands) / sizeof(kCands[0])),
                                "VkFruc-present", m_UpsTimerReady, false);
        m_AutoConfigured = true;
        m_UpscaleMode = 0;
    }

    // §J.3.e.2.i — overlay 資源（pipeline/shader/sampler/desc pool/spinlock
    // state）.  v1.3.171 一度懷疑 createOverlayResources 觸發 VK_ERROR_
    // DEVICE_LOST 而加 VIPLE_VKFRUC_OVERLAY env-var gate，但 v1.3.172~174
    // 五次測試都沒重現，確認當時是 transient driver state.  v1.3.175 拆
    // gate，跟著 RS_VULKAN 預設一起 default-on，使用者不必設環境變數
    // 也能用 Ctrl+Alt+Shift+S 開效能 overlay.  失敗仍 non-fatal — 只是
    // overlay 看不到，串流照跑.
    if (!createOverlayResources()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i overlay 資源建立失敗，效能資訊 overlay 將不會顯示");
        destroyOverlayResources();  // best-effort 清掉部分建好的 handle
    }

    // §J.3.e.2.i.3.e-SW — allocate upload buffer + image when in software
    // mode.  Size from params.  We use the source resolution; if the
    // stream switches resolution mid-session we'd need to recreate, but
    // moonlight streams stay at requested resolution for the session.
    if (m_SwMode) {
        if (!createSwUploadResources(params->width, params->height)) {
            m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
            teardown();
            return false;
        }

        // [VIPLE-NET-WARN] Startup-time warn for the verified decoder-throughput
        // cap combo: SW HEVC + 1440p+ + 90+fps caps at ~50fps real on this class
        // of mobile CPU.  The runtime [VIPLE-NET-WARN] in ffmpeg.cpp also catches
        // this after 5s, but firing at startup gives the user the actionable hint
        // before they wait for frame drops.  See project_hevc_1440p_decode_cap
        // memory + docs/TODO.md §J HEVC 1440p120 decoder-throughput cap.
        const bool isHevc = (m_VideoFormat & VIDEO_FORMAT_MASK_H265) != 0;
        const bool highRes = params->height >= 1440;
        const bool highFps = params->frameRate >= 90;
        if (isHevc && highRes && highFps) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-NET-WARN] SW HEVC %dx%d@%dfps via VkFrucRenderer is known "
                        "to cap at ~50fps real on mobile CPU classes (libavcodec FRAME-thread "
                        "throughput limit, NOT packet loss).  For full %dfps consider: switch "
                        "to default D3D11 renderer (uses NVDEC/DXVA HW decode), reduce to "
                        "1080p, or pick H.264/AV1 codec.",
                        params->width, params->height, params->frameRate, params->frameRate);
        }
    }

    // §J.3.e.2.i.4 — FRUC compute pipeline (motion estimate + median filter
    // + warp).  Independent of SW vs HW path; runs on storage buffers in
    // either mode.  Only allocate when m_FrucMode is set (env-var gated).
    if (m_FrucMode) {
        if (!createFrucComputeResources(params->width, params->height)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.4 init failed — disabling FRUC for "
                        "this session (renderer keeps running without compute chain)");
            // Don't fail init; just disable FRUC for this session.
            m_FrucMode = false;
            m_DualMode = false;
        }
    }

    // §J.3.e.2.i.4.2 / i.5 — interp graphics pipeline (depends on FRUC
    // compute being ready, since it samples m_FrucInterpRgbBuf).
    if (m_DualMode && m_FrucMode) {
        if (!createInterpGraphicsPipeline()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.4.2 interp graphics pipeline init "
                        "failed — disabling dual-present");
            m_DualMode = false;
        }
    } else if (m_DualMode && !m_FrucMode) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.4.2 VIPLE_VKFRUC_DUAL=1 requires "
                    "VIPLE_VKFRUC_FRUC=1 — disabling dual-present");
        m_DualMode = false;
    }

    // §REVIEW-1203 #41：VAAPI_VK 合成路徑的真實幀只能經 FRUC 的 NV12 鏡像（m_SwFrucNv12Buf）＋
    // Stage 0＋m_InterpPipeline 畫出來；這些沒建起來時整場都會是黑畫面。回 false 讓
    // FFmpegVideoDecoder 改用純 VAAPIRenderer（ffmpeg.cpp 記住這次失敗，下一輪不再選 VAAPI_VK）。
    if (m_CompositeMode == CompositeMode::VAAPI_VK &&
        (!m_FrucMode || !m_FrucReady || m_InterpPipeline == VK_NULL_HANDLE ||
         m_RealCurrRgbDescSet == VK_NULL_HANDLE || m_SwFrucNv12Buf == VK_NULL_HANDLE ||
         m_FrucNv12RgbDescSetNative == VK_NULL_HANDLE)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VAAPI-VK] FRUC resources not ready (fruc=%d ready=%d interp=%d) — "
                    "VAAPI_VK cannot show frames without them; falling back to VAAPIRenderer",
                    m_FrucMode ? 1 : 0, m_FrucReady ? 1 : 0,
                    m_InterpPipeline != VK_NULL_HANDLE ? 1 : 0);
        m_InitFailureReason = InitFailureReason::Unknown;
        teardown();
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.e initialize SUCCESS: instance/PD/device/"
                "swapchain + %s + ycbcr-sampler+layouts + render pass + graphics pipeline"
                " + in-flight ring + descriptor pool + render-time PFNs%s"
                " — renderFrame is now live",
                m_SwMode ? "SW upload buffer/image (no AVHWDeviceContext)"
                         : "AVHWDeviceContext",
                m_SwMode ? " (SW mode: AV_PIX_FMT_NV12 from CPU memory)"
                         : " (HW mode: AV_PIX_FMT_VULKAN)");

    if (m_SrvWantFallbackLog && !params->testFrameOnly) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] server-assisted interpolation unavailable (reason=%s) - falling back to Generic",
                    FlatMv::unavailableReasonCode(FlatMv::unavailableReason()));
    }

    // §J.3.e.2.i.60 — initial tier = cap (always-on dual present 需要 FRUC ready).
    // v1.4.151 §R2-α-3: legacy/new 區分拿掉 — R2 永遠 always-on dual, autotier
    // 永遠從 cap 起跑. T0-floor (R2-α-4) 保證不會 demote 到 T-1.
    if (m_FrucMode && m_SrvAssistActive) {
        m_TierCap = (int)VkFrucTier::T1;
        m_CurrentTier.store((int)VkFrucTier::T1);
    } else if (m_FrucMode) {
        m_TierCap = detectInitialTierCap();
        // v1.4.155 §R2-ε-1: 起始 tier = min(cap, T2). 從中段 T2 起跑, 讓
        // latency-driven autotier 動態升降. T2 = NVOF + chain_lv 1 (no RIFE),
        // 對 weak GPU 是安全起點; 強 GPU 會自動升 T3/T4/T5.
        // §FRUC-XPLAT 2026-06-17 — non-NVOF (AMD/Intel, or NVOF env-disabled): start
        // DIRECTLY at T3 (RIFE@128) instead of T2+slow-ramp. On non-NVOF, T2 = block-
        // match (NVOF can't engage) and the ~19s promote ramp delays felt RIFE; we
        // proved RIFE@128 stays engaged + healthy there, so engage it immediately.
        // The autotier still demotes T3→T2 (→block-match) if RIFE@128 is too slow on
        // a weak GPU — graceful degradation preserved.
        const bool noNvof = noOpticalFlow();
        int initialTier;
        if (noNvof) {
            initialTier = (int)VkFrucTier::T3;   // RIFE@128 immediately
        } else {
            initialTier = m_TierCap;
            if (initialTier > (int)VkFrucTier::T2) initialTier = (int)VkFrucTier::T2;
        }
        if (initialTier > m_TierCap) initialTier = m_TierCap;  // never exceed cap
        m_CurrentTier.store(initialTier);
        using Clock = std::chrono::steady_clock;
        m_TierEnteredMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
        m_AutotierStartMs = m_TierEnteredMs;  // §R2-ζ-3b: startup-grace 基準 (只設一次)
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-TIER] §J.3.e.2.i.60 init: cap=T%d current=T%d "
            "(latency-driven autotier: demote @ latency>budget*0.40 連 20 frame, "
            "promote @ latency<budget*0.20 連 60 frame + 10s cool-down; T0-floor)",
            m_TierCap, initialTier);
    } else {
        // FRUC 整個關 → tier 直接 DISABLED, autotier 不跑.
        m_TierCap = (int)VkFrucTier::DISABLED;
        m_CurrentTier.store((int)VkFrucTier::DISABLED);
    }

    // v1.4.151 §R2-α-3: m_TripleMode 由 ctor 階段拿 env/pref 決定, init 不改.
    // (R1 把這條改成「新模式強制 disable triple」, R2 revert.)
    return true;
}

// §J.3.e.2.i.3.c — pre-compiled SPIR-V for fullscreen-triangle vertex
// shader + NV12 ycbcr-sampler fragment shader.  Sources live in
// vkfruc-shaders/vkfruc.{vert,frag}; build_shaders.cmd compiles them via
// glslc (Android NDK / Vulkan SDK) into .spv + .spv.h.
//
// Pattern matches moonlight-android (.spv.h files are checked-in so end
// users do NOT need to run build_shaders.cmd).  ncnn::compile_spirv_module
// can't be reused here — it's hardcoded to compute stage; pre-compile
// avoids vendoring glslang into the renderer.
#include "vkfruc-shaders/vkfruc.vert.spv.h"
#include "vkfruc-shaders/vkfruc.frag.spv.h"
#include "vkfruc-shaders/vkfruc_interp.frag.spv.h"
#include "vkfruc-shaders/vkfruc_overlay.frag.spv.h"
#include "vkfruc-shaders/vkfruc_upscale.comp.spv.h"
#include "vkfruc-shaders/vkfruc_blit.frag.spv.h"

#include "streaming/streamutils.h"  // not strictly needed, but for any utility
#include "streaming/session.h"

bool VkFrucRenderer::createRenderPassAndFramebuffers()
{
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateRenderPass = (PFN_vkCreateRenderPass)pfnGetDeviceProcAddr(
        m_Device, "vkCreateRenderPass");
    auto pfnCreateFB = (PFN_vkCreateFramebuffer)pfnGetDeviceProcAddr(
        m_Device, "vkCreateFramebuffer");
    if (!pfnCreateRenderPass || !pfnCreateFB) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.c PFN load (renderpass) failed");
        return false;
    }

    VkAttachmentDescription colorAttach = {};
    colorAttach.format = m_SwapchainFormat;
    colorAttach.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAttach.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAttach.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttach.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttach.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttach.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttach.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference colorRef = {};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    // Subpass dependency: external → subpass 0, ensuring the swapchain
    // image acquire has happened before color attachment write.
    VkSubpassDependency dep = {};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpCi = {};
    rpCi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpCi.attachmentCount = 1;
    rpCi.pAttachments = &colorAttach;
    rpCi.subpassCount = 1;
    rpCi.pSubpasses = &subpass;
    rpCi.dependencyCount = 1;
    rpCi.pDependencies = &dep;

    if (pfnCreateRenderPass(m_Device, &rpCi, nullptr, &m_RenderPass) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.c vkCreateRenderPass failed");
        return false;
    }

    m_Framebuffers.resize(m_SwapchainViews.size(), VK_NULL_HANDLE);
    for (size_t i = 0; i < m_SwapchainViews.size(); i++) {
        VkFramebufferCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = m_RenderPass;
        fci.attachmentCount = 1;
        fci.pAttachments = &m_SwapchainViews[i];
        fci.width = m_SwapchainExtent.width;
        fci.height = m_SwapchainExtent.height;
        fci.layers = 1;
        if (pfnCreateFB(m_Device, &fci, nullptr, &m_Framebuffers[i]) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.c vkCreateFramebuffer #%zu failed", i);
            return false;
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.c render pass + %zu framebuffers ready",
                m_Framebuffers.size());
    return true;
}

void VkFrucRenderer::destroyRenderPassAndFramebuffers()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyFB = (PFN_vkDestroyFramebuffer)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyFramebuffer");
    auto pfnDestroyRP = (PFN_vkDestroyRenderPass)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyRenderPass");
    for (auto fb : m_Framebuffers) {
        if (fb && pfnDestroyFB) pfnDestroyFB(m_Device, fb, nullptr);
    }
    m_Framebuffers.clear();
    if (m_RenderPass && pfnDestroyRP) {
        pfnDestroyRP(m_Device, m_RenderPass, nullptr);
        m_RenderPass = VK_NULL_HANDLE;
    }
}

bool VkFrucRenderer::createGraphicsPipeline()
{
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateShaderModule = (PFN_vkCreateShaderModule)pfnGetDeviceProcAddr(
        m_Device, "vkCreateShaderModule");
    auto pfnCreateGraphicsPipelines = (PFN_vkCreateGraphicsPipelines)pfnGetDeviceProcAddr(
        m_Device, "vkCreateGraphicsPipelines");
    auto pfnDestroyShaderModule = (PFN_vkDestroyShaderModule)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyShaderModule");
    if (!pfnCreateShaderModule || !pfnCreateGraphicsPipelines || !pfnDestroyShaderModule) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.c PFN load (pipeline) failed");
        return false;
    }

    // §J.3.e.2.i.3.c — load pre-compiled SPIR-V.  xxd emits unsigned char
    // arrays; SPIR-V is little-endian uint32 and the byte layout in the
    // .spv file matches little-endian uint32 directly, so reinterpret_cast
    // is fine on every supported target.  The _len constant is the size
    // in BYTES (must be multiple of 4 — guaranteed by glslc).
    auto buildShader = [&](const char* tag,
                           const unsigned char* spv,
                           unsigned int spvLen,
                           VkShaderModule& outMod) -> bool {
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = spvLen;
        smCi.pCode = reinterpret_cast<const uint32_t*>(spv);
        VkResult vr = pfnCreateShaderModule(m_Device, &smCi, nullptr, &outMod);
        if (vr != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.c vkCreateShaderModule(%s) "
                         "failed (%d)", tag, (int)vr);
            return false;
        }
        return true;
    };

    if (!buildShader("vert", vkfruc_vert_spv, vkfruc_vert_spv_len, m_VertShaderModule)) {
        return false;
    }
    if (!buildShader("frag", vkfruc_frag_spv, vkfruc_frag_spv_len, m_FragShaderModule)) {
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = m_VertShaderModule;
    stages[0].pName  = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = m_FragShaderModule;
    stages[1].pName  = "main";

    // No vertex buffer — fullscreen triangle uses gl_VertexIndex only.
    VkPipelineVertexInputStateCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo ia = {};
    ia.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkViewport viewport = {};
    viewport.x        = 0.0f;
    viewport.y        = 0.0f;
    viewport.width    = (float)m_SwapchainExtent.width;
    viewport.height   = (float)m_SwapchainExtent.height;
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    VkRect2D scissor = {};
    scissor.offset = { 0, 0 };
    scissor.extent = m_SwapchainExtent;

    VkPipelineViewportStateCreateInfo vp = {};
    vp.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.pViewports    = &viewport;
    vp.scissorCount  = 1;
    vp.pScissors     = &scissor;

    VkPipelineRasterizationStateCreateInfo rs = {};
    rs.sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode    = VK_CULL_MODE_NONE;          // 3-vertex cover triangle, no culling
    rs.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth   = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms = {};
    ms.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState cba = {};
    cba.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cba.blendEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo cb = {};
    cb.sType            = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount  = 1;
    cb.pAttachments     = &cba;

    // Dynamic state: viewport + scissor so swapchain resize doesn't force
    // pipeline recreate.  i.3.c-first-ship will use static viewport above
    // (resize handled by destroying & re-creating swapchain + pipeline);
    // i.6+ may switch to fully dynamic.  For now keep it simple — declare
    // no dynamic state.

    VkGraphicsPipelineCreateInfo gpCi = {};
    gpCi.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpCi.stageCount          = 2;
    gpCi.pStages             = stages;
    gpCi.pVertexInputState   = &vi;
    gpCi.pInputAssemblyState = &ia;
    gpCi.pViewportState      = &vp;
    gpCi.pRasterizationState = &rs;
    gpCi.pMultisampleState   = &ms;
    gpCi.pColorBlendState    = &cb;
    gpCi.layout              = m_GraphicsPipelineLayout;
    gpCi.renderPass          = m_RenderPass;
    gpCi.subpass             = 0;

    VkResult vr = pfnCreateGraphicsPipelines(m_Device, VK_NULL_HANDLE,
                                             1, &gpCi, nullptr,
                                             &m_GraphicsPipeline);
    if (vr != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.c vkCreateGraphicsPipelines "
                     "failed (%d)", (int)vr);
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.c graphics pipeline ready "
                "(vert=%u B, frag=%u B SPIR-V)",
                (unsigned)vkfruc_vert_spv_len,
                (unsigned)vkfruc_frag_spv_len);
    return true;
}

void VkFrucRenderer::destroyGraphicsPipeline()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyShader = (PFN_vkDestroyShaderModule)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyShaderModule");
    auto pfnDestroyPipeline = (PFN_vkDestroyPipeline)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyPipeline");
    if (m_GraphicsPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_Device, m_GraphicsPipeline, nullptr);
        m_GraphicsPipeline = VK_NULL_HANDLE;
    }
    if (m_FragShaderModule && pfnDestroyShader) {
        pfnDestroyShader(m_Device, m_FragShaderModule, nullptr);
        m_FragShaderModule = VK_NULL_HANDLE;
    }
    if (m_VertShaderModule && pfnDestroyShader) {
        pfnDestroyShader(m_Device, m_VertShaderModule, nullptr);
        m_VertShaderModule = VK_NULL_HANDLE;
    }
}

// §J.3.e.2.i.4.2 / §J.3.e.2.i.5 — second graphics pipeline that displays
// m_FrucInterpRgbBuf (planar fp32 RGB storage buffer) via a fragment
// shader that reads the buffer directly.  Reuses the same vert shader as
// the real-frame pipeline.
//
// Different from m_GraphicsPipeline because:
//   • Different DSL: storage buffer (binding 0) instead of combined image
//     sampler with immutable ycbcr conversion
//   • Different push constant range (16 bytes: srcW + srcH)
//   • Different fragment shader (vkfruc_interp.frag)
bool VkFrucRenderer::createInterpGraphicsPipeline()
{
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateShaderModule = (PFN_vkCreateShaderModule)pfnGetDeviceProcAddr(
        m_Device, "vkCreateShaderModule");
    auto pfnCreateGraphicsPipelines = (PFN_vkCreateGraphicsPipelines)pfnGetDeviceProcAddr(
        m_Device, "vkCreateGraphicsPipelines");
    auto pfnCreateDsl = (PFN_vkCreateDescriptorSetLayout)pfnGetDeviceProcAddr(
        m_Device, "vkCreateDescriptorSetLayout");
    auto pfnCreatePL = (PFN_vkCreatePipelineLayout)pfnGetDeviceProcAddr(
        m_Device, "vkCreatePipelineLayout");
    auto pfnCreateDescPool = (PFN_vkCreateDescriptorPool)pfnGetDeviceProcAddr(
        m_Device, "vkCreateDescriptorPool");
    auto pfnAllocDescSets = (PFN_vkAllocateDescriptorSets)pfnGetDeviceProcAddr(
        m_Device, "vkAllocateDescriptorSets");
    auto pfnUpdateDescSets = (PFN_vkUpdateDescriptorSets)pfnGetDeviceProcAddr(
        m_Device, "vkUpdateDescriptorSets");
    if (!pfnCreateShaderModule || !pfnCreateGraphicsPipelines || !pfnCreateDsl
        || !pfnCreatePL || !pfnCreateDescPool || !pfnAllocDescSets || !pfnUpdateDescSets) {
        return false;
    }

    // ---- Create interp frag shader module ----
    {
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = vkfruc_interp_frag_spv_len;
        smCi.pCode = reinterpret_cast<const uint32_t*>(vkfruc_interp_frag_spv);
        if (pfnCreateShaderModule(m_Device, &smCi, nullptr, &m_InterpFragShaderMod) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.4.2 vkCreateShaderModule(interp frag) failed");
            return false;
        }
    }

    // ---- DSL: 1 storage buffer at binding 0 (interpRGB) ----
    VkDescriptorSetLayoutBinding dslB = {};
    dslB.binding = 0;
    dslB.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    dslB.descriptorCount = 1;
    dslB.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dslCi = {};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = 1;
    dslCi.pBindings = &dslB;
    if (pfnCreateDsl(m_Device, &dslCi, nullptr, &m_InterpDescSetLayout) != VK_SUCCESS) return false;

    // ---- Pipeline layout with 16-byte push const (srcW, srcH) ----
    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcRange.size = 16;
    VkPipelineLayoutCreateInfo plCi = {};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &m_InterpDescSetLayout;
    plCi.pushConstantRangeCount = 1;
    plCi.pPushConstantRanges = &pcRange;
    if (pfnCreatePL(m_Device, &plCi, nullptr, &m_InterpPipelineLayout) != VK_SUCCESS) return false;

    // ---- Graphics pipeline (reuses vert shader from m_GraphicsPipeline) ----
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = m_VertShaderModule;
    stages[0].pName  = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = m_InterpFragShaderMod;
    stages[1].pName  = "main";

    VkPipelineVertexInputStateCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia = {};
    ia.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport viewport = {};
    viewport.width    = (float)m_SwapchainExtent.width;
    viewport.height   = (float)m_SwapchainExtent.height;
    viewport.maxDepth = 1.0f;
    VkRect2D scissor = { {0,0}, m_SwapchainExtent };
    VkPipelineViewportStateCreateInfo vp = {};
    vp.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.pViewports    = &viewport;
    vp.scissorCount  = 1;
    vp.pScissors     = &scissor;
    VkPipelineRasterizationStateCreateInfo rs = {};
    rs.sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode    = VK_CULL_MODE_NONE;
    rs.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth   = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {};
    ms.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba = {};
    cba.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {};
    cb.sType            = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount  = 1;
    cb.pAttachments     = &cba;

    VkGraphicsPipelineCreateInfo gpCi = {};
    gpCi.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpCi.stageCount          = 2;
    gpCi.pStages             = stages;
    gpCi.pVertexInputState   = &vi;
    gpCi.pInputAssemblyState = &ia;
    gpCi.pViewportState      = &vp;
    gpCi.pRasterizationState = &rs;
    gpCi.pMultisampleState   = &ms;
    gpCi.pColorBlendState    = &cb;
    gpCi.layout              = m_InterpPipelineLayout;
    gpCi.renderPass          = m_RenderPass;  // shared render pass
    gpCi.subpass             = 0;
    if (pfnCreateGraphicsPipelines(m_Device, VK_NULL_HANDLE, 1, &gpCi, nullptr,
                                    &m_InterpPipeline) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.4.2 vkCreateGraphicsPipelines(interp) failed");
        return false;
    }

    // ---- Descriptor pool + 3 sets ----
    // Set 1: m_InterpDescSet      → m_FrucInterpRgbBuf  (interp slot 1, midpoint or 1/3)
    // Set 2: m_InterpDescSet2     → m_FrucInterpRgbBuf2 (interp slot 2 for TRIPLE 2/3)
    // Set 3: m_RealCurrRgbDescSet → m_FrucCurrRgbBuf    (real slot in §B-quality (d) path)
    VkDescriptorPoolSize ps = {};
    ps.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    ps.descriptorCount = 3;
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = 3;
    dpCi.poolSizeCount = 1;
    dpCi.pPoolSizes = &ps;
    if (pfnCreateDescPool(m_Device, &dpCi, nullptr, &m_InterpDescPool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo asi = {};
    asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    asi.descriptorPool = m_InterpDescPool;
    asi.descriptorSetCount = 1;
    asi.pSetLayouts = &m_InterpDescSetLayout;
    if (pfnAllocDescSets(m_Device, &asi, &m_InterpDescSet) != VK_SUCCESS) return false;
    if (pfnAllocDescSets(m_Device, &asi, &m_InterpDescSet2) != VK_SUCCESS) return false;
    if (pfnAllocDescSets(m_Device, &asi, &m_RealCurrRgbDescSet) != VK_SUCCESS) return false;

    VkDescriptorBufferInfo biInterp = {};
    biInterp.buffer = m_FrucInterpRgbBuf;
    biInterp.offset = 0;
    biInterp.range  = VK_WHOLE_SIZE;
    VkDescriptorBufferInfo biInterp2 = {};
    biInterp2.buffer = m_FrucInterpRgbBuf2;
    biInterp2.offset = 0;
    biInterp2.range  = VK_WHOLE_SIZE;
    VkDescriptorBufferInfo biCurr = {};
    biCurr.buffer = m_FrucCurrRgbBuf;
    biCurr.offset = 0;
    biCurr.range  = VK_WHOLE_SIZE;
    VkWriteDescriptorSet wds[3] = {};
    wds[0].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds[0].dstSet          = m_InterpDescSet;
    wds[0].dstBinding      = 0;
    wds[0].descriptorCount = 1;
    wds[0].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wds[0].pBufferInfo     = &biInterp;
    wds[1].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds[1].dstSet          = m_InterpDescSet2;
    wds[1].dstBinding      = 0;
    wds[1].descriptorCount = 1;
    wds[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wds[1].pBufferInfo     = &biInterp2;
    wds[2].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds[2].dstSet          = m_RealCurrRgbDescSet;
    wds[2].dstBinding      = 0;
    wds[2].descriptorCount = 1;
    wds[2].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wds[2].pBufferInfo     = &biCurr;
    pfnUpdateDescSets(m_Device, 3, wds, 0, nullptr);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.4.2 interp pipeline ready (frag=%u B SPIR-V)",
                (unsigned)vkfruc_interp_frag_spv_len);
    // §VK2：失敗不影響舊的 interp pipeline，present 會退回 fragment shader。
    if (!createFastUpscale()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] VkFruc fast present unavailable — buffer path stays on interp.frag");
    }
    return true;
}

void VkFrucRenderer::destroyInterpGraphicsPipeline()
{
    destroyFastUpscale();
    if (m_Device == VK_NULL_HANDLE) return;
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyShader   = (PFN_vkDestroyShaderModule)getDevPa(m_Device, "vkDestroyShaderModule");
    auto pfnDestroyPipeline = (PFN_vkDestroyPipeline)getDevPa(m_Device, "vkDestroyPipeline");
    auto pfnDestroyPL       = (PFN_vkDestroyPipelineLayout)getDevPa(m_Device, "vkDestroyPipelineLayout");
    auto pfnDestroyDsl      = (PFN_vkDestroyDescriptorSetLayout)getDevPa(m_Device, "vkDestroyDescriptorSetLayout");
    auto pfnDestroyDescPool = (PFN_vkDestroyDescriptorPool)getDevPa(m_Device, "vkDestroyDescriptorPool");
    if (m_InterpDescPool && pfnDestroyDescPool) {
        pfnDestroyDescPool(m_Device, m_InterpDescPool, nullptr);
        m_InterpDescPool = VK_NULL_HANDLE;
        m_InterpDescSet  = VK_NULL_HANDLE;
        // §REVIEW-1215 R067：另外兩個 set 也出自這個 pool，pool 銷毀後一併清掉，別處是用它們是否為空來判斷能不能畫。
        // 建立到一半失敗時不另外回收：半成品留到 teardown 由這支函式清（各 handle 都有判空），不會洩漏
        m_InterpDescSet2     = VK_NULL_HANDLE;
        m_RealCurrRgbDescSet = VK_NULL_HANDLE;
    }
    if (m_InterpPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_Device, m_InterpPipeline, nullptr);
        m_InterpPipeline = VK_NULL_HANDLE;
    }
    if (m_InterpPipelineLayout && pfnDestroyPL) {
        pfnDestroyPL(m_Device, m_InterpPipelineLayout, nullptr);
        m_InterpPipelineLayout = VK_NULL_HANDLE;
    }
    if (m_InterpDescSetLayout && pfnDestroyDsl) {
        pfnDestroyDsl(m_Device, m_InterpDescSetLayout, nullptr);
        m_InterpDescSetLayout = VK_NULL_HANDLE;
    }
    if (m_InterpFragShaderMod && pfnDestroyShader) {
        pfnDestroyShader(m_Device, m_InterpFragShaderMod, nullptr);
        m_InterpFragShaderMod = VK_NULL_HANDLE;
    }
}

// §VK2 — shared-memory Catmull-Rom + CAS. Tile edge is 32 in the shader.
// 15 output pixels span 15*(src/dst) source texels, plus a 7-texel halo
// (floor-2..floor+3) and one extra for the floor() bound.
static bool fastUpscaleSpanFits(int srcW, int srcH, int dstW, int dstH)
{
    if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return false;
    const float scale = (std::max)((float)srcW / (float)dstW,
                                   (float)srcH / (float)dstH);
    return 15.0f * scale + 8.0f <= 32.0f;
}

void VkFrucRenderer::destroyFastUpscale()
{
    m_FastUpscaleReady = false;
    m_FastExtentW = 0;
    m_FastExtentH = 0;
    if (m_Device == VK_NULL_HANDLE || !m_pfnGetInstanceProcAddr) {
        return;
    }
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    if (!getDevPa) return;
    auto pfnDestroyShader = (PFN_vkDestroyShaderModule)getDevPa(m_Device, "vkDestroyShaderModule");
    auto pfnDestroyPipe   = (PFN_vkDestroyPipeline)getDevPa(m_Device, "vkDestroyPipeline");
    auto pfnDestroyPL     = (PFN_vkDestroyPipelineLayout)getDevPa(m_Device, "vkDestroyPipelineLayout");
    auto pfnDestroyDsl    = (PFN_vkDestroyDescriptorSetLayout)getDevPa(m_Device, "vkDestroyDescriptorSetLayout");
    auto pfnDestroyPool   = (PFN_vkDestroyDescriptorPool)getDevPa(m_Device, "vkDestroyDescriptorPool");
    auto pfnDestroySamp   = (PFN_vkDestroySampler)getDevPa(m_Device, "vkDestroySampler");
    auto pfnDestroyView   = (PFN_vkDestroyImageView)getDevPa(m_Device, "vkDestroyImageView");
    auto pfnDestroyImg    = (PFN_vkDestroyImage)getDevPa(m_Device, "vkDestroyImage");
    auto pfnFreeMem       = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");

    if (m_FastCompPipeline && pfnDestroyPipe) pfnDestroyPipe(m_Device, m_FastCompPipeline, nullptr);
    if (m_FastBlitPipeline && pfnDestroyPipe) pfnDestroyPipe(m_Device, m_FastBlitPipeline, nullptr);
    m_FastCompPipeline = VK_NULL_HANDLE;
    m_FastBlitPipeline = VK_NULL_HANDLE;
    if (m_FastCompPipeLayout && pfnDestroyPL) pfnDestroyPL(m_Device, m_FastCompPipeLayout, nullptr);
    if (m_FastBlitPipeLayout && pfnDestroyPL) pfnDestroyPL(m_Device, m_FastBlitPipeLayout, nullptr);
    m_FastCompPipeLayout = VK_NULL_HANDLE;
    m_FastBlitPipeLayout = VK_NULL_HANDLE;
    if (m_FastDescPool && pfnDestroyPool) pfnDestroyPool(m_Device, m_FastDescPool, nullptr);
    m_FastDescPool = VK_NULL_HANDLE;
    for (int w = 0; w < 3; ++w) {
        for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) m_FastCompDs[w][s] = VK_NULL_HANDLE;
    }
    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) m_FastBlitDs[s] = VK_NULL_HANDLE;
    if (m_FastCompDsl && pfnDestroyDsl) pfnDestroyDsl(m_Device, m_FastCompDsl, nullptr);
    if (m_FastBlitDsl && pfnDestroyDsl) pfnDestroyDsl(m_Device, m_FastBlitDsl, nullptr);
    m_FastCompDsl = VK_NULL_HANDLE;
    m_FastBlitDsl = VK_NULL_HANDLE;
    if (m_FastBlitSampler && pfnDestroySamp) pfnDestroySamp(m_Device, m_FastBlitSampler, nullptr);
    m_FastBlitSampler = VK_NULL_HANDLE;
    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
        if (m_FastImageView[s] && pfnDestroyView) pfnDestroyView(m_Device, m_FastImageView[s], nullptr);
        if (m_FastImage[s] && pfnDestroyImg) pfnDestroyImg(m_Device, m_FastImage[s], nullptr);
        if (m_FastImageMem[s] && pfnFreeMem) pfnFreeMem(m_Device, m_FastImageMem[s], nullptr);
        m_FastImageView[s] = VK_NULL_HANDLE;
        m_FastImage[s] = VK_NULL_HANDLE;
        m_FastImageMem[s] = VK_NULL_HANDLE;
    }
    if (m_FastCompShader && pfnDestroyShader) pfnDestroyShader(m_Device, m_FastCompShader, nullptr);
    if (m_FastBlitShader && pfnDestroyShader) pfnDestroyShader(m_Device, m_FastBlitShader, nullptr);
    m_FastCompShader = VK_NULL_HANDLE;
    m_FastBlitShader = VK_NULL_HANDLE;
}

bool VkFrucRenderer::createFastUpscale()
{
    destroyFastUpscale();
    if (m_Device == VK_NULL_HANDLE || m_CmdPool == VK_NULL_HANDLE
        || m_VertShaderModule == VK_NULL_HANDLE || m_RenderPass == VK_NULL_HANDLE
        || m_GraphicsQueue == VK_NULL_HANDLE) {
        return false;
    }
    if (m_FrucInterpRgbBuf == VK_NULL_HANDLE || m_FrucInterpRgbBuf2 == VK_NULL_HANDLE
        || m_FrucCurrRgbBuf == VK_NULL_HANDLE) {
        return false;
    }
    const int dstW = (int)m_SwapchainExtent.width;
    const int dstH = (int)m_SwapchainExtent.height;
    if (dstW <= 0 || dstH <= 0) return false;

    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateShader = (PFN_vkCreateShaderModule)getDevPa(m_Device, "vkCreateShaderModule");
    auto pfnCreateDsl    = (PFN_vkCreateDescriptorSetLayout)getDevPa(m_Device, "vkCreateDescriptorSetLayout");
    auto pfnCreatePL     = (PFN_vkCreatePipelineLayout)getDevPa(m_Device, "vkCreatePipelineLayout");
    auto pfnCreatePool   = (PFN_vkCreateDescriptorPool)getDevPa(m_Device, "vkCreateDescriptorPool");
    auto pfnAllocSets    = (PFN_vkAllocateDescriptorSets)getDevPa(m_Device, "vkAllocateDescriptorSets");
    auto pfnUpdateSets   = (PFN_vkUpdateDescriptorSets)getDevPa(m_Device, "vkUpdateDescriptorSets");
    auto pfnCreateComp   = (PFN_vkCreateComputePipelines)getDevPa(m_Device, "vkCreateComputePipelines");
    auto pfnCreateGfx    = (PFN_vkCreateGraphicsPipelines)getDevPa(m_Device, "vkCreateGraphicsPipelines");
    auto pfnCreateSamp   = (PFN_vkCreateSampler)getDevPa(m_Device, "vkCreateSampler");
    auto pfnCreateImage  = (PFN_vkCreateImage)getDevPa(m_Device, "vkCreateImage");
    auto pfnGetImgReq    = (PFN_vkGetImageMemoryRequirements)getDevPa(m_Device, "vkGetImageMemoryRequirements");
    auto pfnAllocMem     = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnBindImg      = (PFN_vkBindImageMemory)getDevPa(m_Device, "vkBindImageMemory");
    auto pfnCreateView   = (PFN_vkCreateImageView)getDevPa(m_Device, "vkCreateImageView");
    auto pfnAllocCb      = (PFN_vkAllocateCommandBuffers)getDevPa(m_Device, "vkAllocateCommandBuffers");
    auto pfnFreeCb       = (PFN_vkFreeCommandBuffers)getDevPa(m_Device, "vkFreeCommandBuffers");
    auto pfnCreateFence  = (PFN_vkCreateFence)getDevPa(m_Device, "vkCreateFence");
    auto pfnDestroyFence = (PFN_vkDestroyFence)getDevPa(m_Device, "vkDestroyFence");
    auto pfnGetProps     = (PFN_vkGetPhysicalDeviceProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceProperties");
    auto pfnGetFmt       = (PFN_vkGetPhysicalDeviceFormatProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceFormatProperties");
    auto pfnGetMemProps  = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateShader || !pfnCreateDsl || !pfnCreatePL || !pfnCreatePool || !pfnAllocSets
        || !pfnUpdateSets || !pfnCreateComp || !pfnCreateGfx || !pfnCreateSamp
        || !pfnCreateImage || !pfnGetImgReq || !pfnAllocMem || !pfnBindImg || !pfnCreateView
        || !pfnAllocCb || !pfnFreeCb || !pfnCreateFence || !pfnDestroyFence
        || !pfnGetProps || !pfnGetFmt || !pfnGetMemProps
        || !m_RtPfn.BeginCommandBuffer || !m_RtPfn.EndCommandBuffer
        || !m_RtPfn.CmdPipelineBarrier || !m_RtPfn.QueueSubmit || !m_RtPfn.WaitForFences) {
        return false;
    }

    VkPhysicalDeviceProperties props = {};
    pfnGetProps(m_PhysicalDevice, &props);
    const VkDeviceSize sharedNeed = 32u * 32u * 3u * 4u;
    if (props.limits.maxComputeSharedMemorySize < sharedNeed
        || props.limits.maxComputeWorkGroupInvocations < 256
        || props.limits.maxComputeWorkGroupSize[0] < 16
        || props.limits.maxComputeWorkGroupSize[1] < 16) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] VkFruc fast present: device limits too small "
                    "(shared=%u invocations=%u)",
                    (unsigned)props.limits.maxComputeSharedMemorySize,
                    (unsigned)props.limits.maxComputeWorkGroupInvocations);
        return false;
    }
    VkFormatProperties fmtProps = {};
    pfnGetFmt(m_PhysicalDevice, VK_FORMAT_R16G16B16A16_SFLOAT, &fmtProps);
    const VkFormatFeatureFlags needFeat =
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((fmtProps.optimalTilingFeatures & needFeat) != needFeat) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] VkFruc fast present: RGBA16F storage+sampled unsupported");
        return false;
    }

    auto fail = [&](const char* why) -> bool {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] VkFruc fast present: %s", why);
        destroyFastUpscale();
        return false;
    };

    {
        VkShaderModuleCreateInfo sm = {};
        sm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        sm.codeSize = vkfruc_upscale_comp_spv_len;
        sm.pCode = reinterpret_cast<const uint32_t*>(vkfruc_upscale_comp_spv);
        if (pfnCreateShader(m_Device, &sm, nullptr, &m_FastCompShader) != VK_SUCCESS) {
            return fail("compute shader module");
        }
        sm.codeSize = vkfruc_blit_frag_spv_len;
        sm.pCode = reinterpret_cast<const uint32_t*>(vkfruc_blit_frag_spv);
        if (pfnCreateShader(m_Device, &sm, nullptr, &m_FastBlitShader) != VK_SUCCESS) {
            return fail("blit shader module");
        }
    }

    VkDescriptorSetLayoutBinding compB[2] = {};
    compB[0].binding = 0;
    compB[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    compB[0].descriptorCount = 1;
    compB[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    compB[1].binding = 1;
    compB[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    compB[1].descriptorCount = 1;
    compB[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslCi = {};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = 2;
    dslCi.pBindings = compB;
    if (pfnCreateDsl(m_Device, &dslCi, nullptr, &m_FastCompDsl) != VK_SUCCESS) {
        return fail("compute descriptor layout");
    }

    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (pfnCreateSamp(m_Device, &sci, nullptr, &m_FastBlitSampler) != VK_SUCCESS) {
        return fail("blit sampler");
    }
    VkDescriptorSetLayoutBinding blitB = {};
    blitB.binding = 0;
    blitB.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    blitB.descriptorCount = 1;
    blitB.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    blitB.pImmutableSamplers = &m_FastBlitSampler;
    dslCi.bindingCount = 1;
    dslCi.pBindings = &blitB;
    if (pfnCreateDsl(m_Device, &dslCi, nullptr, &m_FastBlitDsl) != VK_SUCCESS) {
        return fail("blit descriptor layout");
    }

    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.size = 24;
    VkPipelineLayoutCreateInfo plCi = {};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &m_FastCompDsl;
    plCi.pushConstantRangeCount = 1;
    plCi.pPushConstantRanges = &pcRange;
    if (pfnCreatePL(m_Device, &plCi, nullptr, &m_FastCompPipeLayout) != VK_SUCCESS) {
        return fail("compute pipeline layout");
    }
    plCi.pSetLayouts = &m_FastBlitDsl;
    plCi.pushConstantRangeCount = 0;
    plCi.pPushConstantRanges = nullptr;
    if (pfnCreatePL(m_Device, &plCi, nullptr, &m_FastBlitPipeLayout) != VK_SUCCESS) {
        return fail("blit pipeline layout");
    }

    {
        VkPipelineShaderStageCreateInfo stage = {};
        stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = m_FastCompShader;
        stage.pName = "main";
        VkComputePipelineCreateInfo cp = {};
        cp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cp.stage = stage;
        cp.layout = m_FastCompPipeLayout;
        if (pfnCreateComp(m_Device, VK_NULL_HANDLE, 1, &cp, nullptr, &m_FastCompPipeline) != VK_SUCCESS) {
            return fail("compute pipeline");
        }
    }

    {
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = m_VertShaderModule;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = m_FastBlitShader;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo ia = {};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport viewport = {};
        viewport.width = (float)dstW;
        viewport.height = (float)dstH;
        viewport.maxDepth = 1.0f;
        VkRect2D scissor = { {0, 0}, { (uint32_t)dstW, (uint32_t)dstH } };
        VkPipelineViewportStateCreateInfo vp = {};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1;
        vp.pViewports = &viewport;
        vp.scissorCount = 1;
        vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo rs = {};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba = {};
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                           | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb = {};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1;
        cb.pAttachments = &cba;
        VkGraphicsPipelineCreateInfo gp = {};
        gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gp.stageCount = 2;
        gp.pStages = stages;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pColorBlendState = &cb;
        gp.layout = m_FastBlitPipeLayout;
        gp.renderPass = m_RenderPass;
        gp.subpass = 0;
        if (pfnCreateGfx(m_Device, VK_NULL_HANDLE, 1, &gp, nullptr, &m_FastBlitPipeline) != VK_SUCCESS) {
            return fail("blit pipeline");
        }
    }

    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetMemProps(m_PhysicalDevice, &memProps);
    auto findMem = [&](uint32_t typeBits) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                return (int)i;
            }
        }
        return -1;
    };
    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
        VkImageCreateInfo ici = {};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        ici.extent = { (uint32_t)dstW, (uint32_t)dstH, 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (pfnCreateImage(m_Device, &ici, nullptr, &m_FastImage[s]) != VK_SUCCESS) {
            return fail("upscale image");
        }
        VkMemoryRequirements mr = {};
        pfnGetImgReq(m_Device, m_FastImage[s], &mr);
        const int mti = findMem(mr.memoryTypeBits);
        if (mti < 0) return fail("device-local memory type");
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = (uint32_t)mti;
        if (pfnAllocMem(m_Device, &mai, nullptr, &m_FastImageMem[s]) != VK_SUCCESS) {
            return fail("upscale image memory");
        }
        if (pfnBindImg(m_Device, m_FastImage[s], m_FastImageMem[s], 0) != VK_SUCCESS) {
            return fail("bind upscale image");
        }
        VkImageViewCreateInfo vci = {};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = m_FastImage[s];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        if (pfnCreateView(m_Device, &vci, nullptr, &m_FastImageView[s]) != VK_SUCCESS) {
            return fail("upscale image view");
        }
    }

    VkDescriptorPoolSize ps[3] = {};
    ps[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    ps[0].descriptorCount = 3 * kFrucFramesInFlight;
    ps[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    ps[1].descriptorCount = 3 * kFrucFramesInFlight;
    ps[2].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps[2].descriptorCount = kFrucFramesInFlight;
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = 4 * kFrucFramesInFlight;
    dpCi.poolSizeCount = 3;
    dpCi.pPoolSizes = ps;
    if (pfnCreatePool(m_Device, &dpCi, nullptr, &m_FastDescPool) != VK_SUCCESS) {
        return fail("descriptor pool");
    }
    VkDescriptorSetLayout compLayouts[kFrucFramesInFlight];
    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) compLayouts[s] = m_FastCompDsl;
    VkBuffer srcBuf[3] = { m_FrucInterpRgbBuf, m_FrucInterpRgbBuf2, m_FrucCurrRgbBuf };
    for (int w = 0; w < 3; ++w) {
        VkDescriptorSetAllocateInfo asi = {};
        asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        asi.descriptorPool = m_FastDescPool;
        asi.descriptorSetCount = kFrucFramesInFlight;
        asi.pSetLayouts = compLayouts;
        if (pfnAllocSets(m_Device, &asi, m_FastCompDs[w]) != VK_SUCCESS) {
            return fail("compute descriptor sets");
        }
        for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
            VkDescriptorBufferInfo bi = {};
            bi.buffer = srcBuf[w];
            bi.offset = 0;
            bi.range = VK_WHOLE_SIZE;
            VkDescriptorImageInfo ii = {};
            ii.imageView = m_FastImageView[s];
            ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkWriteDescriptorSet wr[2] = {};
            wr[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[0].dstSet = m_FastCompDs[w][s];
            wr[0].dstBinding = 0;
            wr[0].descriptorCount = 1;
            wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wr[0].pBufferInfo = &bi;
            wr[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[1].dstSet = m_FastCompDs[w][s];
            wr[1].dstBinding = 1;
            wr[1].descriptorCount = 1;
            wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr[1].pImageInfo = &ii;
            pfnUpdateSets(m_Device, 2, wr, 0, nullptr);
        }
    }
    {
        VkDescriptorSetAllocateInfo asi = {};
        asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        asi.descriptorPool = m_FastDescPool;
        asi.descriptorSetCount = kFrucFramesInFlight;
        VkDescriptorSetLayout blitLayouts[kFrucFramesInFlight];
        for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) blitLayouts[s] = m_FastBlitDsl;
        asi.pSetLayouts = blitLayouts;
        if (pfnAllocSets(m_Device, &asi, m_FastBlitDs) != VK_SUCCESS) {
            return fail("blit descriptor sets");
        }
        for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
            VkDescriptorImageInfo ii = {};
            ii.sampler = m_FastBlitSampler;
            ii.imageView = m_FastImageView[s];
            ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkWriteDescriptorSet wr = {};
            wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr.dstSet = m_FastBlitDs[s];
            wr.dstBinding = 0;
            wr.descriptorCount = 1;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr.pImageInfo = &ii;
            pfnUpdateSets(m_Device, 1, &wr, 0, nullptr);
        }
    }

    // UNDEFINED → GENERAL once, so per-frame barriers stay same-layout.
    VkCommandBuffer setupCmd = VK_NULL_HANDLE;
    VkFence setupFence = VK_NULL_HANDLE;
    {
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = m_CmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocCb(m_Device, &cbai, &setupCmd) != VK_SUCCESS) {
            return fail("setup command buffer");
        }
        VkCommandBufferBeginInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (m_RtPfn.BeginCommandBuffer(setupCmd, &bi) != VK_SUCCESS) {
            pfnFreeCb(m_Device, m_CmdPool, 1, &setupCmd);
            return fail("begin setup command buffer");
        }
        VkImageMemoryBarrier bars[kFrucFramesInFlight] = {};
        for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
            bars[s].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            bars[s].srcAccessMask = 0;
            bars[s].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            bars[s].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            bars[s].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            bars[s].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bars[s].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bars[s].image = m_FastImage[s];
            bars[s].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bars[s].subresourceRange.levelCount = 1;
            bars[s].subresourceRange.layerCount = 1;
        }
        m_RtPfn.CmdPipelineBarrier(setupCmd,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, kFrucFramesInFlight, bars);
        if (m_RtPfn.EndCommandBuffer(setupCmd) != VK_SUCCESS) {
            pfnFreeCb(m_Device, m_CmdPool, 1, &setupCmd);
            return fail("end setup command buffer");
        }
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (pfnCreateFence(m_Device, &fci, nullptr, &setupFence) != VK_SUCCESS) {
            pfnFreeCb(m_Device, m_CmdPool, 1, &setupCmd);
            return fail("setup fence");
        }
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &setupCmd;
        VkResult vr;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            vr = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, setupFence);
        }
        if (vr != VK_SUCCESS ||
            m_RtPfn.WaitForFences(m_Device, 1, &setupFence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            pfnDestroyFence(m_Device, setupFence, nullptr);
            pfnFreeCb(m_Device, m_CmdPool, 1, &setupCmd);
            return fail("submit image layout transition");
        }
        pfnDestroyFence(m_Device, setupFence, nullptr);
        pfnFreeCb(m_Device, m_CmdPool, 1, &setupCmd);
    }

    m_FastExtentW = dstW;
    m_FastExtentH = dstH;
    m_FastUpscaleReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-UPSCALE] VkFruc fast present ready: compute Catmull-Rom+CAS "
                "%dx%d rgba16f (comp=%u B)",
                dstW, dstH, (unsigned)vkfruc_upscale_comp_spv_len);
    return true;
}

// §VKFIX（2026-12-03）：這一幀（一個 present 週期）能不能走 compute 放大。
// 只看與「哪一張 buffer」無關的條件，呼叫端在週期開頭算一次，補幀幀與
// 真實幀都用同一個結果，避免 [補幀, 真實] 一張 compute、一張 fragment
// 交替造成銳／軟閃爍。which 專屬的 descriptor 在 createFastUpscale 一次建齊，
// 這裡也一併檢查，所以 dispatchFastUpscale 在這裡回 true 之後不會再失敗。
bool VkFrucRenderer::fastUpscaleUsable(int srcW, int srcH) const
{
    if (!m_FastUpscaleReady) return false;
    // 1:1、縮小、雙線性檔、使用者關閉放大時 m_UpscaleMode<=0：fragment 的單次
    // 雙線性就是正確結果，compute＋RGBA16F 讀寫＋blit 是白做（審查問題 2）。
    if (m_UpscaleMode <= 0) return false;
    const int dstW = (int)m_SwapchainExtent.width;
    const int dstH = (int)m_SwapchainExtent.height;
    if (dstW != m_FastExtentW || dstH != m_FastExtentH) return false;
    if (!fastUpscaleSpanFits(srcW, srcH, dstW, dstH)) return false;
    const uint32_t slot = m_UpsTimerSlot;
    if (slot >= kFrucFramesInFlight) return false;
    if (!m_FrameFns.CmdBindPipeline || !m_FrameFns.CmdBindDescriptorSets
        || !m_FrameFns.CmdDispatch || !m_FrameFns.CmdPipelineBarrier
        || !m_FrameFns.CmdPushConstants) {
        return false;
    }
    if (!m_RtPfn.CmdBindPipeline || !m_RtPfn.CmdBindDescriptorSets || !m_RtPfn.CmdDraw) return false;
    if (m_FastCompPipeline == VK_NULL_HANDLE || m_FastBlitPipeline == VK_NULL_HANDLE
        || m_FastBlitDs[slot] == VK_NULL_HANDLE || m_FastImage[slot] == VK_NULL_HANDLE) {
        return false;
    }
    if (m_FrucInterpRgbBuf == VK_NULL_HANDLE || m_FrucInterpRgbBuf2 == VK_NULL_HANDLE
        || m_FrucCurrRgbBuf == VK_NULL_HANDLE) {
        return false;
    }
    for (int w = 0; w < 3; ++w) {
        if (m_FastCompDs[w][slot] == VK_NULL_HANDLE) return false;
    }
    return true;
}

// §VKFIX：每個 present 週期記一次「補幀幀／真實幀各走哪條放大」，每 5 秒印一行
// [VIPLE-UPSCALE-PATH]。mixed＝同一週期裡補幀與真實走了不同路（不變式被破壞）。
void VkFrucRenderer::noteUpscalePaths(int interpCompute, int interpFragment, bool realCompute)
{
    m_PathStatInterpCompute += (uint32_t)interpCompute;
    m_PathStatInterpFragment += (uint32_t)interpFragment;
    if (realCompute) m_PathStatRealCompute++;
    else m_PathStatRealFragment++;
    if ((interpCompute > 0 && !realCompute) || (interpFragment > 0 && realCompute)
        || (interpCompute > 0 && interpFragment > 0)) {
        m_PathStatMixed++;
    }
    const uint64_t now = SDL_GetTicks64();
    if (m_PathStatSinceMs == 0) {
        m_PathStatSinceMs = now;
        return;
    }
    if (now - m_PathStatSinceMs < 5000) return;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-UPSCALE-PATH] %.1fs real compute=%u fragment=%u | interp compute=%u "
                "fragment=%u | mixed_cycles=%u | mode=%d tier=%s fast_ready=%d dst=%ux%u",
                (double)(now - m_PathStatSinceMs) / 1000.0,
                m_PathStatRealCompute, m_PathStatRealFragment,
                m_PathStatInterpCompute, m_PathStatInterpFragment, m_PathStatMixed,
                m_UpscaleMode, UpscaleAuto::tierName(m_AutoUpscale.currentTier()),
                (int)m_FastUpscaleReady,
                (unsigned)m_SwapchainExtent.width, (unsigned)m_SwapchainExtent.height);
    m_PathStatSinceMs = now;
    m_PathStatRealCompute = m_PathStatRealFragment = 0;
    m_PathStatInterpCompute = m_PathStatInterpFragment = 0;
    m_PathStatMixed = 0;
}

bool VkFrucRenderer::dispatchFastUpscale(VkCommandBuffer cmd, int which, int srcW, int srcH)
{
    if (cmd == VK_NULL_HANDLE) return false;
    if (which < 0 || which > 2) return false;
    if (!fastUpscaleUsable(srcW, srcH)) return false;
    const int dstW = (int)m_SwapchainExtent.width;
    const int dstH = (int)m_SwapchainExtent.height;
    const uint32_t slot = m_UpsTimerSlot;
    VkBuffer src = (which == 0) ? m_FrucInterpRgbBuf
                 : (which == 1) ? m_FrucInterpRgbBuf2
                                : m_FrucCurrRgbBuf;

    VkBufferMemoryBarrier bb = {};
    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT
                     | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    bb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = src;
    bb.offset = 0;
    bb.size = VK_WHOLE_SIZE;

    VkImageMemoryBarrier ib = {};
    ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    ib.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = m_FastImage[slot];
    ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ib.subresourceRange.levelCount = 1;
    ib.subresourceRange.layerCount = 1;

    m_FrameFns.CmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
            | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 0, nullptr, 1, &bb, 1, &ib);

    m_FrameFns.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FastCompPipeline);
    m_FrameFns.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
        m_FastCompPipeLayout, 0, 1, &m_FastCompDs[which][slot], 0, nullptr);
    struct { int srcW, srcH, dstW, dstH, mode, pad; } pc = {
        srcW, srcH, dstW, dstH, m_UpscaleMode, 0
    };
    m_FrameFns.CmdPushConstants(cmd, m_FastCompPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                                0, sizeof(pc), &pc);
    m_FrameFns.CmdDispatch(cmd,
                           (uint32_t)((dstW + 15) / 16),
                           (uint32_t)((dstH + 15) / 16),
                           1);

    VkImageMemoryBarrier after = ib;
    after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    m_FrameFns.CmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &after);

    static std::atomic<bool> s_logged{false};
    bool expected = false;
    if (s_logged.compare_exchange_strong(expected, true)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] VkFruc fast present dispatched: which=%d %dx%d -> %dx%d mode=%d",
                    which, srcW, srcH, dstW, dstH, m_UpscaleMode);
    }
    return true;
}

void VkFrucRenderer::drawFastUpscaleBlit(VkCommandBuffer cmd)
{
    const uint32_t slot = m_UpsTimerSlot;
    if (!m_FastUpscaleReady || cmd == VK_NULL_HANDLE || slot >= kFrucFramesInFlight) return;
    if (!m_RtPfn.CmdBindPipeline || !m_RtPfn.CmdBindDescriptorSets || !m_RtPfn.CmdDraw) return;
    if (m_FastBlitPipeline == VK_NULL_HANDLE || m_FastBlitDs[slot] == VK_NULL_HANDLE) return;
    m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_FastBlitPipeline);
    m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                  m_FastBlitPipeLayout, 0, 1, &m_FastBlitDs[slot], 0, nullptr);
    m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
}

// §VKFIX：補幀暫停時 compute chain 不跑，m_FrucCurrRgbBuf 不會更新。這裡只錄
// chain 的 Stage 0（NV12→RGB，BT.709 narrow，與 chain 完全同一支 shader／同一個
// descriptor：來源是 m_SwStagingBuffer 的 slot 0 區，FRUC 模式下 memcpy 本來就寫
// 那裡），讓真實幀能走跟補幀開著時同一套 compute 放大。只給非 native decode 的
// SW single-cmd 用；m_FrucPrevRgbBuf 不動，恢復補幀後 chain 照舊從自己的 Stage 0 開始。
// §REVIEW-1203 #41：useNativeSrc＝true 時來源改用 m_SwFrucNv12Buf（m_FrucNv12RgbDescSetNative，
// 與 runFrucComputeChain 的 native 來源相同），給 VAAPI_VK 合成路徑在補幀暫停時畫真實幀。
bool VkFrucRenderer::recordNv12ToCurrRgbOnly(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                             bool useNativeSrc)
{
    const VkDescriptorSet srcSet = useNativeSrc ? m_FrucNv12RgbDescSetNative : m_FrucNv12RgbDescSet;
    if (cmd == VK_NULL_HANDLE || !m_FrucReady || width == 0 || height == 0
        || m_FrucNv12RgbPipeline == VK_NULL_HANDLE || m_FrucNv12RgbPipeLay == VK_NULL_HANDLE
        || srcSet == VK_NULL_HANDLE || m_FrucCurrRgbBuf == VK_NULL_HANDLE) {
        return false;
    }
    if (!m_FrameFns.CmdBindPipeline || !m_FrameFns.CmdBindDescriptorSets
        || !m_FrameFns.CmdPushConstants || !m_FrameFns.CmdDispatch
        || !m_FrameFns.CmdPipelineBarrier) {
        return false;
    }
    // WAR／WAW：上一次讀寫 m_FrucCurrRgbBuf 的 compute／fragment／copy 要先結束。
    VkBufferMemoryBarrier pre = {};
    pre.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    pre.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                      | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    pre.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.buffer = m_FrucCurrRgbBuf;
    pre.offset = 0;
    pre.size = VK_WHOLE_SIZE;
    m_FrameFns.CmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
            | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 0, nullptr, 1, &pre, 0, nullptr);
    m_FrameFns.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNv12RgbPipeline);
    m_FrameFns.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNv12RgbPipeLay,
                                     0, 1, &srcSet, 0, nullptr);
    struct { int w, h, uvByteOffset, _pad; } pcN = {
        (int)width, (int)height, (int)(width * height), 0
    };
    m_FrameFns.CmdPushConstants(cmd, m_FrucNv12RgbPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                                0, sizeof(pcN), &pcN);
    m_FrameFns.CmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
    // 寫入對後面的 compute 讀可見：dispatchFastUpscale 開頭的 buffer barrier
    // （src 含 COMPUTE／SHADER_WRITE）已涵蓋，這裡不再重複。
    static std::atomic<bool> s_logged{false};
    bool expected = false;
    if (s_logged.compare_exchange_strong(expected, true)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] VkFruc paused real frame: NV12->RGB only (%ux%u, src=%s)",
                    width, height, useNativeSrc ? "native" : "staging");
    }
    return true;
}

// =====================================================================
// §J.3.e.2.i — performance overlay rendering (Ctrl+Alt+Shift+S 效能資訊)
//
// moonlight-qt's OverlayManager renders overlay text into SDL_Surface
// (RGBA8/ARGB8888).  Our notifyOverlayUpdated handler grabs the surface,
// uploads to a per-overlay-type VkImage via host-coherent staging buffer,
// and drawOverlayInRenderPass composites it onto the swapchain via a
// fullscreen-tri pipeline whose frag shader discards outside the rect
// (alpha-blended onto the underlying video draw of the same render pass).
// =====================================================================

bool VkFrucRenderer::createOverlayResources()
{
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateShaderModule = (PFN_vkCreateShaderModule)getDevPa(m_Device, "vkCreateShaderModule");
    auto pfnCreateSampler      = (PFN_vkCreateSampler)getDevPa(m_Device, "vkCreateSampler");
    auto pfnCreateDsl          = (PFN_vkCreateDescriptorSetLayout)getDevPa(m_Device, "vkCreateDescriptorSetLayout");
    auto pfnCreatePL           = (PFN_vkCreatePipelineLayout)getDevPa(m_Device, "vkCreatePipelineLayout");
    auto pfnCreateGraphicsPipelines = (PFN_vkCreateGraphicsPipelines)getDevPa(m_Device, "vkCreateGraphicsPipelines");
    auto pfnCreateDescPool     = (PFN_vkCreateDescriptorPool)getDevPa(m_Device, "vkCreateDescriptorPool");
    if (!pfnCreateShaderModule || !pfnCreateSampler || !pfnCreateDsl
        || !pfnCreatePL || !pfnCreateGraphicsPipelines || !pfnCreateDescPool) return false;

    // Frag shader (vkfruc_overlay.frag pre-compiled)
    {
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = vkfruc_overlay_frag_spv_len;
        smCi.pCode = reinterpret_cast<const uint32_t*>(vkfruc_overlay_frag_spv);
        if (pfnCreateShaderModule(m_Device, &smCi, nullptr, &m_OverlayFragShaderMod) != VK_SUCCESS) return false;
    }

    // Linear sampler (no ycbcr, no mipmap)
    {
        VkSamplerCreateInfo sci = {};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        if (pfnCreateSampler(m_Device, &sci, nullptr, &m_OverlaySampler) != VK_SUCCESS) return false;
    }

    // DSL: 1 combined image sampler at binding 0 (NOT immutable — different
    // texture per overlay type)
    VkDescriptorSetLayoutBinding dslB = {};
    dslB.binding = 0;
    dslB.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    dslB.descriptorCount = 1;
    dslB.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dslCi = {};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = 1;
    dslCi.pBindings = &dslB;
    if (pfnCreateDsl(m_Device, &dslCi, nullptr, &m_OverlayDescSetLayout) != VK_SUCCESS) return false;

    // Pipeline layout: 16-byte push const for rect [vec2 min, vec2 max]
    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    // §J.3.e.2.i.40 (v1.4.104) — 16 → 24 bytes (vec2 rectMin/rectMax/uvMax).
    pcRange.size = 24;
    VkPipelineLayoutCreateInfo plCi = {};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &m_OverlayDescSetLayout;
    plCi.pushConstantRangeCount = 1;
    plCi.pPushConstantRanges = &pcRange;
    if (pfnCreatePL(m_Device, &plCi, nullptr, &m_OverlayPipelineLayout) != VK_SUCCESS) return false;

    // Graphics pipeline: reuse vert shader, alpha blending on, no depth.
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = m_VertShaderModule;  // reused fullscreen tri
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = m_OverlayFragShaderMod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia = {};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport viewport = {};
    viewport.width = (float)m_SwapchainExtent.width;
    viewport.height = (float)m_SwapchainExtent.height;
    viewport.maxDepth = 1.0f;
    VkRect2D scissor = { {0,0}, m_SwapchainExtent };
    VkPipelineViewportStateCreateInfo vp = {};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1; vp.pViewports = &viewport;
    vp.scissorCount = 1;  vp.pScissors  = &scissor;
    VkPipelineRasterizationStateCreateInfo rs = {};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    // Alpha blending (overlay composited over video)
    VkPipelineColorBlendAttachmentState cba = {};
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp        = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    cba.alphaBlendOp        = VK_BLEND_OP_ADD;
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                       | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkGraphicsPipelineCreateInfo gpCi = {};
    gpCi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpCi.stageCount = 2;
    gpCi.pStages = stages;
    gpCi.pVertexInputState = &vi;
    gpCi.pInputAssemblyState = &ia;
    gpCi.pViewportState = &vp;
    gpCi.pRasterizationState = &rs;
    gpCi.pMultisampleState = &ms;
    gpCi.pColorBlendState = &cb;
    gpCi.layout = m_OverlayPipelineLayout;
    gpCi.renderPass = m_RenderPass;
    gpCi.subpass = 0;
    if (pfnCreateGraphicsPipelines(m_Device, VK_NULL_HANDLE, 1, &gpCi, nullptr,
                                    &m_OverlayPipeline) != VK_SUCCESS) return false;

    // Descriptor pool: kOverlayMax sets, one COMBINED_IMAGE_SAMPLER each
    VkDescriptorPoolSize poolSize = {};
    poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSize.descriptorCount = kOverlayMax;
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = kOverlayMax;
    dpCi.poolSizeCount = 1;
    dpCi.pPoolSizes = &poolSize;
    if (pfnCreateDescPool(m_Device, &dpCi, nullptr, &m_OverlayDescPool) != VK_SUCCESS) return false;

    // §J.3.e.2.i overlay：m_OverlayLock 是 zero-initialised int (header) —
    // SDL_AtomicLock spinlock 不需要顯式 create / destroy。

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i overlay resources ready (frag=%u B SPIR-V, atomic-lock)",
                (unsigned)vkfruc_overlay_frag_spv_len);
    return true;
}

void VkFrucRenderer::destroyOverlayResources()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyImage   = (PFN_vkDestroyImage)getDevPa(m_Device, "vkDestroyImage");
    auto pfnDestroyView    = (PFN_vkDestroyImageView)getDevPa(m_Device, "vkDestroyImageView");
    auto pfnDestroyBuffer  = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
    auto pfnFreeMem        = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
    auto pfnUnmapMem       = (PFN_vkUnmapMemory)getDevPa(m_Device, "vkUnmapMemory");
    auto pfnDestroyPipe    = (PFN_vkDestroyPipeline)getDevPa(m_Device, "vkDestroyPipeline");
    auto pfnDestroyPL      = (PFN_vkDestroyPipelineLayout)getDevPa(m_Device, "vkDestroyPipelineLayout");
    auto pfnDestroyDsl     = (PFN_vkDestroyDescriptorSetLayout)getDevPa(m_Device, "vkDestroyDescriptorSetLayout");
    auto pfnDestroyShader  = (PFN_vkDestroyShaderModule)getDevPa(m_Device, "vkDestroyShaderModule");
    auto pfnDestroySampler = (PFN_vkDestroySampler)getDevPa(m_Device, "vkDestroySampler");
    auto pfnDestroyDescPool = (PFN_vkDestroyDescriptorPool)getDevPa(m_Device, "vkDestroyDescriptorPool");

    for (uint32_t i = 0; i < kOverlayMax; i++) {
        if (m_OverlayView[i] && pfnDestroyView)   { pfnDestroyView(m_Device, m_OverlayView[i], nullptr); m_OverlayView[i] = VK_NULL_HANDLE; }
        if (m_OverlayImage[i] && pfnDestroyImage) { pfnDestroyImage(m_Device, m_OverlayImage[i], nullptr); m_OverlayImage[i] = VK_NULL_HANDLE; }
        if (m_OverlayMem[i] && pfnFreeMem)        { pfnFreeMem(m_Device, m_OverlayMem[i], nullptr); m_OverlayMem[i] = VK_NULL_HANDLE; }
        if (m_OverlayStagingMapped[i] && pfnUnmapMem) { pfnUnmapMem(m_Device, m_OverlayStagingMem[i]); m_OverlayStagingMapped[i] = nullptr; }
        if (m_OverlayStagingBuf[i] && pfnDestroyBuffer) { pfnDestroyBuffer(m_Device, m_OverlayStagingBuf[i], nullptr); m_OverlayStagingBuf[i] = VK_NULL_HANDLE; }
        if (m_OverlayStagingMem[i] && pfnFreeMem) { pfnFreeMem(m_Device, m_OverlayStagingMem[i], nullptr); m_OverlayStagingMem[i] = VK_NULL_HANDLE; }
        m_OverlayDescSet[i] = VK_NULL_HANDLE;  // freed implicitly with pool
    }
    if (m_OverlayDescPool && pfnDestroyDescPool) { pfnDestroyDescPool(m_Device, m_OverlayDescPool, nullptr); m_OverlayDescPool = VK_NULL_HANDLE; }
    if (m_OverlayPipeline && pfnDestroyPipe)     { pfnDestroyPipe(m_Device, m_OverlayPipeline, nullptr); m_OverlayPipeline = VK_NULL_HANDLE; }
    if (m_OverlayPipelineLayout && pfnDestroyPL) { pfnDestroyPL(m_Device, m_OverlayPipelineLayout, nullptr); m_OverlayPipelineLayout = VK_NULL_HANDLE; }
    if (m_OverlayDescSetLayout && pfnDestroyDsl) { pfnDestroyDsl(m_Device, m_OverlayDescSetLayout, nullptr); m_OverlayDescSetLayout = VK_NULL_HANDLE; }
    if (m_OverlayFragShaderMod && pfnDestroyShader) { pfnDestroyShader(m_Device, m_OverlayFragShaderMod, nullptr); m_OverlayFragShaderMod = VK_NULL_HANDLE; }
    if (m_OverlaySampler && pfnDestroySampler)   { pfnDestroySampler(m_Device, m_OverlaySampler, nullptr); m_OverlaySampler = VK_NULL_HANDLE; }

    // §J.3.e.2.i — drain stashed surfaces under spinlock.  By此時
    // OverlayManager 已經 setOverlayRenderer(nullptr)（見 ffmpeg.cpp:294），
    // 不會再有新 callback 進來；spinlock 只是保護任何 in-flight
    // notifyOverlayUpdated 完成。SDL_AtomicLock 是純 int spinlock，沒有
    // destroy 步驟 —— 這裡若拿不到 lock 就 spin，但因為 deregister 已經
    // 發生，最多 spin 一個 in-flight call 的時間（μs 等級）。
    SDL_AtomicLock(&m_OverlayLock);
    for (uint32_t i = 0; i < kOverlayMax; i++) {
        if (m_OverlayStashedSurface[i]) {
            SDL_FreeSurface(m_OverlayStashedSurface[i]);
            m_OverlayStashedSurface[i] = nullptr;
        }
        m_OverlayStashedDisable[i] = false;
    }
    SDL_AtomicUnlock(&m_OverlayLock);
}

void VkFrucRenderer::notifyOverlayUpdated(Overlay::OverlayType type)
{
    // §REVIEW-1215 R067：不修——解除註冊（setOverlayRenderer(nullptr)）與 delete 之後這支函式不會再被呼叫，是靠
    // OverlayManager 那邊保證的；那邊對 m_Renderer 的讀寫沒有同步。這個問題在 overlaymanager.cpp 已登記為 R070 的「不修」
    // （通知刻意放在鎖外，握鎖通知會和 render 鎖互卡），這個檔沒有可以單方面補的地方。
    // §J.3.e.2.i overlay — 跟 D3D11VARenderer::notifyOverlayUpdated 一樣，
    // 這個 callback 可能在任意 thread 進來（OverlayManager 在 render thread
    // 之外的 SDL event/UI thread 觸發），所以 **絕對不能** 碰 cmd buffer
    // 或 queue submit.  我們只做兩件事：
    //   1. 從 OverlayManager 把新 SDL_Surface「atomic-swap 出來」（拿走
    //      所有權，OverlayManager 之後會自己 free 上一張舊的）
    //   2. 在 spinlock 內把 surface 塞到 stash slot；如果 slot 已有舊的
    //      stash，直接 free 它（沒被 drain 到的就是過時的）
    //
    // 真正的 GPU 工作（vkCreateImage/vkAllocateMemory/cmdCopyBufferToImage/
    // barriers）全部在 render thread 的 drainOverlayStash + uploadPendingOverlay
    // 做.  notifyOverlayUpdated → drainOverlayStash 透過 SDL_AtomicLock
    // 同步.
    if (type >= kOverlayMax) return;

    Overlay::OverlayManager& mgr = Session::get()->getOverlayManager();
    SDL_Surface* newSurface  = mgr.getUpdatedOverlaySurface(type);  // ownership transfers to us
    bool         enabledNow  = mgr.isOverlayEnabled(type);

    SDL_AtomicLock(&m_OverlayLock);
    // 取代任何 in-flight 但未被 drain 的 stash.
    if (m_OverlayStashedSurface[type]) {
        SDL_FreeSurface(m_OverlayStashedSurface[type]);
        m_OverlayStashedSurface[type] = nullptr;
    }
    if (newSurface) {
        m_OverlayStashedSurface[type] = newSurface;
        m_OverlayStashedDisable[type] = false;
    } else if (!enabledNow) {
        // overlay 剛被關掉 (Ctrl+Alt+Shift+D 第二下), 透過 disable flag
        // 通知 drain 把 m_OverlayHasContent 清掉.
        m_OverlayStashedDisable[type] = true;
    }
    SDL_AtomicUnlock(&m_OverlayLock);
}

void VkFrucRenderer::drainOverlayStash()
{
    // §J.3.e.2.i — runs on render thread; safe to do Vulkan work.
    if (!m_OverlayPipeline) return;

    // 用 SDL_AtomicTryLock —— 拿不到 lock 就跳這幀，下一幀再試.  D3D11VA 的
    // renderOverlay 也是同樣 pattern (d3d11va.cpp:1260)，避免 render block.
    SDL_Surface* surfaces[kOverlayMax] = {};
    bool disables[kOverlayMax] = {};
    // §REVIEW-1215 R067：不修——（效能）下面十幾個 vkGetDeviceProcAddr 每幀都查，即使沒有 overlay 更新；其他每幀路徑也還有
    // 零星的字串查表。每次查表是微秒以下，改成快取要動 m_FrameFns／m_RtPfn 與十多個呼叫點，沒有量到它是瓶頸，
    // 留給有量測數據的效能輪處理。
    if (!SDL_AtomicTryLock(&m_OverlayLock)) return;
    for (uint32_t i = 0; i < kOverlayMax; i++) {
        surfaces[i] = m_OverlayStashedSurface[i];
        disables[i] = m_OverlayStashedDisable[i];
        m_OverlayStashedSurface[i] = nullptr;
        m_OverlayStashedDisable[i] = false;
    }
    SDL_AtomicUnlock(&m_OverlayLock);

    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateImage = (PFN_vkCreateImage)getDevPa(m_Device, "vkCreateImage");
    auto pfnGetImgMemReq = (PFN_vkGetImageMemoryRequirements)getDevPa(m_Device, "vkGetImageMemoryRequirements");
    auto pfnAllocMem = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnBindImgMem = (PFN_vkBindImageMemory)getDevPa(m_Device, "vkBindImageMemory");
    auto pfnCreateView = (PFN_vkCreateImageView)getDevPa(m_Device, "vkCreateImageView");
    auto pfnCreateBuffer = (PFN_vkCreateBuffer)getDevPa(m_Device, "vkCreateBuffer");
    auto pfnGetBufMemReq = (PFN_vkGetBufferMemoryRequirements)getDevPa(m_Device, "vkGetBufferMemoryRequirements");
    auto pfnBindBufMem = (PFN_vkBindBufferMemory)getDevPa(m_Device, "vkBindBufferMemory");
    auto pfnMapMem = (PFN_vkMapMemory)getDevPa(m_Device, "vkMapMemory");
    auto pfnGetMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    auto pfnAllocDescSets = (PFN_vkAllocateDescriptorSets)getDevPa(m_Device, "vkAllocateDescriptorSets");
    auto pfnUpdateDescSets = (PFN_vkUpdateDescriptorSets)getDevPa(m_Device, "vkUpdateDescriptorSets");
    auto pfnDestroyImage = (PFN_vkDestroyImage)getDevPa(m_Device, "vkDestroyImage");
    auto pfnDestroyView = (PFN_vkDestroyImageView)getDevPa(m_Device, "vkDestroyImageView");
    auto pfnDestroyBuffer = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
    auto pfnFreeMem = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
    auto pfnUnmapMem = (PFN_vkUnmapMemory)getDevPa(m_Device, "vkUnmapMemory");
    if (!pfnCreateImage || !pfnAllocMem || !pfnGetMemProps) {
        for (auto* s : surfaces) if (s) SDL_FreeSurface(s);
        return;
    }

    for (uint32_t type = 0; type < kOverlayMax; type++) {
        if (disables[type]) {
            m_OverlayHasContent[type] = false;
            continue;
        }
        SDL_Surface* surface = surfaces[type];
        if (!surface) continue;

        int w = surface->w, h = surface->h;
        if (w == 0 || h == 0) { SDL_FreeSurface(surface); continue; }

    VkPhysicalDeviceMemoryProperties memProps;
    pfnGetMemProps(m_PhysicalDevice, &memProps);
    auto findMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags wanted) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & wanted) == wanted)
                return (int)i;
        }
        return -1;
    };

    // §J.3.e.2.i.40 (v1.4.104) — alloc image with slack capacity to avoid
    // frequent vkDeviceWaitIdle on text size flicker (OSD stats text width
    // ±12 px ↔ 1 字符寬, 5 分鐘 stream 量到 37 次 resize → 100-228ms decode
    // spike per resize from vkDeviceWaitIdle 阻塞整個 device).
    //
    // 策略: 第一次 alloc 用 kOverlayMaxWidth × kOverlayMaxHeight; 後續 logical
    // text size 變動但 ≤ cap 直接 reuse, 不 realloc 不 wait idle.  Logical
    // text 在 image left-top, fragment shader push const uvMax 控制 sample
    // 範圍 (logical_w/cap_w, logical_h/cap_h) 避免採到 stale padding.
    //
    // Realloc 只在 first time 或 logical > cap (rare, 4K+ overlay text) 時
    // 發生; 後者保留 race-fix vkDeviceWaitIdle (Aftermath dump 2026-05-08,
    // dual-present + Path β chain 14ms 多 cmd buf in flight 撞 freed view).
    const bool needRealloc = !m_OverlayImage[type]
                          || w > m_OverlayCapacityW[type]
                          || h > m_OverlayCapacityH[type];
    if (m_OverlayWidth[type] != w || m_OverlayHeight[type] != h || needRealloc) {
        if (needRealloc && m_OverlayImage[type]) {
            // Logical 超過 cap (rare) — race-fix path (Aftermath dump 2026-05-08).
            auto pfnGetDevPaOvl = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
                m_Instance, "vkGetDeviceProcAddr");
            if (pfnGetDevPaOvl) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] overlay realloc %dx%d (cap %dx%d) → grow to fit %dx%d — "
                    "vkDeviceWaitIdle before destroying old image (rare path, logical > cap)",
                    m_OverlayWidth[type], m_OverlayHeight[type],
                    m_OverlayCapacityW[type], m_OverlayCapacityH[type], w, h);
                waitDeviceIdleSafe(m_Device, pfnGetDevPaOvl, m_DeviceLost, "overlay-realloc");
            }
        }
        if (!needRealloc) {
            // Common path: logical text size 變動但 image cap 夠, 純 update
            // logical w/h, 不 realloc 不 wait idle.  Staging buffer 重用 (size
            // 已 cover cap), pitch 仍對 (= w * 4 RGBA), staging copy region
            // 用 logical w/h.
            m_OverlayWidth[type] = w;
            m_OverlayHeight[type] = h;
            m_OverlayPitch[type] = surface->pitch;
            // Staging buffer alloc size 是 first-time 的 cap 大小; 新 logical
            // text size ≤ cap, copy 用 surface->pitch * h ≤ stagingSize, OK.
            m_OverlayStagingSize[type] = (size_t)surface->pitch * h;
            // Skip 整段 alloc/view/desc/staging code 直接到 memcpy.
            goto upload_to_staging;
        }
        // Free old (if any) — now safe since GPU has drained any references.
        if (m_OverlayView[type])  { pfnDestroyView(m_Device, m_OverlayView[type], nullptr);   m_OverlayView[type] = VK_NULL_HANDLE; }
        if (m_OverlayImage[type]) { pfnDestroyImage(m_Device, m_OverlayImage[type], nullptr); m_OverlayImage[type] = VK_NULL_HANDLE; }
        if (m_OverlayMem[type])   { pfnFreeMem(m_Device, m_OverlayMem[type], nullptr);        m_OverlayMem[type] = VK_NULL_HANDLE; }
        if (m_OverlayStagingMapped[type]) { pfnUnmapMem(m_Device, m_OverlayStagingMem[type]); m_OverlayStagingMapped[type] = nullptr; }
        if (m_OverlayStagingBuf[type]) { pfnDestroyBuffer(m_Device, m_OverlayStagingBuf[type], nullptr); m_OverlayStagingBuf[type] = VK_NULL_HANDLE; }
        if (m_OverlayStagingMem[type]) { pfnFreeMem(m_Device, m_OverlayStagingMem[type], nullptr); m_OverlayStagingMem[type] = VK_NULL_HANDLE; }
        // §REVIEW-1215 R067：舊影像與 view 已銷毀，下面任何一步失敗時 descriptor set 還指著舊 view、HasContent／Pending 仍為真，
        // 同一幀就會拿去畫或複製。先標成沒有內容，全部建好、上傳後才設回；容量歸零讓下一次更新整個重建（會先清掉半成品）。
        // 下面的失敗分支也從 return 改成 continue：原本一失敗就整個返回，另一種 overlay 已取出的 surface 會洩漏。
        m_OverlayHasContent[type] = false;
        m_OverlayPending[type]    = false;
        m_OverlayCapacityW[type]  = 0;
        m_OverlayCapacityH[type]  = 0;

        // §J.3.e.2.i.40 (v1.4.104) — alloc image with max(logical, kOverlayMax*)
        // capacity for slack.  Subsequent text size flicker (≤ cap) reuse 不 realloc.
        const int capW = (w > kOverlayMaxWidth)  ? w : kOverlayMaxWidth;
        const int capH = (h > kOverlayMaxHeight) ? h : kOverlayMaxHeight;
        // VkImage RGBA8
        VkImageCreateInfo ici = {};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_B8G8R8A8_UNORM;  // matches SDL_PIXELFORMAT_ARGB8888 byte order
        ici.extent = { (uint32_t)capW, (uint32_t)capH, 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (pfnCreateImage(m_Device, &ici, nullptr, &m_OverlayImage[type]) != VK_SUCCESS) {
            SDL_FreeSurface(surface); continue;
        }
        VkMemoryRequirements mr;
        pfnGetImgMemReq(m_Device, m_OverlayImage[type], &mr);
        int mti = findMemType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mti < 0) { SDL_FreeSurface(surface); continue; }
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = (uint32_t)mti;
        if (pfnAllocMem(m_Device, &mai, nullptr, &m_OverlayMem[type]) != VK_SUCCESS) {
            SDL_FreeSurface(surface); continue;
        }
        if (pfnBindImgMem(m_Device, m_OverlayImage[type], m_OverlayMem[type], 0) != VK_SUCCESS) {
            SDL_FreeSurface(surface); continue;
        }
        VkImageViewCreateInfo vci = {};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = m_OverlayImage[type];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_B8G8R8A8_UNORM;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        if (pfnCreateView(m_Device, &vci, nullptr, &m_OverlayView[type]) != VK_SUCCESS) {
            SDL_FreeSurface(surface); continue;
        }

        // §REVIEW-1215 R067：不修——每種 overlay 只有一個 staging buffer，下一次更新的 memcpy 可能蓋到上一幀還沒複製完的內容
        // （只等了目前 slot 的 fence）。最壞是 overlay 文字撕裂一幀；要修得每個 slot 各一份 staging 或在更新前多等一個 fence，
        // 後者正是 §J.3.e.2.i.40 為了避免解碼尖峰而拿掉的等待。
        // Staging buffer (host-visible coherent) — size 用 cap 對應, 不只 logical;
        // 後續 reuse 時 staging buf 重用, copy region 用 logical w/h.
        // Pitch 用 capW * 4 (BGRA) for staging layout consistency.
        const VkDeviceSize stagingPitch = (VkDeviceSize)capW * 4;
        VkDeviceSize stagingSize = stagingPitch * capH;
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = stagingSize;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Device, &bci, nullptr, &m_OverlayStagingBuf[type]) != VK_SUCCESS) {
            SDL_FreeSurface(surface); continue;
        }
        VkMemoryRequirements bmr;
        pfnGetBufMemReq(m_Device, m_OverlayStagingBuf[type], &bmr);
        int bmti = findMemType(bmr.memoryTypeBits,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (bmti < 0) { SDL_FreeSurface(surface); continue; }
        VkMemoryAllocateInfo bmai = {};
        bmai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        bmai.allocationSize = bmr.size;
        bmai.memoryTypeIndex = (uint32_t)bmti;
        if (pfnAllocMem(m_Device, &bmai, nullptr, &m_OverlayStagingMem[type]) != VK_SUCCESS) {
            SDL_FreeSurface(surface); continue;
        }
        if (pfnBindBufMem(m_Device, m_OverlayStagingBuf[type], m_OverlayStagingMem[type], 0) != VK_SUCCESS
            || pfnMapMem(m_Device, m_OverlayStagingMem[type], 0, VK_WHOLE_SIZE, 0, &m_OverlayStagingMapped[type]) != VK_SUCCESS) {
            SDL_FreeSurface(surface); continue;
        }

        // Descriptor set (allocate or re-use)
        if (m_OverlayDescSet[type] == VK_NULL_HANDLE) {
            VkDescriptorSetAllocateInfo asi = {};
            asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            asi.descriptorPool = m_OverlayDescPool;
            asi.descriptorSetCount = 1;
            asi.pSetLayouts = &m_OverlayDescSetLayout;
            if (pfnAllocDescSets(m_Device, &asi, &m_OverlayDescSet[type]) != VK_SUCCESS) {
                SDL_FreeSurface(surface); continue;
            }
        }
        // Update descriptor with the new view + sampler
        VkDescriptorImageInfo dii = {};
        dii.sampler = m_OverlaySampler;
        dii.imageView = m_OverlayView[type];
        dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet wds = {};
        wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds.dstSet = m_OverlayDescSet[type];
        wds.dstBinding = 0;
        wds.descriptorCount = 1;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds.pImageInfo = &dii;
        pfnUpdateDescSets(m_Device, 1, &wds, 0, nullptr);

        m_OverlayWidth[type] = w;
        m_OverlayHeight[type] = h;
        m_OverlayCapacityW[type] = capW;
        m_OverlayCapacityH[type] = capH;
        m_OverlayPitch[type] = surface->pitch;
        m_OverlayStagingSize[type] = (size_t)stagingSize;
        m_OverlayLayoutInited[type] = false;  // first cmdCopyBufferToImage will UNDEFINED→DST
    }

upload_to_staging:
        // memcpy surface pixels to staging.  §J.3.e.2.i.40 (v1.4.104) — copy
        // size 用 logical (surface->pitch * h), 不 cap; staging buffer 內超出
        // logical 區域是 stale 但 vkCmdCopyBufferToImage region 也用 logical
        // 不 copy 到 image 內, OK.
        if (m_OverlayStagingMapped[type] && surface->pixels) {
            const size_t logicalCopyBytes = (size_t)surface->pitch * surface->h;
            memcpy(m_OverlayStagingMapped[type], surface->pixels, logicalCopyBytes);
            m_OverlayPending[type] = true;
            m_OverlayHasContent[type] = true;
        }
        SDL_FreeSurface(surface);
    }  // for-type loop end
}  // drainOverlayStash() end

void VkFrucRenderer::uploadPendingOverlay(VkCommandBuffer cmd)
{
    if (!m_OverlayPipeline) return;
    // §PERF-R3（2026-11-26）：每幀呼叫，改用 createLogicalDevice 查好的指標，不再每幀字串查表
    auto pfnCmdCopyBufferToImage = m_FrameFns.CmdCopyBufferToImage;
    auto pfnCmdPipelineBarrier   = m_FrameFns.CmdPipelineBarrier;

    for (uint32_t type = 0; type < kOverlayMax; type++) {
        if (!m_OverlayPending[type] || !m_OverlayImage[type]) continue;
        VkImageLayout oldLayout = m_OverlayLayoutInited[type]
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageMemoryBarrier toDst = {};
        toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toDst.srcAccessMask = m_OverlayLayoutInited[type] ? VK_ACCESS_SHADER_READ_BIT : (VkAccessFlags)0;
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = oldLayout;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = m_OverlayImage[type];
        toDst.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toDst.subresourceRange.levelCount = 1;
        toDst.subresourceRange.layerCount = 1;
        pfnCmdPipelineBarrier(cmd,
            m_OverlayLayoutInited[type] ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                         : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toDst);

        VkBufferImageCopy reg = {};
        reg.bufferRowLength = (uint32_t)(m_OverlayPitch[type] / 4);  // pitch in pixels
        reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageExtent = { (uint32_t)m_OverlayWidth[type], (uint32_t)m_OverlayHeight[type], 1 };
        pfnCmdCopyBufferToImage(cmd, m_OverlayStagingBuf[type], m_OverlayImage[type],
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

        VkImageMemoryBarrier toShader = toDst;
        toShader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toShader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toShader.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        pfnCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toShader);

        m_OverlayPending[type] = false;
        m_OverlayLayoutInited[type] = true;
    }
}

void VkFrucRenderer::drawOverlayInRenderPass(VkCommandBuffer cmd)
{
    if (!m_OverlayPipeline) return;
    // §PERF-R3（2026-11-26）：每幀呼叫，改用 createLogicalDevice 查好的指標
    auto pfnCmdPushConstants = m_FrameFns.CmdPushConstants;

    bool boundPipeline = false;
    for (uint32_t type = 0; type < kOverlayMax; type++) {
        if (!m_OverlayHasContent[type] || !m_OverlayDescSet[type]) continue;
        // 對齊 D3D11VARenderer::createOverlayVertexBuffer (d3d11va.cpp:1620):
        // surface 原 pixel size、不縮放、不 padding.  OverlayDebug 在左上,
        // OverlayStatusUpdate 在左下 (跟 D3D11 註解 "Top left" / "Bottom Left"
        // 相符 —— 雖然 D3D11 用 screen-space y 經 NDC flip 換算,Vulkan UV
        // 直接用 [0,1] 表示).
        float scW = (float)m_SwapchainExtent.width;
        float scH = (float)m_SwapchainExtent.height;
        float ow  = (float)m_OverlayWidth[type];
        float oh  = (float)m_OverlayHeight[type];
        float xMin, xMax, yMin, yMax;
        if (type == 0 /*OverlayDebug*/) {
            xMin = 0.0f; yMin = 0.0f;          // 左上角
        } else /*OverlayStatusUpdate*/ {
            xMin = 0.0f; yMin = 1.0f - oh / scH;  // 左下角
        }
        xMax = xMin + ow / scW;
        yMax = yMin + oh / scH;
        // 萬一 overlay surface 比 swapchain 還大，clamp 到 [0,1] 不要超出.
        if (xMax > 1.0f) xMax = 1.0f;
        if (yMax > 1.0f) yMax = 1.0f;

        if (!boundPipeline) {
            m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_OverlayPipeline);
            boundPipeline = true;
        }
        m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                       m_OverlayPipelineLayout, 0,
                                       1, &m_OverlayDescSet[type], 0, nullptr);
        // §J.3.e.2.i.40 (v1.4.104) — uvMax 是 logical / capacity 比例, 限制
        // shader sample 範圍只到 image 內 logical text area, 避免採到 stale
        // padding (image alloc with slack capacity, text 在 left-top).
        // First-time alloc capacity 可能 = logical (no slack), uvMax=(1,1).
        const float capW = (float)((m_OverlayCapacityW[type] > 0)
                                   ? m_OverlayCapacityW[type] : m_OverlayWidth[type]);
        const float capH = (float)((m_OverlayCapacityH[type] > 0)
                                   ? m_OverlayCapacityH[type] : m_OverlayHeight[type]);
        struct {
            float xMin, yMin, xMax, yMax;
            float uvMaxX, uvMaxY;
        } pcRect = {
            xMin, yMin, xMax, yMax,
            ow / capW, oh / capH,
        };
        if (pfnCmdPushConstants) {
            pfnCmdPushConstants(cmd, m_OverlayPipelineLayout,
                                VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pcRect), &pcRect);
        }
        m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
    }
}

// §J.3.e.2.i.3.d — per-slot in-flight ring.  Mirrors Android's
// init_in_flight_ring (vk_backend.c:2791): one VkCommandPool with
// RESET_COMMAND_BUFFER_BIT, kFrucFramesInFlight cmd buffers allocated
// from it, and per-slot semaphore pairs + a signaled-initial fence.
//
// The fence is created VK_FENCE_CREATE_SIGNALED_BIT so the very first
// renderFrame() can vkWaitForFences without blocking (slot 0 has no
// prior submit to wait on).
bool VkFrucRenderer::createInFlightRing()
{
    if (m_RingInitialized) return true;

    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateCmdPool = (PFN_vkCreateCommandPool)pfnGetDeviceProcAddr(
        m_Device, "vkCreateCommandPool");
    auto pfnAllocCmdBufs = (PFN_vkAllocateCommandBuffers)pfnGetDeviceProcAddr(
        m_Device, "vkAllocateCommandBuffers");
    auto pfnCreateSem = (PFN_vkCreateSemaphore)pfnGetDeviceProcAddr(
        m_Device, "vkCreateSemaphore");
    auto pfnCreateFence = (PFN_vkCreateFence)pfnGetDeviceProcAddr(
        m_Device, "vkCreateFence");
    if (!pfnCreateCmdPool || !pfnAllocCmdBufs || !pfnCreateSem || !pfnCreateFence) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.d PFN load (ring) failed");
        return false;
    }

    // §J.3.e.2.i.7 R8: 加 TRANSIENT_BIT — 讓 driver 知道 cmd buffer 短命
    // (re-record every frame)，可以選用 cheaper allocation strategy.
    VkCommandPoolCreateInfo pci = {};
    pci.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT
                         | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = m_QueueFamily;
    if (pfnCreateCmdPool(m_Device, &pci, nullptr, &m_CmdPool) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.d vkCreateCommandPool failed");
        return false;
    }

    VkCommandBufferAllocateInfo cbai = {};
    cbai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool        = m_CmdPool;
    cbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = kFrucFramesInFlight;
    if (pfnAllocCmdBufs(m_Device, &cbai, m_SlotCmdBuf) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.d vkAllocateCommandBuffers failed");
        return false;
    }

    VkSemaphoreCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
        // §B2 2026-05-06 — m_SlotAcquireSem 第 3 個 [2] 給 TRIPLE 的第三張
        // acquire；DUAL 只用 [0]/[1].  RenderDoneSem 維持 [2] 因為 dual-
        // present 用 per-image m_SwapchainRenderDoneSem signal/wait（per-
        // slot 的 RenderDoneSem 主要給 single-present mode 用）.
        for (int p = 0; p < 3; p++) {
            if (pfnCreateSem(m_Device, &sci, nullptr,
                             &m_SlotAcquireSem[i][p]) != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-VKFRUC] §J.3.e.2.i.3.d vkCreateSemaphore acquire[%u][%d] failed",
                             i, p);
                return false;
            }
        }
        for (int p = 0; p < 2; p++) {
            if (pfnCreateSem(m_Device, &sci, nullptr,
                             &m_SlotRenderDoneSem[i][p]) != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-VKFRUC] §J.3.e.2.i.3.d vkCreateSemaphore renderDone[%u][%d] failed",
                             i, p);
                return false;
            }
        }
        if (pfnCreateFence(m_Device, &fci, nullptr,
                           &m_SlotInFlightFence[i]) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.d vkCreateFence[%u] failed", i);
            return false;
        }
    }

    m_CurrentSlot = 0;
    m_RingInitialized = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.d in-flight ring ready: %u slots × "
                "(1 cmdbuf + 2 acquireSem + 2 renderDoneSem + 1 fence)",
                (unsigned)kFrucFramesInFlight);

    // §J.3.e.2.i.10 Phase 2A — async-compute queue per-slot resources.
    // Created here so they share the slot ring lifecycle.  All non-fatal:
    // any failure leaves m_ComputeCmdPool / m_ComputeTimelineSem at
    // VK_NULL_HANDLE and Phase 2B+ falls back to graphics-queue submit.
    if (m_ComputeQueue != VK_NULL_HANDLE
        && m_ComputeQueueFamily != UINT32_MAX) {
        VkCommandPoolCreateInfo cpci = {};
        cpci.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT
                              | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        cpci.queueFamilyIndex = m_ComputeQueueFamily;
        if (pfnCreateCmdPool(m_Device, &cpci, nullptr, &m_ComputeCmdPool) == VK_SUCCESS) {
            VkCommandBufferAllocateInfo ccbai = {};
            ccbai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            ccbai.commandPool        = m_ComputeCmdPool;
            ccbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ccbai.commandBufferCount = kFrucFramesInFlight;
            if (pfnAllocCmdBufs(m_Device, &ccbai, m_ComputeCmdBuf) != VK_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2A vkAllocateCommandBuffers (compute) failed — fallback");
                auto pfnDestroyCmdPoolFb = (PFN_vkDestroyCommandPool)pfnGetDeviceProcAddr(
                    m_Device, "vkDestroyCommandPool");
                if (pfnDestroyCmdPoolFb) pfnDestroyCmdPoolFb(m_Device, m_ComputeCmdPool, nullptr);
                m_ComputeCmdPool = VK_NULL_HANDLE;
            }
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2A vkCreateCommandPool (compute) failed — fallback");
            m_ComputeCmdPool = VK_NULL_HANDLE;
        }

        // Timeline semaphore — initial value 0; compute submits signal
        // m_ComputeTimelineValue+=1, graphics submits wait that value.
        // Vulkan 1.2 core feature (VkPhysicalDeviceVulkan12Features::
        // timelineSemaphore must be enabled at device create — verify in
        // Phase 2B before relying on it).
        VkSemaphoreTypeCreateInfo tsci = {};
        tsci.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        tsci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        tsci.initialValue  = 0;
        VkSemaphoreCreateInfo tsem = {};
        tsem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        tsem.pNext = &tsci;
        if (pfnCreateSem(m_Device, &tsem, nullptr, &m_ComputeTimelineSem) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2A timeline semaphore create failed — fallback");
            m_ComputeTimelineSem = VK_NULL_HANDLE;
        }
        m_ComputeTimelineValue = 0;

        const bool full = (m_ComputeCmdPool != VK_NULL_HANDLE
                       && m_ComputeTimelineSem != VK_NULL_HANDLE);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2A async-compute "
                    "infrastructure %s (pool=%p sem=%p, %u cmd buffers)",
                    full ? "READY" : "PARTIAL — fallback",
                    (void*)m_ComputeCmdPool, (void*)m_ComputeTimelineSem,
                    (unsigned)kFrucFramesInFlight);

        // §J.3.e.2.i.10 Phase 2B (v1.4.54 env stub; v1.4.55-57 wiring;
        // v1.4.58 default flip).  Branching at the phase2BActive gate in
        // renderFrame checks (m_AsyncComputeRequested && m_AsyncComputeAvailable).
        //
        // v1.4.58 — default ON.  VIPLE_RIFE_VK_ASYNC_COMPUTE=0 is now the
        // explicit opt-out (bisect aid / driver-issue fallback); unset or
        // any non-"0" value enables the async-compute path.  Path will
        // still fall back to v1.4.55 single-cmd-buf flow whenever
        // m_AsyncComputeAvailable demotes to false (single-QF GPU, alloc
        // failure, etc.), so this flip can't cause a hard crash on
        // unsupported devices.
        m_AsyncComputeAvailable = full;
        const char* asyncEnv = std::getenv("VIPLE_RIFE_VK_ASYNC_COMPUTE");
        m_AsyncComputeRequested = (asyncEnv == nullptr
                                   || asyncEnv[0] == '\0'
                                   || asyncEnv[0] != '0');
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] Phase 2B async-compute gate: requested=%d "
                    "available=%d → would-be-active=%d (env "
                    "VIPLE_RIFE_VK_ASYNC_COMPUTE=%s, default ON v1.4.58)",
                    (int)m_AsyncComputeRequested, (int)m_AsyncComputeAvailable,
                    (int)(m_AsyncComputeRequested && m_AsyncComputeAvailable),
                    asyncEnv ? asyncEnv : "(unset, default ON)");

        // §J.3.e.2.i.25 (v1.4.87) — FRUC chain async compute gate.
        // 跟 RIFE path 共用底層 m_ComputeQueue + m_ComputeCmdBuf + m_ComputeTimelineSem,
        // 但獨立的 enable flag.
        //   v1.4.87: gate flag + env var + log (framework only).
        //   v1.4.88: ownership barrier helper + recordFrucChainOnCompute stub.
        //   v1.4.89: recordFrucChainOnCompute helper 實作完整 (begin + acquire
        //            input + chain dispatches + release outputs + end + demote
        //            on failure). renderFrameSw 仍未接路徑.
        //   v1.4.90: renderFrameSw 接路徑 (SW path) — partA / cmpCmd / partC
        //            三 submit 串 m_ComputeTimelineSem. gate=ON 啟用 async path.
        //   v1.4.91: renderFrame 接路徑 (HW path) — 同 partA / cmpCmd / partC
        //            pattern, 但 NV12 source 是 vkf->img[0] (DPB image), partA
        //            submit 額外 signal vkf->sem[0]@V+1 給 ffmpeg pool 重用.
        //            互斥 phase2BActive / pathDActive / triplePresent / m_NvOfReady.
        m_FrucChainAsyncAvailable = full;
        // §J.3.e.2.i.39 (v1.4.101) — default ON, set =0 to opt out.  Mirror
        // RIFE Phase 2B (VIPLE_RIFE_VK_ASYNC_COMPUTE) v1.4.58 default-ON
        // pattern.  ME+MC quality 驗測通過 (v1.4.99-100, diff <5% within
        // noise), GPU perf win ~500us/f confirmed.  Sync (single-cmd) path
        // 仍保留為 fallback (沒 dedicated compute QF / record fail demote /
        // phase2BActive 互斥 條件下走 single-cmd).
        const char* frucAsyncEnv = std::getenv("VIPLE_VKFRUC_FRUC_ASYNC");
        m_FrucChainAsyncRequested = (frucAsyncEnv == nullptr
                                     || frucAsyncEnv[0] == '\0'
                                     || frucAsyncEnv[0] != '0');
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] gate: requested=%d available=%d "
                    "→ would-be-active=%d (env VIPLE_VKFRUC_FRUC_ASYNC=%s, "
                    "v1.4.101 default ON — set =0 to opt out; partA/cmpCmd/partC "
                    "three-submit chain on m_ComputeTimelineSem; sync single-cmd "
                    "fallback when 沒 dedicated compute QF / demote / phase2BActive)",
                    (int)m_FrucChainAsyncRequested, (int)m_FrucChainAsyncAvailable,
                    (int)(m_FrucChainAsyncRequested && m_FrucChainAsyncAvailable),
                    frucAsyncEnv ? frucAsyncEnv : "(unset, default ON v1.4.101)");
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2A async-compute "
                    "skipped (no dedicated compute QF on this GPU; "
                    "FRUC compute will use graphics queue)");
    }

    // §J.3.e.2.i.10f Path D — early-release per-slot copy cmd buffers.
    // Allocated from m_CmdPool (graphics queue) so they share lifecycle with
    // m_SlotCmdBuf.  See header comment near m_SlotCopyCmdBuf for the
    // two-submit pattern that releases AVFrame pool image after just the
    // ~100us image copy instead of after the full ~20ms FRUC chain.
    {
        VkCommandBufferAllocateInfo copyCbai = {};
        copyCbai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        copyCbai.commandPool        = m_CmdPool;
        copyCbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        copyCbai.commandBufferCount = kFrucFramesInFlight;
        if (pfnAllocCmdBufs(m_Device, &copyCbai, m_SlotCopyCmdBuf) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.10f Path D vkAllocateCommandBuffers (copy) failed — fallback to single-submit");
            for (uint32_t i = 0; i < kFrucFramesInFlight; i++) m_SlotCopyCmdBuf[i] = VK_NULL_HANDLE;
        } else {
            // Timeline sem for cmd-buffer chaining (copy submit signals N,
            // chain submit waits N).  Independent of m_ComputeTimelineSem.
            VkSemaphoreTypeCreateInfo tsci = {};
            tsci.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            tsci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            tsci.initialValue  = 0;
            VkSemaphoreCreateInfo tsem = {};
            tsem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            tsem.pNext = &tsci;
            if (pfnCreateSem(m_Device, &tsem, nullptr, &m_CopyDoneSem) != VK_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.10f Path D timeline sem create failed — fallback");
                m_CopyDoneSem = VK_NULL_HANDLE;
            }
            m_CopyDoneNext.store(1);
            const bool ok = (m_CopyDoneSem != VK_NULL_HANDLE);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.10f Path D early-release "
                        "two-submit infra %s (sem=%p, %u copy cmd buffers)",
                        ok ? "READY" : "PARTIAL — fallback",
                        (void*)m_CopyDoneSem, (unsigned)kFrucFramesInFlight);
        }
    }

    // §J.3.e.2.i.10 Phase 2B step 2 (v1.4.55) — alloc per-slot pre/post
    // graphics-queue cmd buffers from m_CmdPool.  These carry the
    // bilinear-DOWN (pre) and warp/UP/render-passes/present (post) halves
    // of the 3-submit chain landed in v1.4.56+.  Allocation is gated on
    // m_AsyncComputeAvailable so single-QF GPUs / Phase 2A failure don't
    // burn 2 × N cmd buffers worth of GPU memory for an inactive path.
    if (m_AsyncComputeAvailable) {
        VkCommandBufferAllocateInfo preCbai = {};
        preCbai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        preCbai.commandPool        = m_CmdPool;
        preCbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        preCbai.commandBufferCount = kFrucFramesInFlight;
        if (pfnAllocCmdBufs(m_Device, &preCbai, m_SlotPreCmdBuf) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B pre-cmd alloc "
                        "failed — async-compute path will fall back to single-submit");
            for (uint32_t i = 0; i < kFrucFramesInFlight; i++) m_SlotPreCmdBuf[i] = VK_NULL_HANDLE;
            m_AsyncComputeAvailable = false;  // demote: pre/post mandatory for async path
        } else {
            VkCommandBufferAllocateInfo postCbai = preCbai;
            if (pfnAllocCmdBufs(m_Device, &postCbai, m_SlotPostCmdBuf) != VK_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B post-cmd alloc "
                            "failed — async-compute path will fall back to single-submit");
                for (uint32_t i = 0; i < kFrucFramesInFlight; i++) m_SlotPostCmdBuf[i] = VK_NULL_HANDLE;
                m_AsyncComputeAvailable = false;
            } else {
                m_AsyncComputeNext.store(1);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B step 2 pre/post "
                            "cmd buffers READY (%u pre + %u post on graphics QF, "
                            "compute timeline V starts at 1)",
                            (unsigned)kFrucFramesInFlight, (unsigned)kFrucFramesInFlight);
            }
        }
    }

    return true;
}

void VkFrucRenderer::destroyInFlightRing()
{
    // v1.4.141 §J.3.e.2.i.55c — teardown null-safety. 若 init 在
    // SDL_Vulkan_GetVkGetInstanceProcAddr 那步 fail (Vulkan loader 沒載入),
    // m_pfnGetInstanceProcAddr 為 null 且 m_Device 為 VK_NULL_HANDLE.  下方
    // m_pfnGetInstanceProcAddr(...) 會直接呼叫 null function pointer → segfault.
    // 此 bug 原本 if block 註解寫「drop the cmd pool if it leaked half-way」
    // 但忘了加 return，整段 PFN 解析還是會跑.  init 那步 fail 時所有 handle
    // 都還是 VK_NULL_HANDLE 沒 leak，安全 early return.
    // §REVIEW-1215 R067：不成立——下面沒有檢查 pfnGetDeviceProcAddr 是否為空（其他 destroy 函式也多半如此）：m_Device 非空
    // 表示 createLogicalDevice 已經用同一個 instance 取過 vkGetDeviceProcAddr 並成功，loader 不會之後又對它回空。
    if (!m_pfnGetInstanceProcAddr || m_Device == VK_NULL_HANDLE) {
        m_RingInitialized = false;
        return;
    }

    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroySem = (PFN_vkDestroySemaphore)pfnGetDeviceProcAddr(
        m_Device, "vkDestroySemaphore");
    auto pfnDestroyFence = (PFN_vkDestroyFence)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyFence");
    auto pfnDestroyCmdPool = (PFN_vkDestroyCommandPool)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyCommandPool");

    for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
        if (m_SlotInFlightFence[i] && pfnDestroyFence) {
            pfnDestroyFence(m_Device, m_SlotInFlightFence[i], nullptr);
            m_SlotInFlightFence[i] = VK_NULL_HANDLE;
        }
        for (int p = 0; p < 3; p++) {
            if (m_SlotAcquireSem[i][p] && pfnDestroySem) {
                pfnDestroySem(m_Device, m_SlotAcquireSem[i][p], nullptr);
                m_SlotAcquireSem[i][p] = VK_NULL_HANDLE;
            }
        }
        for (int p = 0; p < 2; p++) {
            if (m_SlotRenderDoneSem[i][p] && pfnDestroySem) {
                pfnDestroySem(m_Device, m_SlotRenderDoneSem[i][p], nullptr);
                m_SlotRenderDoneSem[i][p] = VK_NULL_HANDLE;
            }
        }
        // Cmd buffers freed implicitly when cmd pool is destroyed below.
        m_SlotCmdBuf[i] = VK_NULL_HANDLE;
    }
    if (m_CmdPool && pfnDestroyCmdPool) {
        pfnDestroyCmdPool(m_Device, m_CmdPool, nullptr);
        m_CmdPool = VK_NULL_HANDLE;
    }

    // §J.3.e.2.i.10 Phase 2A — async-compute pool + timeline sem teardown.
    // Cmd buffers are freed implicitly when the pool is destroyed.
    for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
        m_ComputeCmdBuf[i] = VK_NULL_HANDLE;
    }
    if (m_ComputeCmdPool && pfnDestroyCmdPool) {
        pfnDestroyCmdPool(m_Device, m_ComputeCmdPool, nullptr);
        m_ComputeCmdPool = VK_NULL_HANDLE;
    }
    if (m_ComputeTimelineSem && pfnDestroySem) {
        pfnDestroySem(m_Device, m_ComputeTimelineSem, nullptr);
        m_ComputeTimelineSem = VK_NULL_HANDLE;
    }
    m_ComputeTimelineValue = 0;

    // §J.3.e.2.i.10f Path D — copy cmd buffers (allocated from m_CmdPool,
    // freed implicitly above when m_CmdPool destroyed) + timeline sem.
    for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
        m_SlotCopyCmdBuf[i] = VK_NULL_HANDLE;
    }
    if (m_CopyDoneSem && pfnDestroySem) {
        pfnDestroySem(m_Device, m_CopyDoneSem, nullptr);
        m_CopyDoneSem = VK_NULL_HANDLE;
    }
    m_CopyDoneNext.store(1);

    // §J.3.e.2.i.10 Phase 2B step 2 (v1.4.55) — pre/post cmd buffers
    // (allocated from m_CmdPool, freed implicitly when pool destroyed
    // above; we just null the handles so re-init doesn't see stale ones).
    for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
        m_SlotPreCmdBuf[i]  = VK_NULL_HANDLE;
        m_SlotPostCmdBuf[i] = VK_NULL_HANDLE;
    }
    m_AsyncComputeNext.store(1);

    m_RingInitialized = false;
}

// §J.3.e.2.i.3.b — VkSamplerYcbcrConversion + VkSampler + descriptor
// set layout + pipeline layout.  Maps NV12 (G8_B8R8_2PLANE_420_UNORM)
// to a single combined image sampler binding the fragment shader sees
// as `sampler2D` returning RGB (driver-side YCbCr→RGB conversion).
//
// Algorithm choice: BT.709 narrow range (matches Sunshine / standard
// streaming output).  10-bit (P010 → G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16)
// deferred to §J.3.e.2.j HDR.
bool VkFrucRenderer::createYcbcrSamplerAndLayouts()
{
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateYcbcrConv = (PFN_vkCreateSamplerYcbcrConversion)pfnGetDeviceProcAddr(
        m_Device, "vkCreateSamplerYcbcrConversion");
    auto pfnCreateSampler = (PFN_vkCreateSampler)pfnGetDeviceProcAddr(
        m_Device, "vkCreateSampler");
    auto pfnCreateDsl = (PFN_vkCreateDescriptorSetLayout)pfnGetDeviceProcAddr(
        m_Device, "vkCreateDescriptorSetLayout");
    auto pfnCreatePL = (PFN_vkCreatePipelineLayout)pfnGetDeviceProcAddr(
        m_Device, "vkCreatePipelineLayout");
    if (!pfnCreateYcbcrConv || !pfnCreateSampler || !pfnCreateDsl || !pfnCreatePL) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.b PFN load failed");
        return false;
    }

    VkSamplerYcbcrConversionCreateInfo yci = {};
    yci.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
    yci.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;  // NV12
    yci.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    yci.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
    yci.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
    yci.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
    yci.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
    yci.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
    yci.xChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN;
    yci.yChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN;
    yci.chromaFilter = VK_FILTER_LINEAR;
    yci.forceExplicitReconstruction = VK_FALSE;
    if (pfnCreateYcbcrConv(m_Device, &yci, nullptr, &m_YcbcrConversion) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.b vkCreateSamplerYcbcrConversion failed");
        return false;
    }

    VkSamplerYcbcrConversionInfo ycbInfo = {};
    ycbInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    ycbInfo.conversion = m_YcbcrConversion;

    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.pNext = &ycbInfo;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxAnisotropy = 1.0f;
    sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    sci.unnormalizedCoordinates = VK_FALSE;
    if (pfnCreateSampler(m_Device, &sci, nullptr, &m_YcbcrSampler) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.b vkCreateSampler failed");
        return false;
    }

    // Descriptor set layout: 1 combined image sampler with IMMUTABLE
    // sampler (required when using ycbcr conversion — driver bakes
    // conversion into the descriptor).
    VkDescriptorSetLayoutBinding dslBinding = {};
    dslBinding.binding = 0;
    dslBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    dslBinding.descriptorCount = 1;
    dslBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    dslBinding.pImmutableSamplers = &m_YcbcrSampler;

    VkDescriptorSetLayoutCreateInfo dslCi = {};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = 1;
    dslCi.pBindings = &dslBinding;
    if (pfnCreateDsl(m_Device, &dslCi, nullptr, &m_DescSetLayout) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.b vkCreateDescriptorSetLayout failed");
        return false;
    }

    // §UPSCALE-2D：real-frame shader 需要 {srcW, srcH, upscaleMode, pad}。
    VkPushConstantRange pcRealRange = {};
    pcRealRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcRealRange.size = 16;
    VkPipelineLayoutCreateInfo plCi = {};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &m_DescSetLayout;
    plCi.pushConstantRangeCount = 1;
    plCi.pPushConstantRanges = &pcRealRange;
    if (pfnCreatePL(m_Device, &plCi, nullptr, &m_GraphicsPipelineLayout) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.b vkCreatePipelineLayout failed");
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.b ycbcr sampler+layouts ready "
                "(format=NV12, model=BT709, range=narrow, magFilter=linear)");
    return true;
}

void VkFrucRenderer::destroyYcbcrSamplerAndLayouts()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyPL = (PFN_vkDestroyPipelineLayout)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyPipelineLayout");
    auto pfnDestroyDsl = (PFN_vkDestroyDescriptorSetLayout)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyDescriptorSetLayout");
    auto pfnDestroySampler = (PFN_vkDestroySampler)pfnGetDeviceProcAddr(
        m_Device, "vkDestroySampler");
    auto pfnDestroyYcbcrConv = (PFN_vkDestroySamplerYcbcrConversion)pfnGetDeviceProcAddr(
        m_Device, "vkDestroySamplerYcbcrConversion");
    if (m_GraphicsPipelineLayout && pfnDestroyPL) {
        pfnDestroyPL(m_Device, m_GraphicsPipelineLayout, nullptr);
        m_GraphicsPipelineLayout = VK_NULL_HANDLE;
    }
    if (m_DescSetLayout && pfnDestroyDsl) {
        pfnDestroyDsl(m_Device, m_DescSetLayout, nullptr);
        m_DescSetLayout = VK_NULL_HANDLE;
    }
    if (m_YcbcrSampler && pfnDestroySampler) {
        pfnDestroySampler(m_Device, m_YcbcrSampler, nullptr);
        m_YcbcrSampler = VK_NULL_HANDLE;
    }
    if (m_YcbcrConversion && pfnDestroyYcbcrConv) {
        pfnDestroyYcbcrConv(m_Device, m_YcbcrConversion, nullptr);
        m_YcbcrConversion = VK_NULL_HANDLE;
    }
}

// §J.3.e.2.i.3.a — populate AVVulkanDeviceContext with our handles so
// ffmpeg's Vulkan video decoder builds AVVkFrame on OUR VkDevice.
// Mirrors PlVkRenderer::populateQueues + the AVHWDeviceContext setup
// block in PlVkRenderer::completeInitialization.
bool VkFrucRenderer::populateAvHwDeviceCtx(int videoFormat)
{
    auto pfnGetQFP = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (!pfnGetQFP) return false;

    m_HwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (m_HwDeviceCtx == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.a av_hwdevice_ctx_alloc(VULKAN) failed");
        return false;
    }
    auto hwDeviceContext = (AVHWDeviceContext*)m_HwDeviceCtx->data;
    hwDeviceContext->user_opaque = this;

    auto vkCtx = (AVVulkanDeviceContext*)hwDeviceContext->hwctx;
    // §J.3.e.2.i.16 (v1.4.81) — inject wrappedGetInstanceProcAddr to serialise
    // FFmpeg 7.x's vkQueueSubmit2 against our render-thread submits.
    // §V1 2026-12-02 — 真實進入點一律用「instance trampoline」解析:
    // vkGetDeviceProcAddr 的結果綁在某個 VkDevice 上（Mesa 甚至每個 device
    // 不同），快取起來會在 device 重建後變成 use-after-free.  instance 版
    // 由 loader 依 queue dispatch，對同一 instance 的任何 device 都有效，
    // 且每次 prepareDecoderContext 都重新解析，不跨 device/instance 殘留.
    s_RealGetInstanceProcAddr = m_pfnGetInstanceProcAddr;
    // §REVIEW-1215 R067：不修——s_Real* 這組分派指標是行程全域、每次初始化都覆寫、沒有同步；兩個 renderer 實例的 FFmpeg
    // hwcontext 同時存活且 VkInstance 不同時，舊的那個會走到新實例的指標。§V1 已把真實進入點改成 instance trampoline
    // （由 loader 依 queue 分派、每次初始化重新解析），剩下的風險只在兩個實例的 VkInstance 不同又同時在解碼的時候。
    // 改成每個實例一份要換掉交給 FFmpeg 的
    // get_proc_addr 包裝方式，動到 FFmpeg Vulkan 解碼的初始化，改錯就是硬體解碼開不起來。
    s_RealGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr"));
    auto instProc = [this](const char* name) -> PFN_vkVoidFunction {
        return m_pfnGetInstanceProcAddr(m_Instance, name);
    };
    auto devProc = [this](const char* name) -> PFN_vkVoidFunction {
        return s_RealGetDeviceProcAddr ? s_RealGetDeviceProcAddr(m_Device, name) : nullptr;
    };
    // instance trampoline 優先；少數 loader 對 1.3 core 名稱或 KHR alias 只露
    // 其中一個，拿不到時退而用「目前仍活著」的 device 指標（每次 prepare 都
    // 重新查，不會跨 device 快取）.
    s_RealQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(
        instProc("vkQueueSubmit") ? instProc("vkQueueSubmit") : devProc("vkQueueSubmit"));
    s_RealQueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2>(
        instProc("vkQueueSubmit2") ? instProc("vkQueueSubmit2") : devProc("vkQueueSubmit2"));
    s_RealQueueSubmit2KHR = reinterpret_cast<PFN_vkQueueSubmit2KHR>(
        instProc("vkQueueSubmit2KHR") ? instProc("vkQueueSubmit2KHR") : devProc("vkQueueSubmit2KHR"));
    if (!s_RealQueueSubmit2) s_RealQueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2>(s_RealQueueSubmit2KHR);
    if (!s_RealQueueSubmit2KHR) s_RealQueueSubmit2KHR = reinterpret_cast<PFN_vkQueueSubmit2KHR>(s_RealQueueSubmit2);
    s_RealQueuePresentKHR = reinterpret_cast<PFN_vkQueuePresentKHR>(
        instProc("vkQueuePresentKHR") ? instProc("vkQueuePresentKHR") : devProc("vkQueuePresentKHR"));
    s_RealQueueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(
        instProc("vkQueueWaitIdle") ? instProc("vkQueueWaitIdle") : devProc("vkQueueWaitIdle"));
    s_RealQueueBindSparse = reinterpret_cast<PFN_vkQueueBindSparse>(
        instProc("vkQueueBindSparse") ? instProc("vkQueueBindSparse") : devProc("vkQueueBindSparse"));
    if (!s_RealQueueSubmit2 && !s_RealQueueSubmit2KHR) {
        // 兩者都拿不到就沒有 Submit2；FFmpeg 9.x 一定會用，直接讓上層
        // fallback 比之後在 submit 執行緒炸掉好.
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §V1 instance trampoline lookup failed "
                     "(QueueSubmit2/2KHR NULL) — refusing wrapper injection");
        return false;
    }
    vkCtx->get_proc_addr = wrappedGetInstanceProcAddr;
    vkCtx->inst          = m_Instance;
    vkCtx->phys_dev      = m_PhysicalDevice;
    vkCtx->act_dev       = m_Device;

    // §J.3.e.2.i.3.a CRITICAL — device_features must reflect EXACTLY what
    // we enabled at vkCreateDevice (ffmpeg/NV driver dereferences feature
    // state from this struct's pNext chain to find timeline_semaphore /
    // synchronization2 / sampler_ycbcr_conversion state objects).  If any
    // are missing or NULL, NV's nvoglv64 internal state at offset 0xF0
    // is NULL → crash on decoder thread (v1.3.123-132 root cause; see
    // doc/J.3.e.2.i_vulkan_native_renderer.md).
    //
    // m_DevFeat2 / m_YcbcrFeat / m_TimelineFeat / m_Sync2Feat are
    // PERSISTENT MEMBERS (not stack-allocated).  Copying device_features
    // is a struct copy of VkPhysicalDeviceFeatures2 BUT pNext is a raw
    // pointer that survives the copy and points back into our member
    // chain — exactly what FFmpeg needs.
    vkCtx->device_features = m_DevFeat2;

    // §J.3.e.2.i.7 — extension list MUST match exactly what we passed to
    // vkCreateDevice (otherwise FFmpeg's hwcontext_vulkan PFN dispatch table
    // mis-init → NV driver NULL deref crash).  m_EnabledDevExts 是
    // createLogicalDevice 過濾過的 wanted ∩ available 集合.
    static const char* kInstExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
#ifdef Q_OS_WIN32
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
#elif defined(Q_OS_LINUX)
        // String literals avoid dragging <vulkan/vulkan_{xlib,xcb,wayland}.h>
        // (which pull in X11 / XCB / Wayland headers).  These names are part
        // of the Vulkan spec and stable; SDL_Vulkan_GetInstanceExtensions
        // already enables the right one at instance creation, this list just
        // tells ffmpeg's hwcontext_vulkan dispatch table what we have.
        // §REVIEW-1215 R067：不修——這裡把三個 surface 擴充都報給 FFmpeg，但 SDL 建 instance 時只會啟用其中一個。
        // FFmpeg 的 hwcontext_vulkan 只拿這份清單決定要載入哪些函式指標，解碼不會用到 surface 函式；Linux 上這樣
        // 已經長期在跑。要改成只報實際啟用的那一個，得從 SDL 取清單並在 X11 與 Wayland 各驗一次，這次沒有 Linux 可驗。
        "VK_KHR_xlib_surface",
        "VK_KHR_xcb_surface",
        "VK_KHR_wayland_surface",
#endif
    };
    vkCtx->enabled_inst_extensions    = kInstExts;
    vkCtx->nb_enabled_inst_extensions = (int)(sizeof(kInstExts) / sizeof(kInstExts[0]));
    vkCtx->enabled_dev_extensions     = m_EnabledDevExts.data();
    vkCtx->nb_enabled_dev_extensions  = (int)m_EnabledDevExts.size();

#if LIBAVUTIL_VERSION_INT > AV_VERSION_INT(58, 9, 100)
    vkCtx->lock_queue   = lockQueueStub;
    vkCtx->unlock_queue = unlockQueueStub;
#endif

    // Queue family info — libavutil 60 (FFmpeg 8 master) STILL has
    // FF_API_VULKAN_FIXED_QUEUES=1, so the deprecated old-style discrete
    // fields (queue_family_*_index, nb_*_queues) are still part of the
    // struct AND still accessed by FFmpeg's internal code paths.  Fill
    // BOTH old AND new style to avoid zero-init values being misused.
    // (v1.3.123-134 crash root cause: only new-style qf[] was filled,
    // old fields zero → FFmpeg internal queue lookup uses queue family 0
    // for decode-only ops → NV driver NULL deref via uninitialised
    // dispatch state).
    uint32_t qfCount = 0;
    pfnGetQFP(m_PhysicalDevice, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfCount);
    pfnGetQFP(m_PhysicalDevice, &qfCount, qfs.data());
    // §V1 2026-12-02 — FFmpeg 9.x 的 ff_vk_exec_pool_init() 會用
    // hwctx->qf[i].num 當成「這個 family 有幾條可用的 queue」，並用
    // vkGetDeviceQueue2(index = (i + phase) % num) 取得 queue.  我們在
    // createLogicalDevice() 每個 family 只建 1 條（graphics / decode /
    // compute / optical-flow），舊寫法卻把「實體 queueCount」整份填進去
    // （NVIDIA graphics=16、compute=8、transfer=2）。於是 FFmpeg 取
    // index 1.. 時拿到 VK_NULL_HANDLE，下一個 vkQueueSubmit2(NULL,…)
    // 就在驅動裡 mov 0x100(%rdi) → SIGSEGV（2026-12-02 coredump 1123294）.
    // 只揭露真的有建 queue 的 family，num 固定 1.
    vkCtx->nb_qf = 0;
    for (uint32_t i = 0; i < qfCount && i < (uint32_t)(sizeof(vkCtx->qf) / sizeof(vkCtx->qf[0])); i++) {
        const bool created = (i == m_QueueFamily)
            || (m_DecodeQueueFamily      != UINT32_MAX && i == m_DecodeQueueFamily)
            || (m_ComputeQueueFamily     != UINT32_MAX && i == m_ComputeQueueFamily)
            || (m_OpticalFlowQueueFamily != UINT32_MAX && i == m_OpticalFlowQueueFamily);
        if (!created) {
            continue;
        }
        auto& dst = vkCtx->qf[vkCtx->nb_qf++];
        dst.idx        = i;
        dst.num        = 1;  // createLogicalDevice() 每個 family 只建一條
        dst.flags      = (VkQueueFlagBits)qfs[i].queueFlags;
        dst.video_caps = (VkVideoCodecOperationFlagBitsKHR)0;  // ffmpeg re-probes
    }
#if FF_API_VULKAN_FIXED_QUEUES
    // Mirror our actual queue layout into the deprecated fields.
    vkCtx->queue_family_index        = (int)m_QueueFamily;
    vkCtx->nb_graphics_queues        = 1;
    vkCtx->queue_family_tx_index     = (int)m_QueueFamily;
    vkCtx->nb_tx_queues              = 1;
    vkCtx->queue_family_comp_index   = (int)m_QueueFamily;
    vkCtx->nb_comp_queues            = 1;
    vkCtx->queue_family_encode_index = -1;
    vkCtx->nb_encode_queues          = 0;
    vkCtx->queue_family_decode_index = (int)m_DecodeQueueFamily;
    vkCtx->nb_decode_queues          = (m_DecodeQueueFamily != UINT32_MAX) ? 1 : 0;
#endif
    (void)videoFormat;

    int err = av_hwdevice_ctx_init(m_HwDeviceCtx);
    if (err < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.a av_hwdevice_ctx_init failed: %d", err);
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.a AVHWDeviceContext init OK "
                "(QF gfx=%u decode=%u, %u/%u queue families wired, num=1 each)",
                m_QueueFamily, m_DecodeQueueFamily, vkCtx->nb_qf, qfCount);
    return true;
}

// §J.3.e.2.i.8 Phase 1.0 — VkVideoSessionKHR scaffold (skip FFmpeg entirely).
//
// 流程：
//   1. 從 videoFormat 推 codec (H.264 / H.265 / AV1)
//   2. 建 VkVideoProfileInfoKHR (跟 probe 同邏輯, codec-specific pNext)
//   3. vkCreateVideoSessionKHR (queueFamilyIndex = m_DecodeQueueFamily,
//      pictureFormat = NV12, max DPB / refs from probe values)
//   4. vkGetVideoSessionMemoryRequirementsKHR → N 個 binding requirements
//   5. 逐一 vkAllocateMemory + 收集 BindSessionMemoryInfoKHR
//   6. vkBindVideoSessionMemoryKHR 一次 bind 所有
//
// Phase 1.0 stops here.  m_VideoSessionParams 在 1.1 SPS/PPS parse 後才建.
//
// v1.4.140 §J.3.e.2.i.55b — streamWidth / streamHeight 從 caller 傳入, 用
// 來算 maxCodedExtent (round up 到 codec pictureGranularity). 之前寫死
// 4096×4096 在 AMD APU 上跟 FFmpeg 自己創的 4K hwaccel session 並存時
// 超過 video decode IP context budget → driver crash. 收成 stream 尺寸
// 後 session 記憶體小一個量級, 跟 FFmpeg 共存能 fit AMD APU.
bool VkFrucRenderer::createVideoSession(int videoFormat, uint32_t streamWidth, uint32_t streamHeight)
{
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateVideoSession  = (PFN_vkCreateVideoSessionKHR)getDevPa(m_Device, "vkCreateVideoSessionKHR");
    auto pfnGetVidSessMemReq    = (PFN_vkGetVideoSessionMemoryRequirementsKHR)getDevPa(m_Device, "vkGetVideoSessionMemoryRequirementsKHR");
    auto pfnBindVidSessMem      = (PFN_vkBindVideoSessionMemoryKHR)getDevPa(m_Device, "vkBindVideoSessionMemoryKHR");
    auto pfnAllocMem            = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnGetMemProps         = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateVideoSession || !pfnGetVidSessMemReq || !pfnBindVidSessMem
        || !pfnAllocMem || !pfnGetMemProps) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 video session PFN missing");
        return false;
    }

    // ── Step 1: codec profile from videoFormat ──
    // §J.3.e.2.i.8 Phase 1.3 — populate as MEMBERS (m_VideoProfile + matching
    // codec-specific m_*ProfileInfo) so they stay alive for bitstream buffer +
    // DPB image creation that needs to chain VkVideoProfileListInfoKHR.
    VkVideoCodecOperationFlagBitsKHR codecOp;
    const char* codecName;
    const char* stdName;
    uint32_t    stdVersion = 0;
    void* codecProfilePNext = nullptr;
    uint32_t maxDpbSlots, maxRefs;
    m_H264ProfileInfo = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR };
    m_H265ProfileInfo = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR };
    m_AV1ProfileInfo  = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR  };
    if (videoFormat & VIDEO_FORMAT_MASK_H264) {
        codecOp = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        codecName = "H.264 Main";
        stdName = VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME;
        stdVersion = VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION;
        m_H264ProfileInfo.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        m_H264ProfileInfo.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;
        codecProfilePNext = &m_H264ProfileInfo;
        maxDpbSlots = 17; maxRefs = 16;
    } else if (videoFormat & VIDEO_FORMAT_MASK_H265) {
        codecOp = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        codecName = "H.265 Main";
        stdName = VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME;
        stdVersion = VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION;
        m_H265ProfileInfo.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
        codecProfilePNext = &m_H265ProfileInfo;
        maxDpbSlots = 16; maxRefs = 16;
    } else if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
        codecOp = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
        codecName = "AV1 Main";
        stdName = VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_EXTENSION_NAME;
        stdVersion = VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_SPEC_VERSION;
        m_AV1ProfileInfo.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
        // §J.3.e.2.i.8 Phase 3d.5 — filmGrainSupport=TRUE didn't help and
        // introduced VUID-07212 cleanup warning; reverted to FALSE.  The
        // remaining black output is not film-grain related.
        m_AV1ProfileInfo.filmGrainSupport = VK_FALSE;
        codecProfilePNext = &m_AV1ProfileInfo;
        maxDpbSlots = 16; maxRefs = 16;
    } else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 unsupported videoFormat=0x%x", videoFormat);
        return false;
    }

    m_VideoProfile = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR };
    m_VideoProfile.pNext               = codecProfilePNext;
    m_VideoProfile.videoCodecOperation = codecOp;
    m_VideoProfile.chromaSubsampling   = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    m_VideoProfile.lumaBitDepth        = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    m_VideoProfile.chromaBitDepth      = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    m_VideoProfileReady                = true;
    VkVideoProfileInfoKHR& profile = m_VideoProfile;  // alias for downstream code below

    // ── Step 2: Std header version (codec-specific extension struct) ──
    VkExtensionProperties stdHeaderVer = {};
    strncpy_s(stdHeaderVer.extensionName, sizeof(stdHeaderVer.extensionName), stdName, _TRUNCATE);
    stdHeaderVer.specVersion = stdVersion;

    // ── Step 3: vkCreateVideoSessionKHR ──
    // v1.4.140 §J.3.e.2.i.55b — maxCodedExtent 收成實際 stream 尺寸, round up
    // 到 codec pictureGranularity 對齊 (H.264/H.265 = 16, AV1 = 128, 都統一
    // 用 128 align 保守安全). 之前寫死 4096×4096 在 AMD APU 上跟 FFmpeg 自己
    // 創的 hwaccel session 並存時 driver 配 context 超 budget → crash.
    // Stream 尺寸偶爾沒給 (0/0) 就 fallback 1920×1088 (1080p 常見值).
    constexpr uint32_t kAlign = 128;
    uint32_t alignedW = streamWidth  > 0 ? ((streamWidth  + kAlign - 1) / kAlign) * kAlign : 1920;
    uint32_t alignedH = streamHeight > 0 ? ((streamHeight + kAlign - 1) / kAlign) * kAlign : 1088;
    VkVideoSessionCreateInfoKHR vsci = { VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR };
    vsci.queueFamilyIndex             = m_DecodeQueueFamily;
    vsci.flags                        = 0;
    vsci.pVideoProfile                = &profile;
    vsci.pictureFormat                = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;  // NV12
    vsci.maxCodedExtent               = { alignedW, alignedH };
    vsci.referencePictureFormat       = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    vsci.maxDpbSlots                  = maxDpbSlots;
    vsci.maxActiveReferencePictures   = maxRefs;
    vsci.pStdHeaderVersion            = &stdHeaderVer;

    VkResult vr = pfnCreateVideoSession(m_Device, &vsci, nullptr, &m_VideoSession);
    if (vr != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 vkCreateVideoSessionKHR(%s) rc=%d",
                     codecName, (int)vr);
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.8 VkVideoSessionKHR created (%s, dpb=%u refs=%u, max=%ux%u stream=%ux%u)",
                codecName, maxDpbSlots, maxRefs, alignedW, alignedH, streamWidth, streamHeight);

    // ── Step 4-6: memory bindings ──
    uint32_t reqCount = 0;
    pfnGetVidSessMemReq(m_Device, m_VideoSession, &reqCount, nullptr);
    std::vector<VkVideoSessionMemoryRequirementsKHR> reqs(reqCount, { VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR });
    // §REVIEW-1215 R067：不成立——報告擔心第二次查詢的數量變大會讀出 reqs 的範圍：規格規定回傳的數量不會超過傳入的容量。
    // 數量變少或查詢失敗時，後段元素的 memoryTypeBits 是 0，下面 findMemType 找不到型別就 return false。
    // （這條原生 Vulkan 解碼路徑要 VIPLE_VKFRUC_NATIVE_DECODE=1 才啟用。）
    pfnGetVidSessMemReq(m_Device, m_VideoSession, &reqCount, reqs.data());

    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetMemProps(m_PhysicalDevice, &memProps);
    // Find memory type matching memoryTypeBits.  優先嘗試 DEVICE_LOCAL,
    // 找不到就退到任何 driver 允許的 type —— video session 某些 binding
    // (如 control state / context buffer) driver 給非 DEVICE_LOCAL 的
    // memory 要求是正常的.
    auto findMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags preferred) -> int {
        // Pass 1: try preferred (DEVICE_LOCAL)
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & preferred) == preferred) return (int)i;
        }
        // Pass 2: any allowed type
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if (typeBits & (1u << i)) return (int)i;
        }
        return -1;
    };

    std::vector<VkBindVideoSessionMemoryInfoKHR> binds(reqCount, { VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR });
    m_VideoSessionMem.assign(reqCount, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < reqCount; i++) {
        int mti = findMemType(reqs[i].memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mti < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.8 video session mem[%u] no compatible memory type (typeBits=0x%x)",
                         i, reqs[i].memoryRequirements.memoryTypeBits);
            return false;
        }
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.allocationSize  = reqs[i].memoryRequirements.size;
        mai.memoryTypeIndex = (uint32_t)mti;
        if (pfnAllocMem(m_Device, &mai, nullptr, &m_VideoSessionMem[i]) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.8 video session mem[%u] vkAllocateMemory failed (size=%llu)",
                         i, (unsigned long long)reqs[i].memoryRequirements.size);
            return false;
        }
        binds[i].memoryBindIndex = reqs[i].memoryBindIndex;
        binds[i].memory          = m_VideoSessionMem[i];
        binds[i].memoryOffset    = 0;
        binds[i].memorySize      = reqs[i].memoryRequirements.size;
    }
    if (pfnBindVidSessMem(m_Device, m_VideoSession, reqCount, binds.data()) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 vkBindVideoSessionMemoryKHR failed");
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.8 video session memory bound (%u bindings)",
                reqCount);

    m_VideoCodec = videoFormat;  // remember which codec for Phase 1.1+
    return true;
}

// §J.3.e.2.i.8 Phase 1.1 — VkVideoSessionParametersKHR (empty slots).
//
// 建空的 parameters object，預留 max VPS/SPS/PPS slots. 之後 stream 收到
// VPS/SPS/PPS NAL 時用 vkUpdateVideoSessionParametersKHR 動態加進去 ——
// 不需要 init 時就有 parameter sets.
//
// H.264: maxStdSPSCount + maxStdPPSCount
// H.265: maxStdVPSCount + maxStdSPSCount + maxStdPPSCount
// AV1:   maxStdSequenceHeaderCount
bool VkFrucRenderer::createVideoSessionParameters(int videoFormat)
{
    if (m_VideoSession == VK_NULL_HANDLE) return false;

    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateVidSessParams = (PFN_vkCreateVideoSessionParametersKHR)getDevPa(
        m_Device, "vkCreateVideoSessionParametersKHR");
    if (!pfnCreateVidSessParams) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 vkCreateVideoSessionParametersKHR PFN missing");
        return false;
    }

    VkVideoSessionParametersCreateInfoKHR vspCi = {
        VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR
    };
    vspCi.videoSession = m_VideoSession;
    vspCi.videoSessionParametersTemplate = VK_NULL_HANDLE;

    // codec-specific create struct
    VkVideoDecodeH264SessionParametersCreateInfoKHR h264ParamsCi = {
        VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR
    };
    VkVideoDecodeH265SessionParametersCreateInfoKHR h265ParamsCi = {
        VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR
    };
    VkVideoDecodeAV1SessionParametersCreateInfoKHR av1ParamsCi = {
        VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR
    };
    const char* codecName;
    if (videoFormat & VIDEO_FORMAT_MASK_H264) {
        h264ParamsCi.maxStdSPSCount  = 32;  // H.264 spec max
        h264ParamsCi.maxStdPPSCount  = 256;
        h264ParamsCi.pParametersAddInfo = nullptr;  // empty initial
        vspCi.pNext = &h264ParamsCi;
        codecName = "H.264";
    } else if (videoFormat & VIDEO_FORMAT_MASK_H265) {
        h265ParamsCi.maxStdVPSCount  = 16;   // H.265 spec max
        h265ParamsCi.maxStdSPSCount  = 16;
        h265ParamsCi.maxStdPPSCount  = 64;
        h265ParamsCi.pParametersAddInfo = nullptr;
        vspCi.pNext = &h265ParamsCi;
        codecName = "H.265";
    } else if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
        // AV1 sequence header: only 1 active per session typically.
        // Need to provide a non-null pStdSequenceHeader at create time
        // (AV1 spec says session params requires a sequence header).
        // For Phase 1.1 placeholder: zero-init struct (will fail if driver
        // strictly validates).  Phase 1.2 will populate from parsed AV1
        // sequence OBU.
        static StdVideoAV1SequenceHeader av1SeqHdr = {};
        av1ParamsCi.pStdSequenceHeader = &av1SeqHdr;
        vspCi.pNext = &av1ParamsCi;
        codecName = "AV1";
    } else {
        return false;
    }

    VkResult vr = pfnCreateVidSessParams(m_Device, &vspCi, nullptr, &m_VideoSessionParams);
    if (vr != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 vkCreateVideoSessionParametersKHR(%s) rc=%d",
                     codecName, (int)vr);
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.8 VkVideoSessionParametersKHR created (%s, empty slots)",
                codecName);
    return true;
}

// §J.3.e.2.i.8 Phase 1.2 — native VK decode hook (renderer.h interface).
// 只有 m_VideoSession 真的建好才接收 NAL bytes.  Phase 1.1b parser 還沒接,
// 目前只統計 NAL types + log 每 5 秒給 diagnostic.
bool VkFrucRenderer::acceptsNativeDecode() const
{
    // Phase 1 disabled by default: 不在 Phase 1.x 完整前接管 decode.
    // 設 VIPLE_VKFRUC_NATIVE_DECODE=1 才 opt-in.  之後 Phase 1.4 完成且
    // 走通 stream 後拆 gate.
    static const bool wantNative = qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_DECODE") != 0;
    // §REVIEW-1104：原生 Vulkan 解碼僅支援 8-bit 4:2:0，對非 8-bit 或非 4:2:0 串流回傳 false 以擋住 NAL 進入 native 路徑。
    if (m_VideoFormat & (VIDEO_FORMAT_MASK_10BIT | VIDEO_FORMAT_MASK_YUV444)) return false;
    return wantNative && (m_VideoSession != VK_NULL_HANDLE);
}

bool VkFrucRenderer::isNativelyDecodingCurrentCodec() const
{
    // §J.3.e.2.i.8 Phase 3d.3 — accurate per-codec native-decode probe.
    //
    //   * H.265: Phase 1 + 1.5b stable, vkCmdDecodeVideoKHR fires every frame.
    //   * H.264: Phase 2 (v1.3.273+) parser ported, submitDecodeFrameH264 lands
    //     in the same patch.  Treated like H.265 — always native when env var on.
    //   * AV1: parser dispatch + sequence-header rebuild work, but the actual
    //     vkCmdDecodeVideoKHR submit is gated behind VIPLE_VKFRUC_NATIVE_AV1_SUBMIT
    //     pending Phase 3d.5 GPU-side grey diagnosis; without that env var
    //     AV1 streams flow through FFmpeg libdav1d so we report "not native".
    if (!acceptsNativeDecode()) return false;
    if (m_VideoCodec & VIDEO_FORMAT_MASK_H265) return true;
    if (m_VideoCodec & VIDEO_FORMAT_MASK_H264) return true;
    if (m_VideoCodec & VIDEO_FORMAT_MASK_AV1) {
        static const bool av1SubmitEnabled =
            qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_AV1_SUBMIT") != 0;
        return av1SubmitEnabled;
    }
    return false;
}

void VkFrucRenderer::submitNativeDecodeUnit(const uint8_t* data, size_t len)
{
    // §J.3.e.2.i.8 Phase 1.1c — 把 NAL bytes 餵給 NvVideoParser.
    // Parser 內部解析 + 觸發 callback (StartVideoSequence / UpdatePictureParameters /
    // DecodePictureWithParameters) on VkFrucDecoderHandler.
    feedNalToNvParser(data, len);

    // Annex-B byte-stream NAL units: 0x000001 or 0x00000001 start code,
    // 然後 NAL header (HEVC 是 2 bytes, H.264 是 1 byte).
    // 此處掃 start codes 切出每個 NAL，分類 type 計數 (legacy diagnostic).
    if (!data || len < 4) return;
    // First-call diagnostic log so we know the intercept actually fires.
    if (m_NalCounts.total_packets == 0) {
        // §REVIEW-1215 R067：上面只保證 len >= 4，第 5、6 個位元組在首包只有 4～5 bytes 時會讀出界，不足的印 00
        const unsigned b4 = (len > 4) ? data[4] : 0u;
        const unsigned b5 = (len > 5) ? data[5] : 0u;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 native decode intercept ACTIVE — "
                    "first packet len=%zu first6bytes=%02x %02x %02x %02x %02x %02x",
                    len, data[0], data[1], data[2], data[3], b4, b5);
    }
    m_NalCounts.total_packets++;
    m_NalCounts.total_bytes += len;

    auto isStartCode = [](const uint8_t* p, size_t remain) -> int {
        if (remain >= 4 && p[0]==0 && p[1]==0 && p[2]==0 && p[3]==1) return 4;
        if (remain >= 3 && p[0]==0 && p[1]==0 && p[2]==1)            return 3;
        return 0;
    };

    // Find each NAL unit boundary.
    size_t i = 0;
    while (i < len) {
        int sc = isStartCode(data + i, len - i);
        if (!sc) { i++; continue; }
        size_t nalStart = i + sc;
        if (nalStart >= len) break;

        // Find next start code OR end of buffer.
        size_t nalEnd = len;
        for (size_t j = nalStart + 1; j + 2 < len; j++) {
            if (data[j] == 0 && data[j+1] == 0 && (data[j+2] == 1 || (data[j+2] == 0 && j+3 < len && data[j+3] == 1))) {
                nalEnd = j;
                break;
            }
        }

        // HEVC NAL header: forbidden_zero_bit(1) | nal_unit_type(6) | layer_id(6) | tid_plus1(3)
        // First byte: ((data[0] >> 1) & 0x3F) = nal_unit_type (HEVC).
        // For H.264: nal_unit_type = data[0] & 0x1F (5 bits).  Phase 1 focuses HEVC.
        uint8_t firstByte = data[nalStart];
        int hevcNalType = (firstByte >> 1) & 0x3F;
        switch (hevcNalType) {
            case 19: case 20:                  m_NalCounts.idr_slice++;       break;  // IDR_W_RADL / IDR_N_LP
            case 0:  case 1:  case 2:  case 3:                                       // TRAIL/TSA/STSA
            case 4:  case 5:  case 6:  case 7:                                       // RADL/RASL
            case 8:  case 9:                                                          // RASL_N etc
            case 16: case 17: case 18:                                               // BLA
            case 21:                          m_NalCounts.trailing_slice++;  break;  // CRA
            case 32:                          m_NalCounts.vps++;             break;
            case 33:                          m_NalCounts.sps++;             break;
            case 34:                          m_NalCounts.pps++;             break;
            case 35:                          m_NalCounts.aud++;             break;
            case 39:                          m_NalCounts.prefix_sei++;      break;
            default:                          m_NalCounts.other++;           break;
        }
        i = nalEnd;
    }

    // Periodic diagnostic log (every ~1s based on packet count at 60fps).
    if ((m_NalCounts.total_packets % 60) == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.8 NAL types VPS=%llu SPS=%llu PPS=%llu IDR=%llu trail=%llu AUD=%llu SEI=%llu other=%llu (packets=%llu, bytes=%.2f MB)",
                    (unsigned long long)m_NalCounts.vps,
                    (unsigned long long)m_NalCounts.sps,
                    (unsigned long long)m_NalCounts.pps,
                    (unsigned long long)m_NalCounts.idr_slice,
                    (unsigned long long)m_NalCounts.trailing_slice,
                    (unsigned long long)m_NalCounts.aud,
                    (unsigned long long)m_NalCounts.prefix_sei,
                    (unsigned long long)m_NalCounts.other,
                    (unsigned long long)m_NalCounts.total_packets,
                    m_NalCounts.total_bytes / (1024.0 * 1024.0));
    }
}

// §J.3.e.2.i.8 Phase 1.3d.2 debug — Vulkan validation messages → SDL_Log.
VkBool32 VKAPI_PTR VkFrucRenderer::debugMessengerCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*types*/,
    const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
    void* /*pUserData*/)
{
    if (!pCallbackData || !pCallbackData->pMessage) return VK_FALSE;
    int prio = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)   ? SDL_LOG_PRIORITY_ERROR :
               (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) ? SDL_LOG_PRIORITY_WARN  :
                                                                              SDL_LOG_PRIORITY_INFO;
    SDL_LogMessage(SDL_LOG_CATEGORY_APPLICATION, (SDL_LogPriority)prio,
                   "[VVL] %s: %s",
                   pCallbackData->pMessageIdName ? pCallbackData->pMessageIdName : "?",
                   pCallbackData->pMessage);
    return VK_FALSE;
}

void VkFrucRenderer::destroyVideoSession()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyVidSessParams = (PFN_vkDestroyVideoSessionParametersKHR)getDevPa(m_Device, "vkDestroyVideoSessionParametersKHR");
    auto pfnDestroyVidSess       = (PFN_vkDestroyVideoSessionKHR)getDevPa(m_Device, "vkDestroyVideoSessionKHR");
    auto pfnFreeMem              = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
    if (m_VideoSessionParams && pfnDestroyVidSessParams) {
        pfnDestroyVidSessParams(m_Device, m_VideoSessionParams, nullptr);
        m_VideoSessionParams = VK_NULL_HANDLE;
    }
    if (m_VideoSession && pfnDestroyVidSess) {
        pfnDestroyVidSess(m_Device, m_VideoSession, nullptr);
        m_VideoSession = VK_NULL_HANDLE;
    }
    if (pfnFreeMem) {
        for (auto m : m_VideoSessionMem) {
            if (m) pfnFreeMem(m_Device, m, nullptr);
        }
    }
    m_VideoSessionMem.clear();

    // §J.3.e.2.i.8 Phase 1.1d — reset H.265 param-set tracking so a restart
    // re-uploads VPS/SPS/PPS into the new session params object.
    m_pfnUpdateVideoSessionParams = nullptr;
    m_H265SessionParamsSeq        = 0;
    m_H265VpsSeqSeen.clear();
    m_H265SpsSeqSeen.clear();
    m_H265PpsSeqSeen.clear();
    // §J.3.e.2.i.8 Phase 2 — same for H.264 (SPS+PPS, no VPS).
    m_H264SessionParamsSeq        = 0;
    m_H264SpsSeqSeen.clear();
    m_H264PpsSeqSeen.clear();

    // §J.3.e.2.i.8 Phase 3b.1 — reset AV1 sequence-header tracking so a restart
    // rebuilds session params from the fresh placeholder + first parser-supplied
    // sequence header.
    m_pfnDestroyVideoSessionParams = nullptr;
    m_pfnCreateVideoSessionParams  = nullptr;
    m_AV1SeqHdrSeqSeen             = 0;
    m_AV1SeqHdrApplied             = false;

    // §J.3.e.2.i.8 Phase 1.3 — invalidate codec profile so subsequent bitstream
    // buffer / DPB image allocations refuse to chain into stale state.
    m_VideoProfileReady = false;
}

// §J.3.e.2.i.8 Phase 1.3a — GPU bitstream buffer factory.
//
// Parser asks for a buffer via GetBitstreamBuffer; we hand back a host-visible
// + host-coherent VkBuffer with VIDEO_DECODE_SRC_BIT_KHR usage and the codec
// profile chained in pNext.  Persistently mapped (parser writes NAL bytes via
// returned mapped pointer; decode queue reads via VkBuffer handle).
//
// Sharing mode EXCLUSIVE — buffer ownership lives on m_DecodeQueueFamily; host
// mapping doesn't need queue-family ownership transfer per Vulkan spec.
bool VkFrucRenderer::createGpuBitstreamBuffer(VkDeviceSize size,
                                              VkBuffer& outBuffer,
                                              VkDeviceMemory& outMemory,
                                              void*& outMappedPtr,
                                              VkDeviceSize& outActualSize)
{
    outBuffer    = VK_NULL_HANDLE;
    outMemory    = VK_NULL_HANDLE;
    outMappedPtr = nullptr;
    outActualSize = 0;

    if (!m_VideoProfileReady || m_Device == VK_NULL_HANDLE) {
        return false;
    }

    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateBuffer    = (PFN_vkCreateBuffer)getDevPa(m_Device, "vkCreateBuffer");
    auto pfnDestroyBuffer   = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
    auto pfnGetBufMemReq    = (PFN_vkGetBufferMemoryRequirements)getDevPa(m_Device, "vkGetBufferMemoryRequirements");
    auto pfnAllocMem        = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnFreeMem         = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
    auto pfnBindBufMem      = (PFN_vkBindBufferMemory)getDevPa(m_Device, "vkBindBufferMemory");
    auto pfnMapMem          = (PFN_vkMapMemory)getDevPa(m_Device, "vkMapMemory");
    auto pfnGetMemProps     = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateBuffer || !pfnGetBufMemReq || !pfnAllocMem || !pfnBindBufMem
        || !pfnMapMem || !pfnGetMemProps) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3a bitstream buffer PFN missing");
        return false;
    }

    VkVideoProfileListInfoKHR profileList = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR };
    profileList.profileCount = 1;
    profileList.pProfiles    = &m_VideoProfile;

    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.pNext       = &profileList;
    bci.size        = size;
    bci.usage       = VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    bci.queueFamilyIndexCount = 0;
    bci.pQueueFamilyIndices   = nullptr;

    VkResult vr = pfnCreateBuffer(m_Device, &bci, nullptr, &outBuffer);
    if (vr != VK_SUCCESS || outBuffer == VK_NULL_HANDLE) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3a vkCreateBuffer rc=%d size=%llu",
                     (int)vr, (unsigned long long)size);
        return false;
    }

    VkMemoryRequirements memReq = {};
    pfnGetBufMemReq(m_Device, outBuffer, &memReq);

    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetMemProps(m_PhysicalDevice, &memProps);

    // Pick host-visible + host-coherent so writes are immediately visible to GPU.
    int mti = -1;
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReq.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & want) == want) {
            mti = (int)i;
            break;
        }
    }
    if (mti < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3a no host-coherent memory type "
                     "(typeBits=0x%x)", memReq.memoryTypeBits);
        if (pfnDestroyBuffer) pfnDestroyBuffer(m_Device, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize  = memReq.size;
    mai.memoryTypeIndex = (uint32_t)mti;

    vr = pfnAllocMem(m_Device, &mai, nullptr, &outMemory);
    if (vr != VK_SUCCESS || outMemory == VK_NULL_HANDLE) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3a vkAllocateMemory rc=%d size=%llu",
                     (int)vr, (unsigned long long)memReq.size);
        if (pfnDestroyBuffer) pfnDestroyBuffer(m_Device, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        return false;
    }

    vr = pfnBindBufMem(m_Device, outBuffer, outMemory, 0);
    if (vr != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3a vkBindBufferMemory rc=%d", (int)vr);
        if (pfnFreeMem) pfnFreeMem(m_Device, outMemory, nullptr);
        if (pfnDestroyBuffer) pfnDestroyBuffer(m_Device, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        outMemory = VK_NULL_HANDLE;
        return false;
    }

    vr = pfnMapMem(m_Device, outMemory, 0, memReq.size, 0, &outMappedPtr);
    if (vr != VK_SUCCESS || !outMappedPtr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3a vkMapMemory rc=%d", (int)vr);
        if (pfnFreeMem) pfnFreeMem(m_Device, outMemory, nullptr);
        if (pfnDestroyBuffer) pfnDestroyBuffer(m_Device, outBuffer, nullptr);
        outBuffer    = VK_NULL_HANDLE;
        outMemory    = VK_NULL_HANDLE;
        outMappedPtr = nullptr;
        return false;
    }

    outActualSize = memReq.size;
    return true;
}

void VkFrucRenderer::destroyGpuBitstreamBuffer(VkBuffer buffer, VkDeviceMemory memory)
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnUnmapMem      = (PFN_vkUnmapMemory)getDevPa(m_Device, "vkUnmapMemory");
    auto pfnFreeMem       = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
    auto pfnDestroyBuffer = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
    if (memory != VK_NULL_HANDLE && pfnUnmapMem) pfnUnmapMem(m_Device, memory);
    if (buffer != VK_NULL_HANDLE && pfnDestroyBuffer) pfnDestroyBuffer(m_Device, buffer, nullptr);
    if (memory != VK_NULL_HANDLE && pfnFreeMem) pfnFreeMem(m_Device, memory, nullptr);
}

// §J.3.e.2.i.8 Phase 1.3c — decode queue handle + cmd pool + cmd buffer + fence + sem.
//
// Allocated once after createVideoSession.  Destroyed before destroyVideoSession
// so the cmd buffer doesn't outlive the session it references.
bool VkFrucRenderer::createDecodeCommandResources()
{
    if (m_DecodeQueueFamily == UINT32_MAX || m_Device == VK_NULL_HANDLE) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c no decode queue family available");
        return false;
    }

    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnGetDeviceQueue       = (PFN_vkGetDeviceQueue)getDevPa(m_Device, "vkGetDeviceQueue");
    auto pfnCreateCommandPool    = (PFN_vkCreateCommandPool)getDevPa(m_Device, "vkCreateCommandPool");
    auto pfnAllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)getDevPa(m_Device, "vkAllocateCommandBuffers");
    auto pfnCreateFence          = (PFN_vkCreateFence)getDevPa(m_Device, "vkCreateFence");
    auto pfnCreateSemaphore      = (PFN_vkCreateSemaphore)getDevPa(m_Device, "vkCreateSemaphore");
    if (!pfnGetDeviceQueue || !pfnCreateCommandPool || !pfnAllocateCommandBuffers
        || !pfnCreateFence || !pfnCreateSemaphore) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c decode cmd PFN missing");
        return false;
    }

    // Decode queue: index 0 of the decode queue family (we only requested 1
    // queue from this family in createLogicalDevice).
    pfnGetDeviceQueue(m_Device, m_DecodeQueueFamily, 0, &m_DecodeQueue);
    if (m_DecodeQueue == VK_NULL_HANDLE) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c vkGetDeviceQueue returned NULL "
                     "for QF %u", m_DecodeQueueFamily);
        return false;
    }

    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpi.queueFamilyIndex = m_DecodeQueueFamily;
    cpi.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (pfnCreateCommandPool(m_Device, &cpi, nullptr, &m_DecodeCmdPool) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c vkCreateCommandPool failed");
        destroyDecodeCommandResources();
        return false;
    }

    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool        = m_DecodeCmdPool;
    cbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (pfnAllocateCommandBuffers(m_Device, &cbai, &m_DecodeCmdBuf) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c vkAllocateCommandBuffers failed");
        destroyDecodeCommandResources();
        return false;
    }

    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;  // first wait succeeds immediately
    if (pfnCreateFence(m_Device, &fci, nullptr, &m_DecodeFence) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c vkCreateFence failed");
        destroyDecodeCommandResources();
        return false;
    }

    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    if (pfnCreateSemaphore(m_Device, &sci, nullptr, &m_DecodeDoneSem) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c vkCreateSemaphore failed");
        destroyDecodeCommandResources();
        return false;
    }

    // §J.3.e.2.i.8 Phase 1.5b — timeline semaphore for cross-queue sync.
    // Initial value 0; first decode signals 1, graphics waits >=1, etc.
    VkSemaphoreTypeCreateInfo timelineType = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    timelineType.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    timelineType.initialValue  = 0;
    VkSemaphoreCreateInfo timelineSci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    timelineSci.pNext = &timelineType;
    if (pfnCreateSemaphore(m_Device, &timelineSci, nullptr, &m_TimelineSem) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.5b timeline vkCreateSemaphore failed");
        destroyDecodeCommandResources();
        return false;
    }
    m_TimelineNext.store(1);
    m_LastDecodeValue.store(0);

    // §J.3.e.2.i.8 Phase 1.5c — graphics→decode timeline semaphore, mirrors
    // m_TimelineSem in the opposite direction.  Replaces racey m_LastGraphicsFence.
    if (pfnCreateSemaphore(m_Device, &timelineSci, nullptr, &m_GfxTimelineSem) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.5c gfx timeline vkCreateSemaphore failed");
        destroyDecodeCommandResources();
        return false;
    }
    m_GfxTimelineNext.store(1);
    m_LastGraphicsValue.store(0);

    m_DecodeCmdReady   = true;
    m_DecodeNeedsReset = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.3c decode cmd resources ready "
                "(QF=%u, queue=%p, pool/cmdbuf/fence/sem allocated)",
                m_DecodeQueueFamily, (void*)m_DecodeQueue);
    return true;
}

void VkFrucRenderer::destroyDecodeCommandResources()
{
    if (m_Device == VK_NULL_HANDLE) {
        m_DecodeCmdReady = false;
        return;
    }
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroySemaphore  = (PFN_vkDestroySemaphore)getDevPa(m_Device, "vkDestroySemaphore");
    auto pfnDestroyFence      = (PFN_vkDestroyFence)getDevPa(m_Device, "vkDestroyFence");
    auto pfnFreeCommandBuffers= (PFN_vkFreeCommandBuffers)getDevPa(m_Device, "vkFreeCommandBuffers");
    auto pfnDestroyCommandPool= (PFN_vkDestroyCommandPool)getDevPa(m_Device, "vkDestroyCommandPool");

    // Idle the device so any in-flight decode submission completes before we
    // free its referenced cmd buffer / fence.
    if (getDevPa) waitDeviceIdleSafe(m_Device, getDevPa, m_DeviceLost, "destroy-decode-cmd");

    if (m_DecodeDoneSem  != VK_NULL_HANDLE && pfnDestroySemaphore)
        pfnDestroySemaphore(m_Device, m_DecodeDoneSem, nullptr);
    if (m_TimelineSem != VK_NULL_HANDLE && pfnDestroySemaphore)
        pfnDestroySemaphore(m_Device, m_TimelineSem, nullptr);
    m_TimelineSem = VK_NULL_HANDLE;
    m_TimelineNext.store(1);
    m_LastDecodeValue.store(0);
    if (m_GfxTimelineSem != VK_NULL_HANDLE && pfnDestroySemaphore)
        pfnDestroySemaphore(m_Device, m_GfxTimelineSem, nullptr);
    m_GfxTimelineSem = VK_NULL_HANDLE;
    m_GfxTimelineNext.store(1);
    m_LastGraphicsValue.store(0);
    if (m_DecodeFence    != VK_NULL_HANDLE && pfnDestroyFence)
        pfnDestroyFence(m_Device, m_DecodeFence, nullptr);
    if (m_DecodeCmdBuf   != VK_NULL_HANDLE && pfnFreeCommandBuffers && m_DecodeCmdPool != VK_NULL_HANDLE)
        pfnFreeCommandBuffers(m_Device, m_DecodeCmdPool, 1, &m_DecodeCmdBuf);
    if (m_DecodeCmdPool  != VK_NULL_HANDLE && pfnDestroyCommandPool)
        pfnDestroyCommandPool(m_Device, m_DecodeCmdPool, nullptr);

    m_DecodeDoneSem    = VK_NULL_HANDLE;
    m_DecodeFence      = VK_NULL_HANDLE;
    m_DecodeCmdBuf     = VK_NULL_HANDLE;
    m_DecodeCmdPool    = VK_NULL_HANDLE;
    m_DecodeQueue      = VK_NULL_HANDLE;
    m_DecodeCmdReady   = false;
    m_DecodeNeedsReset = true;
}

bool VkFrucRenderer::prepareDecoderContext(AVCodecContext* context, AVDictionary** options)
{
    (void)options;
    // §B Phase B 重啟 — composite path: lazy init the D3D11 device + bridge
    // on first prepareDecoderContext, then bind D3D11VA hw_device_ctx so
    // ffmpeg decodes into our SHARED_NTHANDLE-capable ID3D11Texture2D pool.
    if (m_CompositeMode == CompositeMode::D3D11_HEVC) {
        if (!m_BridgeInitDone && !initializeCompositeD3D11()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-COMPOSITE] prepareDecoderContext: "
                         "initializeCompositeD3D11() failed — falling back");
            return false;
        }
        if (!m_BridgeHwDeviceCtx) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-COMPOSITE] prepareDecoderContext: "
                         "m_BridgeHwDeviceCtx is null after init");
            return false;
        }
        context->hw_device_ctx = av_buffer_ref(m_BridgeHwDeviceCtx);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] prepareDecoderContext OK — ffmpeg "
                    "will decode into D3D11 NV12 array on our composite device");
        return true;
    }
#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)
    // §K.linux — VAAPI composite path: lazy init on first prepareDecoderContext.
    if (m_CompositeMode == CompositeMode::VAAPI_VK) {
        if (!m_VAAPIBridgeInitDone && !initializeCompositeVAAPI()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VAAPI-VK] prepareDecoderContext: "
                         "initializeCompositeVAAPI() failed — falling back");
            return false;
        }
        if (!m_BridgeVAAPIDevCtx) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VAAPI-VK] prepareDecoderContext: "
                         "m_BridgeVAAPIDevCtx is null after init");
            return false;
        }
        context->hw_device_ctx = av_buffer_ref(m_BridgeVAAPIDevCtx);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VAAPI-VK] prepareDecoderContext OK — ffmpeg "
                    "will decode into VAAPI NV12 surfaces on /dev/dri/renderD128");
        return true;
    }
#endif
    // §J.3.e.2.i.3.e-SW — software-upload mode: no hwaccel binding, ffmpeg
    // decodes in CPU into AV_PIX_FMT_NV12 frames that we upload via our
    // staging buffer.
    if (m_SwMode) {
        (void)context;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW prepareDecoderContext OK "
                    "(software decode path; no hw_device_ctx binding)");
        return true;
    }
    if (m_HwDeviceCtx == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.3.a prepareDecoderContext called "
                    "without m_HwDeviceCtx ready");
        return false;
    }
    context->hw_device_ctx = av_buffer_ref(m_HwDeviceCtx);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.a prepareDecoderContext OK — ffmpeg "
                "will decode into AVVkFrame on our VkDevice");
    return true;
}

// §B Phase B 重啟 — composite path frames-context override.  Force
// SHARED|SHARED_NTHANDLE on every decoder-allocated NV12 array texture so
// the bridge can call CreateSharedHandle on them in B2 / B7.  Non-D3D11
// modes (SW, Vulkan-native) leave the parent class default in place
// (renderer.h base does nothing).
bool VkFrucRenderer::prepareDecoderContextInGetFormat(AVCodecContext* context,
                                                     AVPixelFormat pixelFormat)
{
#ifdef Q_OS_WIN32
    if (m_CompositeMode == CompositeMode::D3D11_HEVC) {
        av_buffer_unref(&context->hw_frames_ctx);
        int err = avcodec_get_hw_frames_parameters(context, m_BridgeHwDeviceCtx,
                                                   pixelFormat, &context->hw_frames_ctx);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-COMPOSITE] B6 avcodec_get_hw_frames_parameters "
                         "(D3D11VA) rc=%d", err);
            return false;
        }
        auto* framesCtx = reinterpret_cast<AVHWFramesContext*>(context->hw_frames_ctx->data);
        auto* d3dFrames = reinterpret_cast<AVD3D11VAFramesContext*>(framesCtx->hwctx);
        d3dFrames->MiscFlags |= D3D11_RESOURCE_MISC_SHARED
                              | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        // BindFlags stay default; we never sample these from a D3D11
        // shader (Vulkan side does the sampling via imported VkImage).

        err = av_hwframe_ctx_init(context->hw_frames_ctx);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-COMPOSITE] B6 av_hwframe_ctx_init rc=%d "
                         "(SHARED_NTHANDLE allocation rejected by driver?)", err);
            av_buffer_unref(&context->hw_frames_ctx);
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] B6 prepareDecoderContextInGetFormat OK "
                    "— D3D11VA frames-context with SHARED_NTHANDLE ready");
        return true;
    }
#endif
    // Other paths: defer to base (no-op).  Returning true mirrors the
    // base-class default contract (caller's invariant: false → init fail).
    (void)context;
    (void)pixelFormat;
    return true;
}

// §B Phase B 重啟 — composite path D3D11 device + bridge bring-up.
// Called lazily from prepareDecoderContext the first time the cascade
// hands us a D3D11_HEVC ctx.  Vulkan side (VkInstance/PhysicalDevice/
// Device) is already created by initialize() upstream of cascade, so
// LUID match has a real Vulkan side to compare against.
//
// Steps:
//   1. CreateDXGIFactory1 → enumerate adapters, pick the one whose LUID
//      matches our VkPhysicalDevice (typically the only iGPU/dGPU
//      present, but laptop-hybrid-graphics setups can have multiple)
//   2. D3D11CreateDevice with BGRA_SUPPORT + VIDEO_SUPPORT + MULTITHREADED,
//      feature levels 11_1 → 10_0 fallback
//   3. QI ID3D11Device5 + ID3D11DeviceContext4 — required for shared-NT
//      fence (B4)
//   4. av_hwdevice_ctx_alloc(D3D11VA) + populate AVD3D11VADeviceContext
//      with our device + ctx + lock callbacks → av_hwdevice_ctx_init
//   5. Construct D3D11VkBridge, initialize() with adapter+device5+vk
//      handles, then createFenceSync()
//
// On any failure, partial cleanup happens here and returns false; caller
// (prepareDecoderContext) propagates the failure and the cascade falls
// back to PlVkRenderer or SW.
bool VkFrucRenderer::initializeCompositeD3D11()
{
#ifndef Q_OS_WIN32
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[VIPLE-VKFRUC-COMPOSITE] composite path is Windows-only");
    return false;
#else
    if (m_BridgeInitDone) return true;

    // §B B10 — sticky failure latch.  Once the first bring-up attempt
    // fails, every subsequent prepareDecoderContext for this same
    // VkFrucRenderer instance also fails fast (no retry).  This lets the
    // cascade move on to pass=1 / D3D11VARenderer instead of re-running
    // D3D11CreateDevice + LUID match every frame.
    // §REVIEW-1215 R067：不修——D3D11 composite 這條路徑目前在 ffmpeg.cpp 以 `false &&` 關閉（§REVIEW-1103：未驗證），
    // 整段走不到。這個 thread_local 失敗鎖存跨實例不重置、m_BridgeImports 以 texture 指標為 key 且不淘汰、
    // 匯入時固定用 NV12 格式不看 desc.Format（10-bit 沒有另外擋）這三件事，都要等這條路徑要啟用時連同實機驗證一起處理；
    // 現在改了沒有任何方式驗。
    static thread_local bool s_BridgeBringupFailed = false;
    if (s_BridgeBringupFailed) {
        return false;
    }
    // RAII helper: on any early return below we mark the latch and let
    // teardownCompositeD3D11 drop any partial state.
    struct FailLatch {
        VkFrucRenderer* self;
        bool* flag;
        bool armed = true;
        ~FailLatch() {
            if (armed) {
                *flag = true;
                self->teardownCompositeD3D11();
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-COMPOSITE] B10 bringup failed — "
                            "cascade will fall through to D3D11VARenderer / SW");
            }
        }
        void disarm() { armed = false; }
    } latch{ this, &s_BridgeBringupFailed };

    if (!m_Instance || !m_PhysicalDevice || !m_Device) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] initializeCompositeD3D11 called "
                     "before Vulkan device was created (inst=%p phys=%p dev=%p)",
                     (void*)m_Instance, (void*)m_PhysicalDevice, (void*)m_Device);
        return false;
    }

    // §B B6.1 — DXGI factory + LUID-matched adapter ----------------------
    Microsoft::WRL::ComPtr<IDXGIFactory1> dxgiFactory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgiFactory));
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] CreateDXGIFactory1 rc=0x%08lx", hr);
        return false;
    }

    // Vulkan side LUID
    auto pfnGetPhysProps2 = (PFN_vkGetPhysicalDeviceProperties2)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceProperties2");
    if (!pfnGetPhysProps2) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] vkGetPhysicalDeviceProperties2 PFN missing");
        return false;
    }
    VkPhysicalDeviceIDProperties idProps = {};
    idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 props2 = {};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &idProps;
    pfnGetPhysProps2(m_PhysicalDevice, &props2);
    if (!idProps.deviceLUIDValid) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] VkPhysicalDevice deviceLUIDValid=0");
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; ; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> cand;
        // §REVIEW-1215 R067：原本只認 DXGI_ERROR_NOT_FOUND，其他失敗時 cand 是空的還去解參考；任何失敗都結束列舉，
        // 落到下面既有的「no DXGI adapter matches」失敗路徑
        const HRESULT hrEnum = dxgiFactory->EnumAdapters1(i, &cand);
        if (FAILED(hrEnum) || !cand) break;
        DXGI_ADAPTER_DESC1 d = {};
        if (FAILED(cand->GetDesc1(&d))) continue;
        if (memcmp(&d.AdapterLuid, idProps.deviceLUID, sizeof(d.AdapterLuid)) == 0) {
            adapter = cand;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-COMPOSITE] B6.1 LUID-matched adapter[%u] "
                        "'%ls' vendor=0x%04x", i, d.Description, d.VendorId);
            break;
        }
    }
    if (!adapter) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] no DXGI adapter matches Vulkan LUID");
        return false;
    }

    // §B B6.2 — D3D11CreateDevice ----------------------------------------
    // 精確對齊 D3D11VARenderer::setupSharedDevice 的 flags + feature levels：
    //   VIDEO_SUPPORT only（BGRA_SUPPORT 是 render device 才需要，decode device 不用）
    //   {11_1, 11_0} only（10.x fallback 在 AMD 780M 上會導致 HEVC GUID 查不到）
    const D3D_FEATURE_LEVEL fls[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
    };
    Microsoft::WRL::ComPtr<ID3D11Device>        baseDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> baseCtx;
    hr = D3D11CreateDevice(adapter.Get(),
                           D3D_DRIVER_TYPE_UNKNOWN,  // because we passed an adapter
                           nullptr,
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                           fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
                           &baseDevice, nullptr, &baseCtx);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] D3D11CreateDevice rc=0x%08lx", hr);
        return false;
    }

    // Multithread protect — FFmpeg lock/unlock pair plus our render thread
    // share this device context.
    Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(baseDevice.As(&mt))) mt->SetMultithreadProtected(TRUE);

    // QI dev5/ctx4 for bridge operations (fence sync, SHARED_NTHANDLE).
    // If QI fails (old Win10 build without D3D11.4), continue without fence sync
    // — createFenceSync() already handles fenceless gracefully (AMD 780M).
    Microsoft::WRL::ComPtr<ID3D11Device5>        dev5;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4;
    bool haveDev5 = SUCCEEDED(baseDevice.As(&dev5)) && SUCCEEDED(baseCtx.As(&ctx4));
    if (!haveDev5) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] QI ID3D11Device5/DeviceContext4 failed "
                    "— proceeding in fenceless mode");
    }

    // §B B6.2.5 — HEVC D3D11VA decoder pre-flight check ---------------------
    // 避免每次連線都走 test decode 才發現「No decoder device for codec found」
    // （AMD 780M 的 D3D11VA HEVC decoder config_count = 0 對所有 GUID）。
    // 若 HEVC Main8 GUID + NV12 的 config_count = 0 → 提前 fail，讓 cascade
    // 直接走 D3D11VARenderer / SW path，不用再建 AVHWDeviceContext 跑 test decode。
    {
        static const GUID kHevcMain = { // DXVA2_ModeHEVC_VLD_Main
            0xd1c20509, 0xae7b, 0x4e72, { 0xae, 0x3b, 0x49, 0xf8, 0x8d, 0x58, 0x99, 0x2f }
        };
        Microsoft::WRL::ComPtr<ID3D11VideoDevice> videoDevice;
        if (SUCCEEDED(baseDevice.As(&videoDevice))) {
            D3D11_VIDEO_DECODER_DESC desc = {};
            desc.Guid        = kHevcMain;
            desc.SampleWidth  = 1920;  // 參考解析度 — 足夠做 pre-flight
            desc.SampleHeight = 1080;
            desc.OutputFormat = DXGI_FORMAT_NV12;
            UINT cfgCount = 0;
            videoDevice->GetVideoDecoderConfigCount(&desc, &cfgCount);
            if (cfgCount == 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] B6.2.5 pre-flight: "
                    "HEVC Main D3D11VA config_count=0 (AMD driver 不支援或需 driver 更新) "
                    "— skipping composite, letting cascade fall to D3D11VARenderer");
                return false;  // FailLatch → s_BridgeBringupFailed = true → 不再重試
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-COMPOSITE] B6.2.5 pre-flight OK: "
                "HEVC Main config_count=%u at 1920×1080 NV12", cfgCount);
        }
    }

    // §B B6.3 — av_hwdevice_ctx_alloc(D3D11VA) ---------------------------
    AVBufferRef* hwRef = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hwRef) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] av_hwdevice_ctx_alloc failed");
        return false;
    }
    auto* deviceCtx = reinterpret_cast<AVHWDeviceContext*>(hwRef->data);
    auto* d3dCtx    = reinterpret_cast<AVD3D11VADeviceContext*>(deviceCtx->hwctx);
    // 傳 base device（ID3D11Device）給 FFmpeg，對齊 D3D11VARenderer 做法。
    // dev5（ID3D11Device5）只給 bridge 的 SHARED_NTHANDLE / fence 用，不傳 FFmpeg。
    baseDevice.CopyTo(&d3dCtx->device);
    baseCtx.CopyTo(&d3dCtx->device_context);
    // Lock callbacks reuse the existing s_VkFrucQueueLock — FFmpeg's
    // hwcontext_d3d11va.h expects void (*lock/unlock)(void*) and a
    // user-data pointer.  s_VkFrucQueueLock is recursive so re-entrant
    // calls (D3D11 then Vulkan submit etc.) are safe.
    d3dCtx->lock = [](void*) { s_VkFrucQueueLock.lock(); };
    d3dCtx->unlock = [](void*) { s_VkFrucQueueLock.unlock(); };
    d3dCtx->lock_ctx = nullptr;

    int rc = av_hwdevice_ctx_init(hwRef);
    if (rc < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC-COMPOSITE] av_hwdevice_ctx_init(D3D11VA) "
                     "rc=%d", rc);
        av_buffer_unref(&hwRef);
        return false;
    }

    // §B B6.4 — D3D11VkBridge initialize + fence sync --------------------
    auto bridge = std::make_unique<D3D11VkBridge>();
    // dev5 是 SHARED_NTHANDLE / fence 所需；若 QI 失敗，bridge init 也會失敗
    // 但 B4 fenceless 路徑已可接管（AMD 780M D3D12_FENCE 不支援情境）。
    if (!bridge->initialize(adapter.Get(), haveDev5 ? dev5.Get() : nullptr,
                            m_Instance, m_PhysicalDevice, m_Device,
                            m_pfnGetInstanceProcAddr,
                            D3D11VkBridge::resolveHandleModeFromEnv())) {
        av_buffer_unref(&hwRef);
        return false;
    }
    // §B B4 — fence sync optional. AMD 780M / 一些 driver 不支援
    // VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT → createFenceSync()
    // 回 false. 繼續 init; signalFromD3D11/waitOnD3D11 已有 null guard 是
    // no-op. B7 匯入 + 驗 round-trip 在無 fence 下仍可跑（implicit sync
    // via D3D11 shared texture + Vulkan image barrier）. B9 FRUC chain
    // 要先確認 fenceless 模式下 60s 無 device-lost 再補 explicit sync 方案.
    if (!bridge->createFenceSync()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] B4 fence sync unavailable (driver "
                    "不支援 D3D12_FENCE_BIT external semaphore) — continuing "
                    "in fenceless mode; B7 import round-trip still valid");
    }

    // Hand off ownership.  These raw pointers are released in
    // teardownCompositeD3D11 / dtor.
    m_BridgeHwDeviceCtx = hwRef;
    m_BridgeAdapter     = adapter.Detach();
    m_BridgeD3D11Device = dev5.Detach();
    m_BridgeD3D11Ctx4   = ctx4.Detach();
    m_Bridge            = std::move(bridge);
    m_BridgeInitDone    = true;

    latch.disarm();  // §B B10 — successful path, don't trigger fail latch
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-COMPOSITE] B6 initializeCompositeD3D11 OK — "
                "bridge ready, mode=%d", (int)m_Bridge->handleMode());
    return true;
#endif  // Q_OS_WIN32
}

// §B Phase B 重啟 — B7 minimal renderFrame for the composite path.  This
// stage's job is just to prove the bridge can export+import the decoder
// pool textures on AMD 780M without device-lost; once we see clean log
// lines for ~60 seconds, B9 adds vkCmdBlitImage + FRUC chain on top.
//
// AVFrame layout for AV_PIX_FMT_D3D11:
//   frame->data[0] = (ID3D11Texture2D*) decoder pool array texture
//   frame->data[1] = (intptr_t)         slice index within the array
//   frame->format  = AV_PIX_FMT_D3D11
//
// Per-frame work:
//   1. Read (texArray, slice) from AVFrame
//   2. bridge.exportTextureSlice → cached SHARED_NTHANDLE (B2)
//   3. bridge.importToVulkan or cache hit → VkImage + VkDeviceMemory (B3)
//   4. (B9 will wait fence N here, blit, signal N+1)
//   5. Log first ~3 frames so we have evidence of bridge progress
//
// Failure handling: any step that fails logs once and returns. Stream
// will look frozen (no present) but we'll see [VIPLE-VKFRUC-COMPOSITE]
// log lines indicating where it died, telling us which ablation mode
// to try next via VIPLE_VKFRUC_D3D11_HEVC_MODE.
void VkFrucRenderer::renderFrameD3D11Import(AVFrame* frame)
{
#ifndef Q_OS_WIN32
    (void)frame;
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[VIPLE-VKFRUC-COMPOSITE] renderFrameD3D11Import called off-Windows");
    return;
#else
    static std::atomic<uint64_t> s_FrameCount{0};
    uint64_t fnum = s_FrameCount.fetch_add(1, std::memory_order_relaxed);
    const bool logThisFrame = (fnum < 3) || (fnum % 60 == 0);  // 3 + per-second

    if (!frame || frame->format != AV_PIX_FMT_D3D11) {
        if (logThisFrame) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-COMPOSITE] frame#%llu unexpected format=%d "
                        "(expected AV_PIX_FMT_D3D11=%d)",
                        (unsigned long long)fnum,
                        frame ? frame->format : -1,
                        (int)AV_PIX_FMT_D3D11);
        }
        return;
    }
    if (!m_Bridge || !m_BridgeInitDone) {
        if (logThisFrame) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-COMPOSITE] frame#%llu bridge not ready",
                         (unsigned long long)fnum);
        }
        return;
    }

    auto* texArray = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    UINT  slice    = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
    if (!texArray) {
        if (logThisFrame) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-COMPOSITE] frame#%llu texArray=null",
                        (unsigned long long)fnum);
        }
        return;
    }

    // §B B7.1 — export shared handle (cached per array texture in B2).
    HANDLE   shared    = nullptr;
    uint32_t arraySize = 0;
    if (!m_Bridge->exportTextureSlice(texArray, slice, &shared, &arraySize)) {
        return;  // bridge already logged
    }

    // §B B7.2 — import to Vulkan (cached per array texture in m_BridgeImports).
    auto it = m_BridgeImports.find(texArray);
    if (it == m_BridgeImports.end()) {
        D3D11_TEXTURE2D_DESC desc = {};
        texArray->GetDesc(&desc);
        // NV12 is the only format ffmpeg's D3D11VA decoder emits for HEVC
        // (and h264/av1); P010 / Main10 HDR is gated separately.  Map to
        // the 2-plane 4:2:0 8-bit ycbcr Vulkan format.
        VkFormat vkFmt = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        D3D11VkBridge::ImportedImage imp;
        if (!m_Bridge->importToVulkan(shared, vkFmt, desc.Width, desc.Height,
                                      arraySize, &imp)) {
            return;
        }
        BridgeImport entry;
        entry.image     = imp.image;
        entry.memory    = imp.memory;
        entry.arraySize = arraySize;
        entry.sliceViews.resize(arraySize, VK_NULL_HANDLE);  // lazy per B9
        m_BridgeImports.emplace(texArray, std::move(entry));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] B7 first frame imported tex=%p "
                    "size=%ux%u arraySize=%u — bridge round-trip OK",
                    texArray, desc.Width, desc.Height, arraySize);
    }

    // §B B7.3 — fence sync demo.  In B9 the wait happens inside the
    // graphics submit and the signal happens after present; for B7 we
    // exercise both sides once per frame so the driver actually sees
    // the timeline progress (otherwise it never validates the
    // imported semaphore — silent passing tells us nothing).  We
    // increment by 2 per round to match B9's wait=N / signal=N+1 layout.
    if (m_BridgeD3D11Ctx4) {
        uint64_t signalVal = m_Bridge->nextValue();  // pretend "D3D11 done at signalVal"
        m_Bridge->signalFromD3D11(m_BridgeD3D11Ctx4, signalVal);
        // §B9 will: vkQueueSubmit(wait sem=signalVal, signal sem=signalVal+1)
        // §B9 then : ctx4->Wait(fence, signalVal+1)
        // We skip the Vulkan-side hop here so we don't queue a submit on the
        // imported image yet (defer the device-lost gate to B9).
        m_Bridge->nextValue();  // bump counter once to keep parity with B9
    }

    if (logThisFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-COMPOSITE] B7 frame#%llu tex=%p slice=%u "
                    "fenceVal=%llu — no present this stage",
                    (unsigned long long)fnum, texArray, slice,
                    (unsigned long long)m_Bridge->currentValue());
    }
#endif  // Q_OS_WIN32
}

void VkFrucRenderer::teardownCompositeD3D11()
{
#ifdef Q_OS_WIN32
    if (!m_BridgeInitDone && !m_Bridge && !m_BridgeHwDeviceCtx) {
        return;
    }

    // Bridge first — closes shared NT handles and the imported VkSemaphore
    // before we tear down the VkDevice via the main teardown() path.
    m_Bridge.reset();

    // Caller (renderFrame B7+) might have stashed imported VkImages /
    // VkDeviceMemory in m_BridgeImports.  Destroy them via direct PFN
    // lookup so we don't depend on the rest of the renderer state.
    if (!m_BridgeImports.empty() && m_Device != VK_NULL_HANDLE) {
        auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)
            m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr");
        if (pfnGetDeviceProcAddr) {
            auto pfnDestroyView = (PFN_vkDestroyImageView)
                pfnGetDeviceProcAddr(m_Device, "vkDestroyImageView");
            auto pfnDestroyImg  = (PFN_vkDestroyImage)
                pfnGetDeviceProcAddr(m_Device, "vkDestroyImage");
            auto pfnFreeMem     = (PFN_vkFreeMemory)
                pfnGetDeviceProcAddr(m_Device, "vkFreeMemory");
            for (auto& kv : m_BridgeImports) {
                if (pfnDestroyView) {
                    for (VkImageView v : kv.second.sliceViews) {
                        if (v) pfnDestroyView(m_Device, v, nullptr);
                    }
                }
                if (pfnDestroyImg && kv.second.image) {
                    pfnDestroyImg(m_Device, kv.second.image, nullptr);
                }
                if (pfnFreeMem && kv.second.memory) {
                    pfnFreeMem(m_Device, kv.second.memory, nullptr);
                }
            }
        }
        m_BridgeImports.clear();
    }

    if (m_BridgeHwDeviceCtx) {
        av_buffer_unref(&m_BridgeHwDeviceCtx);
        m_BridgeHwDeviceCtx = nullptr;
    }
    if (m_BridgeD3D11Ctx4)   { m_BridgeD3D11Ctx4->Release();   m_BridgeD3D11Ctx4   = nullptr; }
    if (m_BridgeD3D11Device) { m_BridgeD3D11Device->Release(); m_BridgeD3D11Device = nullptr; }
    if (m_BridgeAdapter)     { m_BridgeAdapter->Release();     m_BridgeAdapter     = nullptr; }
    m_BridgeInitDone = false;
#endif
}

// §K.linux ---------------------------------------------------------------
#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)

bool VkFrucRenderer::initializeCompositeVAAPI()
{
    if (m_VAAPIBridgeInitDone) return true;

    // 建立 VAAPI hw_device_ctx（FFmpeg 自動找 /dev/dri/renderD128 或第一個 VAAPI 裝置）。
    int err = av_hwdevice_ctx_create(&m_BridgeVAAPIDevCtx,
                                     AV_HWDEVICE_TYPE_VAAPI,
                                     nullptr, nullptr, 0);
    if (err < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VAAPI-VK] initializeCompositeVAAPI: "
                     "av_hwdevice_ctx_create(VAAPI) failed: %d", err);
        return false;
    }

    m_VAAPIBridge = std::make_unique<VAAPIVkBridge>();
    if (!m_VAAPIBridge->initialize(m_Instance, m_PhysicalDevice, m_Device,
                                   m_pfnGetInstanceProcAddr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VAAPI-VK] initializeCompositeVAAPI: bridge init failed");
        av_buffer_unref(&m_BridgeVAAPIDevCtx);
        m_VAAPIBridge.reset();
        return false;
    }

    m_VAAPIBridgeInitDone = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VAAPI-VK] initializeCompositeVAAPI OK");
    return true;
}

void VkFrucRenderer::teardownCompositeVAAPI()
{
    if (!m_VAAPIBridgeInitDone && !m_VAAPIBridge && !m_BridgeVAAPIDevCtx)
        return;

    // §K.3 — 清掉所有 slot 的 VAAPI import cache。
    // 呼叫前呼叫方（teardown）應已 vkQueueWaitIdle，確保 GPU 閒置。
    if (m_Device != VK_NULL_HANDLE) {
        auto pfnGDPA = (PFN_vkGetDeviceProcAddr)
            m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr");
        if (pfnGDPA) {
            auto pfnDestroyImage = (PFN_vkDestroyImage)pfnGDPA(m_Device, "vkDestroyImage");
            auto pfnFreeMemory   = (PFN_vkFreeMemory)  pfnGDPA(m_Device, "vkFreeMemory");
            for (auto& si : m_VAAPISlotImport) {
                if (pfnDestroyImage && si.image)  pfnDestroyImage(m_Device, si.image,  nullptr);
                if (pfnFreeMemory   && si.memory) pfnFreeMemory  (m_Device, si.memory, nullptr);
                si = {};
            }
        }
    }

    m_VAAPIBridge.reset();
    if (m_BridgeVAAPIDevCtx) {
        av_buffer_unref(&m_BridgeVAAPIDevCtx);
        m_BridgeVAAPIDevCtx = nullptr;
    }
    m_VAAPIBridgeInitDone = false;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VAAPI-VK] teardownCompositeVAAPI done");
}

void VkFrucRenderer::renderFrameVAAPIImport(AVFrame* frame)
{
    static std::atomic<uint64_t> s_VFrameCount{0};
    uint64_t fnum = s_VFrameCount.fetch_add(1, std::memory_order_relaxed);
    const bool log = (fnum < 5) || (fnum % 60 == 0);

    // §K.3 — autotier + latency throttle，mirror renderFrameSw。
    if (m_FrucMode && m_StreamFps.load(std::memory_order_relaxed) > 0) {
        runAutotierTransition();
    }
    if (computeLatencyThrottleDrop()) {
        if (m_SrvAssistActive) {
            prepareSrvAssistField(frame, 0, 0, 0, false);
        }
        return;
    }

    if (!frame || frame->format != AV_PIX_FMT_VAAPI) {
        if (log) SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-VAAPI-VK] frame#%llu unexpected fmt=%d",
                             (unsigned long long)fnum, frame ? frame->format : -1);
        return;
    }
    if (!m_VAAPIBridge || !m_VAAPIBridgeInitDone) {
        if (log) SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                              "[VIPLE-VAAPI-VK] frame#%llu bridge not ready",
                              (unsigned long long)fnum);
        return;
    }
    if (m_DeviceLost.load(std::memory_order_acquire)) return;

    // §REVIEW-1215 H5：補幀緩衝區是開場依協商尺寸一次配好的（createFrucComputeResources），這條路徑卻直接拿解碼幀的寬高
    // 去複製與跑 compute。主機中途送出較大的畫面時會寫超出緩衝區，所以比配置時大的幀一律不畫（軟體路徑本來就有檢查）。
    if (frame && m_FrucSrcWidth != 0 &&
        (frame->width > (int)m_FrucSrcWidth || frame->height > (int)m_FrucSrcHeight)) {
        static std::atomic<uint64_t> s_Oversize{0};
        const uint64_t on = s_Oversize.fetch_add(1, std::memory_order_relaxed);
        if (on < 3 || on % 600 == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SIZE] %s frame %dx%d larger than allocated %ux%u, dropped (#%llu)",
                        "vaapi", frame->width, frame->height, m_FrucSrcWidth, m_FrucSrcHeight,
                        (unsigned long long)(on + 1));
        }
        return;
    }

    const uint32_t W = (uint32_t)frame->width;
    const uint32_t H = (uint32_t)frame->height;

    // §K.3 — slot 輪換 + fence wait（GPU 完成前一輪同 slot 工作）。
    uint32_t slot = m_CurrentSlot;
    m_CurrentSlot = (m_CurrentSlot + 1) % kFrucFramesInFlight;

    {
        VkResult wf = m_RtPfn.WaitForFences(m_Device, 1, &m_SlotInFlightFence[slot], VK_TRUE, UINT64_MAX);
        if (wf != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VAAPI-VK] WaitForFences slot=%u rc=%d — device lost",
                         slot, (int)wf);
            m_DeviceLost.store(true, std::memory_order_release);
            return;
        }
        // §REVIEW-1104：fence 改在真正送出前才 reset——之前在函式開頭 reset，中途 acquire／建 view 失敗就 return，fence 永遠不會 signal，下一次輪到這個 slot 的 WaitForFences(UINT64_MAX) 會卡死（視窗縮放時 acquire 常回 OUT_OF_DATE）
    }

    // §UPSCALE-AUTO：VAAPI→Vulkan import 這條 present 路徑（CachyOS 預設）
    // 有自己的一組 render pass，和 recordFrucPartC_* 不同；量測要一起接上。
    pollUpscaleTimer(slot);
    {
        const int usSrcW = (int)W;
        const int usSrcH = (int)H;
        const int usDstW = (int)m_SwapchainExtent.width;
        const int usDstH = (int)m_SwapchainExtent.height;
        const bool upscaling = usSrcW > 0 && usSrcH > 0 && usDstW > 0 && usDstH > 0 &&
                               (usSrcW < usDstW || usSrcH < usDstH);
        m_UpscaleActive.store(upscaling, std::memory_order_relaxed);
        if (upscaling) {
            m_AutoUpscale.notifyGeometry(usSrcW, usSrcH, usDstW, usDstH);
        }
        const int tier = m_AutoUpscale.currentTier();
        m_UpscaleMode = !upscaling ? 0 :
            (tier == UpscaleAuto::TIER_CATMULL_ROM_CAS ? 2 :
             tier == UpscaleAuto::TIER_CATMULL_ROM ? 1 : 0);
        m_UpsTimerSlot = slot;
        m_UpsTimerIndex = 0;
        m_UpsTimerCount[slot] = 0;
        m_UpsTimerResetThisFrame = false;
        m_UpsTimerActiveSlot[slot] = false;
        m_UpsTimerTier[slot] = tier;
        if (upscaling && !m_LoggedAutoUpscaler) {
            m_LoggedAutoUpscaler = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] Vulkan FRUC present (VAAPI import): auto tier=%s",
                        UpscaleAuto::tierName(tier));
        }
    }

    // §K.3 — 釋放上一輪同 slot 的 VAAPI import（GPU 已完成 CopyImageToBuffer）。
    {
        VAAPISlotImport& prev = m_VAAPISlotImport[slot];
        if (prev.image != VK_NULL_HANDLE || prev.memory != VK_NULL_HANDLE) {
            auto pfnGDPA = (PFN_vkGetDeviceProcAddr)
                m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr");
            if (pfnGDPA) {
                auto pfnFreeMemory   = (PFN_vkFreeMemory)  pfnGDPA(m_Device, "vkFreeMemory");
                auto pfnDestroyImage = (PFN_vkDestroyImage)pfnGDPA(m_Device, "vkDestroyImage");
                if (pfnDestroyImage && prev.image)  pfnDestroyImage(m_Device, prev.image,  nullptr);
                if (pfnFreeMemory   && prev.memory) pfnFreeMemory  (m_Device, prev.memory, nullptr);
            }
            prev = {};
        }
    }

    // 從 AVFrame 取出 VADisplay + VASurfaceID，匯出 DMA-BUF。
    auto* hwFrameCtx = (AVHWFramesContext*)frame->hw_frames_ctx->data;
    auto* vaDevCtx   = (AVVAAPIDeviceContext*)hwFrameCtx->device_ctx->hwctx;
    VASurfaceID surfId = (VASurfaceID)(uintptr_t)frame->data[3];

    VADRMPRIMESurfaceDescriptor drmDesc = {};
    VAStatus st = vaExportSurfaceHandle(vaDevCtx->display, surfId,
                                        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                        VA_EXPORT_SURFACE_READ_ONLY |
                                        VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                        &drmDesc);
    if (st != VA_STATUS_SUCCESS) {
        if (log) SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                              "[VIPLE-VAAPI-VK] frame#%llu vaExportSurfaceHandle failed: %d",
                              (unsigned long long)fnum, st);
        return;
    }

    st = vaSyncSurface(vaDevCtx->display, surfId);
    if (st != VA_STATUS_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VAAPI-VK] frame#%llu vaSyncSurface failed: %d",
                     (unsigned long long)fnum, st);
        for (uint32_t i = 0; i < drmDesc.num_objects; i++) close(drmDesc.objects[i].fd);
        return;
    }

    // §REVIEW-1215 R067：不修——這裡假設 num_objects >= 1、所有 plane 都在 objects[0]，size 也截成 32-bit（下面只在前 3 幀印出來
    // 供人工核對，匯入時沒有檢查）。這段只在 Linux 編得到，是 CachyOS 預設的顯示路徑；加檢查等於改匯入失敗時的行為，
    // 這次沒有 Linux 建置與實機可驗，寫錯就是 Linux 沒畫面。要確認：在 Intel／AMD／NVIDIA 的 VAAPI 驅動上看 §K.3-DESC
    // 那幾行的 num_objects 與各 plane 的 object_index。
    int      dmaFd   = drmDesc.objects[0].fd;
    uint32_t dmaSize = (uint32_t)drmDesc.objects[0].size;
    uint64_t modifier = drmDesc.objects[0].drm_format_modifier;

    // §K.3-DESC — 完整 DRM 描述符 dump（前 3 幀）。客觀確認「所有 plane 都在
    // objects[0]」的單一 object 假設：若任一 plane 的 object_index != 0，import
    // 只匯入 objects[0] 的 fd → 該 plane 讀錯記憶體 → green line 依舊。同時印出
    // 真實 modifier 值（驗證 explicit DRM-modifier import 的 planeCount/layout）。
    if (fnum < 3) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VAAPI-VK] §K.3-DESC frame#%llu fourcc=0x%08x num_objects=%u num_layers=%u",
                    (unsigned long long)fnum, drmDesc.fourcc,
                    drmDesc.num_objects, drmDesc.num_layers);
        for (uint32_t o = 0; o < drmDesc.num_objects && o < 4; o++) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VAAPI-VK] §K.3-DESC   object[%u] fd=%d size=%u modifier=0x%llx",
                        o, drmDesc.objects[o].fd, (uint32_t)drmDesc.objects[o].size,
                        (unsigned long long)drmDesc.objects[o].drm_format_modifier);
        }
        for (uint32_t l = 0; l < drmDesc.num_layers && l < 4; l++) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VAAPI-VK] §K.3-DESC   layer[%u] drm_format=0x%08x num_planes=%u",
                        l, drmDesc.layers[l].drm_format, drmDesc.layers[l].num_planes);
            for (uint32_t p = 0; p < drmDesc.layers[l].num_planes && p < 4; p++) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VAAPI-VK] §K.3-DESC     plane[%u] object_index=%u offset=%u pitch=%u",
                            p, drmDesc.layers[l].object_index[p],
                            drmDesc.layers[l].offset[p], drmDesc.layers[l].pitch[p]);
            }
        }
    }

    // §K.3.fix — 從 DRM descriptor 抽出每個 plane 的 offset/pitch。
    // VA_EXPORT_SURFACE_COMPOSED_LAYERS → num_layers=1, layers[0].num_planes=2 (NV12 Y+UV)。
    // 之前忽略了這些資訊，直接用 VK_IMAGE_TILING_LINEAR 讓 RADV 自己推斷 plane
    // 佈局，結果 UV plane offset 可能與 VAAPI 實際 BO 佈局不一致 → green line。
    VAAPIVkBridge::PlaneLayout planes[2] = {};
    if (drmDesc.num_layers >= 1 && drmDesc.layers[0].num_planes >= 2) {
        planes[0].offset = drmDesc.layers[0].offset[0];
        planes[0].pitch  = drmDesc.layers[0].pitch[0];
        planes[1].offset = drmDesc.layers[0].offset[1];
        planes[1].pitch  = drmDesc.layers[0].pitch[1];
    } else {
        // 理論上 NV12 composed export 一定有 2 plane；fallback 用 packed 假設。
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VAAPI-VK] frame#%llu DRM desc layers=%u planes=%u — "
                    "using packed NV12 fallback",
                    (unsigned long long)fnum,
                    drmDesc.num_layers,
                    drmDesc.num_layers >= 1 ? drmDesc.layers[0].num_planes : 0);
        planes[0].offset = 0;
        planes[0].pitch  = W;
        planes[1].offset = W * H;
        planes[1].pitch  = W;
    }

    if (fnum < 3) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VAAPI-VK] §K.3 DMA-BUF %ux%u mod=0x%llx "
                    "Y={off=%u,pitch=%u} UV={off=%u,pitch=%u} packed_UV_off=%u",
                    W, H, (unsigned long long)modifier,
                    planes[0].offset, planes[0].pitch,
                    planes[1].offset, planes[1].pitch, W * H);
    }

    VAAPIVkBridge::ImportedFrame imp = {};
    bool ok = m_VAAPIBridge->importFrame(dmaFd, dmaSize, modifier, W, H, planes, &imp);

    // 關閉 VA export 的 fd（bridge 已 dup()）。
    for (uint32_t i = 0; i < drmDesc.num_objects; i++) close(drmDesc.objects[i].fd);

    if (!ok) {
        if (log) SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                              "[VIPLE-VAAPI-VK] frame#%llu importFrame failed",
                              (unsigned long long)fnum);
        return;
    }

    // 快取匯入的 VkImage/VkDeviceMemory，下一輪同 slot fence wait 後才釋放。
    m_VAAPISlotImport[slot] = { imp.image, imp.memory };

    if (log) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VAAPI-VK] frame#%llu import OK "
                    "image=%p mem=%p %ux%u modifier=0x%llx — K.3",
                    (unsigned long long)fnum,
                    (void*)imp.image, (void*)imp.memory, W, H,
                    (unsigned long long)modifier);
    }

    // §K.3 — 錄 command buffer。
    // v1.5.6 crash diag: print state before each Vk call so AMD RADV crash
    // site is pinned (log truncates at crash, last line = crash location).
    VkCommandBuffer cmd = m_SlotCmdBuf[slot];
    // §REVIEW-1104：下面 7 行 §K.3 診斷原本每幀都印（render thread 熱路徑），改成跟 log 一樣只印前 5 幀與每 60 幀
    if (log) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VAAPI-VK] §K.3 diag slot=%u cmd=%p NV12buf=%p RtPfnReset=%p",
                slot, (void*)cmd, (void*)m_SwFrucNv12Buf,
                (void*)(uintptr_t)m_RtPfn.ResetCommandBuffer);
    // §K.3-FIX (v1.5.252): m_SwFrucNv12Buf 可能在 renderer 重選 / teardown 競態下
    // 變回 VK_NULL_HANDLE —— AMD VAAPI-VK 路徑在串流 re-init（auto-prefer 改選
    // libplacebo）的瞬間，舊 VkFrucRenderer 的 NV12 staging buffer 已釋放，但仍
    // 有一幀走進 renderFrameVAAPIImport。原 guard 只檢查 cmd/pfn，漏了 buffer →
    // 下面 CmdCopyImageToBuffer(…, m_SwFrucNv12Buf=nil, …) 在 driver 內解參考空
    // handle → segfault（自 v1.5.6 §K.3 diag 起即在追的 AMD RADV crash）。補上
    // buffer null 守門：buffer 還沒（重新）配置好就跳過該幀，交給新 renderer 接手。
    if (!cmd || !m_RtPfn.ResetCommandBuffer || m_SwFrucNv12Buf == VK_NULL_HANDLE) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VAAPI-VK] §K.3 null cmd/pfn/NV12buf (buf=%p) — aborting frame",
                     (void*)m_SwFrucNv12Buf);
        return;
    }
    m_RtPfn.ResetCommandBuffer(cmd, 0);
    if (log) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VAAPI-VK] §K.3 diag after ResetCommandBuffer");
    VkCommandBufferBeginInfo cbbi = {};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    m_RtPfn.BeginCommandBuffer(cmd, &cbbi);
    if (log) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VAAPI-VK] §K.3 diag after BeginCommandBuffer");

    // a. 轉換 imported LINEAR NV12: UNDEFINED → GENERAL，同時 drain 上一幀
    //    m_SwFrucNv12Buf 的 COMPUTE_SHADER_READ（WAW barrier）。
    VkImageMemoryBarrier importBar = {};
    importBar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    importBar.srcAccessMask       = 0;
    importBar.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
    importBar.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
    importBar.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
    importBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    importBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    importBar.image               = imp.image;
    // §REVIEW-1104（覆核）：這張多平面影像建立時沒帶 DISJOINT，依 VUID-VkImageMemoryBarrier-image-01671 只能用 COLOR_BIT；
    // 審查建議的 PLANE_0|PLANE_1 只適用 disjoint 影像，維持原樣
    importBar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    importBar.subresourceRange.levelCount = 1;
    importBar.subresourceRange.layerCount = 1;

    VkBufferMemoryBarrier preCopyBar = {};
    preCopyBar.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    preCopyBar.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    preCopyBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    preCopyBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preCopyBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preCopyBar.buffer = m_SwFrucNv12Buf;
    preCopyBar.offset = 0;
    preCopyBar.size   = VK_WHOLE_SIZE;

    if (log) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VAAPI-VK] §K.3 diag before CmdPipelineBarrier preCopyBar.buf=%p importBar.img=%p",
                (void*)preCopyBar.buffer, (void*)importBar.image);
    m_RtPfn.CmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 1, &preCopyBar, 1, &importBar);
    if (log) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VAAPI-VK] §K.3 diag after CmdPipelineBarrier");

    // b. CopyImageToBuffer: LINEAR NV12 → m_SwFrucNv12Buf（Y @ offset 0，UV @ W×H）。
    VkBufferImageCopy copyRegs[2] = {};
    copyRegs[0].bufferOffset                    = 0;
    copyRegs[0].bufferRowLength                 = W;
    copyRegs[0].imageSubresource.aspectMask     = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copyRegs[0].imageSubresource.layerCount     = 1;
    copyRegs[0].imageExtent                     = { W, H, 1 };
    copyRegs[1].bufferOffset                    = (VkDeviceSize)W * H;
    copyRegs[1].bufferRowLength                 = W / 2;
    copyRegs[1].imageSubresource.aspectMask     = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copyRegs[1].imageSubresource.layerCount     = 1;
    copyRegs[1].imageExtent                     = { W / 2, H / 2, 1 };
    if (log) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VAAPI-VK] §K.3 diag before CmdCopyImageToBuffer");
    m_RtPfn.CmdCopyImageToBuffer(cmd, imp.image, VK_IMAGE_LAYOUT_GENERAL,
                                 m_SwFrucNv12Buf, 2, copyRegs);
    if (log) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VAAPI-VK] §K.3 diag after CmdCopyImageToBuffer");

    // c. Buffer barrier: TRANSFER_WRITE → COMPUTE_SHADER_READ。
    VkBufferMemoryBarrier bufBar = {};
    bufBar.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bufBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bufBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bufBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar.buffer = m_SwFrucNv12Buf;
    bufBar.offset = 0;
    bufBar.size   = VK_WHOLE_SIZE;
    m_RtPfn.CmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 0, nullptr, 1, &bufBar, 0, nullptr);

    // d. FRUC compute chain（NV12→RGB → ME → median → warp → RIFE/interp）。
    const bool frucPausedThisFrame = m_FRUCPaused.load();
    const int  effRatio = m_EffectiveRatio.load(std::memory_order_acquire);
    const bool frucActive = m_FrucMode && m_FrucReady && !frucPausedThisFrame;
    const bool dualPresentThisFrame =
        (effRatio >= 2 && m_DualMode && frucActive && !isFrucEffectivelyDisabled());

    if (m_SrvAssistActive) {
        prepareSrvAssistField(frame, W, H, slot, frucActive);
    }

    if (frucActive) {
        runFrucComputeChain(cmd, W, H, /*useNativeSrc*/true, slot);
        if (fnum < 3) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VAAPI-VK] K.3 frame#%llu FRUC chain dispatched %ux%u",
                        (unsigned long long)fnum, W, H);
        }
    }

    // §K.3 — 取得 swapchain image（dual: 兩張；single: 一張）。
    uint32_t imgIdxA = 0, imgIdxB = 0, imgIdx = 0;
    // §REVIEW-1213 H20：前一幀部分 acquire 失敗、已推 SDL_RENDER_DEVICE_RESET，重建前不再 acquire。
    if (swapchainUnusable()) {
        m_RtPfn.EndCommandBuffer(cmd);
        return;
    }
    if (dualPresentThisFrame) {
        VkResult vrA = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][0],
                                                    VK_NULL_HANDLE, &imgIdxA);
        if (vrA != VK_SUCCESS && vrA != VK_SUBOPTIMAL_KHR) {
            m_RtPfn.EndCommandBuffer(cmd);
            noteAcquireFailure("VAAPI dual imgA", vrA);
            return;
        }
        VkResult vrB = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][1],
                                                    VK_NULL_HANDLE, &imgIdxB);
        if (vrB != VK_SUCCESS && vrB != VK_SUBOPTIMAL_KHR) {
            m_RtPfn.EndCommandBuffer(cmd);
            if (log) SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                  "[VIPLE-VAAPI-VK] K.3 AcquireNextImage(B) failed %d", (int)vrB);
            abandonSwapchainAfterPartialAcquire("VAAPI dual imgB", (int)vrB);  // §REVIEW-1213 H20：imgA 已取得
            return;
        }
        imgIdx = imgIdxB;
    } else {
        VkResult vrA = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][0],
                                                    VK_NULL_HANDLE, &imgIdx);
        if (vrA != VK_SUCCESS && vrA != VK_SUBOPTIMAL_KHR) {
            m_RtPfn.EndCommandBuffer(cmd);
            noteAcquireFailure("VAAPI single", vrA);
            return;
        }
        imgIdxA = imgIdx;
    }

    // §K.3 — overlay + render pass(es)。
    drainOverlayStash();
    uploadPendingOverlay(cmd);

    VkClearValue clearVal = {};
    clearVal.color.float32[3] = 1.0f;

    auto pfnGDPA2 = (PFN_vkGetDeviceProcAddr)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr");
    auto pfnCmdPushConst = pfnGDPA2
        ? (PFN_vkCmdPushConstants)pfnGDPA2(m_Device, "vkCmdPushConstants")
        : nullptr;
    struct { int srcW, srcH, upscaleMode, _pad; } pcInterp = { (int)W, (int)H, m_UpscaleMode, 0 };

    // §VKFIX：補幀幀與真實幀用同一個放大決定（真實幀能讀 m_FrucCurrRgbBuf 才可 compute）。
    const bool fastCycleV = frucActive && m_InterpPipeline != VK_NULL_HANDLE
        && m_RealCurrRgbDescSet != VK_NULL_HANDLE && fastUpscaleUsable((int)W, (int)H);
    int pathInterpFastV = 0, pathInterpFragV = 0;
    // Interp 幀（imgIdxA）— dual + frucActive + pipeline 存在才 render。
    // §VK2：compute 在 render pass 外。
    // §REVIEW-1203 #40：這張也量，和真實幀加總成一個來源幀的放大成本（與 SW／partC 同一個定義）。
    if (dualPresentThisFrame && frucActive
        && m_InterpPipeline != VK_NULL_HANDLE && m_InterpDescSet != VK_NULL_HANDLE) {
        writeUpscaleTimestamp(cmd, true);
        const bool fastInterp = fastCycleV && dispatchFastUpscale(cmd, 0, (int)W, (int)H);
        if (fastInterp) pathInterpFastV++; else pathInterpFragV++;
        VkRenderPassBeginInfo rpbiA = {};
        rpbiA.sType             = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbiA.renderPass        = m_RenderPass;
        rpbiA.framebuffer       = m_Framebuffers[imgIdxA];
        rpbiA.renderArea.extent = m_SwapchainExtent;
        rpbiA.clearValueCount   = 1;
        rpbiA.pClearValues      = &clearVal;
        m_RtPfn.CmdBeginRenderPass(cmd, &rpbiA, VK_SUBPASS_CONTENTS_INLINE);
        if (fastInterp) {
            drawFastUpscaleBlit(cmd);
        } else {
            m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
            m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          m_InterpPipelineLayout, 0, 1, &m_InterpDescSet, 0, nullptr);
            if (pfnCmdPushConst) {
                pfnCmdPushConst(cmd, m_InterpPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                                0, sizeof(pcInterp), &pcInterp);
            }
            m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
        }
        writeUpscaleTimestamp(cmd, false);  // 只量放大，不含 overlay
        drawOverlayInRenderPass(cmd);
        m_RtPfn.CmdEndRenderPass(cmd);
    }

    // Real 幀（imgIdx / imgIdxB）— 若 frucActive 且 pipeline 存在，用 m_RealCurrRgbDescSet
    // 顯示 m_FrucCurrRgbBuf（NV12→RGB Stage 0 輸出）；否則 clear-only。
    VkRenderPassBeginInfo rpbi = {};
    rpbi.sType             = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass        = m_RenderPass;
    rpbi.framebuffer       = m_Framebuffers[imgIdx];
    rpbi.renderArea.extent = m_SwapchainExtent;
    rpbi.clearValueCount   = 1;
    rpbi.pClearValues      = &clearVal;
    // §REVIEW-1203 #41：補幀暫停（Ctrl+Alt+Shift+F）時 compute chain 不跑，m_FrucCurrRgbBuf
    // 不會更新，以前真實幀整片黑。這時只補做 Stage 0（NV12→RGB，來源同 chain 的 native
    // m_SwFrucNv12Buf），再用同一支 m_InterpPipeline＋m_RealCurrRgbDescSet 畫出來。
    // Stage 0 在放大量測範圍之外（與 SW 路徑一致）。
    bool pausedRealV = false;
    if (!frucActive && m_InterpPipeline != VK_NULL_HANDLE && m_RealCurrRgbDescSet != VK_NULL_HANDLE) {
        pausedRealV = recordNv12ToCurrRgbOnly(cmd, W, H, /*useNativeSrc*/true);
        if (pausedRealV) {
            VkBufferMemoryBarrier toFrag = {};
            toFrag.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            toFrag.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            toFrag.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            toFrag.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toFrag.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toFrag.buffer = m_FrucCurrRgbBuf;
            toFrag.offset = 0;
            toFrag.size = VK_WHOLE_SIZE;
            m_RtPfn.CmdPipelineBarrier(cmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0, 0, nullptr, 1, &toFrag, 0, nullptr);
        } else {
            static std::atomic<bool> s_pausedFailLogged{false};
            bool exp = false;
            if (s_pausedFailLogged.compare_exchange_strong(exp, true)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VAAPI-VK] paused/unready FRUC: NV12->RGB stage unavailable, real frame not drawn");
            }
        }
    }
    writeUpscaleTimestamp(cmd, true);
    // §VK2：dispatch 放在 timestamp 與 render pass 之間，BOTTOM_OF_PIPE 的 end
    // 會算進 compute。dual 時與上面補幀幀的那一對加總（§REVIEW-1203 #40）。
    const bool fastReal = fastCycleV && dispatchFastUpscale(cmd, 2, (int)W, (int)H);
    noteUpscalePaths(pathInterpFastV, pathInterpFragV, fastReal);
    m_RtPfn.CmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    if (fastReal) {
        drawFastUpscaleBlit(cmd);
    } else if ((frucActive || pausedRealV) && m_InterpPipeline != VK_NULL_HANDLE
        && m_RealCurrRgbDescSet != VK_NULL_HANDLE) {
        m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
        m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      m_InterpPipelineLayout, 0, 1, &m_RealCurrRgbDescSet, 0, nullptr);
        if (pfnCmdPushConst) {
            pfnCmdPushConst(cmd, m_InterpPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                            0, sizeof(pcInterp), &pcInterp);
        }
        m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
    }
    writeUpscaleTimestamp(cmd, false);  // 只量放大 draw，不含 overlay
    drawOverlayInRenderPass(cmd);
    m_RtPfn.CmdEndRenderPass(cmd);
    m_RtPfn.EndCommandBuffer(cmd);

    // §K.3 — QueueSubmit + QueuePresentKHR。
    // VAAPI path 無 FFmpeg Vulkan timeline，不需等 m_TimelineSem。
    if (dualPresentThisFrame) {
        VkSemaphore waitSems[2]   = { m_SlotAcquireSem[slot][0], m_SlotAcquireSem[slot][1] };
        VkSemaphore signalSems[2] = { m_SwapchainRenderDoneSem[imgIdxA],
                                      m_SwapchainRenderDoneSem[imgIdxB] };
        VkPipelineStageFlags waitMasks[2] = {
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        };
        VkSubmitInfo si = {};
        si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount   = 2;
        si.pWaitSemaphores      = waitSems;
        si.pWaitDstStageMask    = waitMasks;
        si.commandBufferCount   = 1;
        si.pCommandBuffers      = &cmd;
        si.signalSemaphoreCount = 2;
        si.pSignalSemaphores    = signalSems;
        VkResult vr;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
            vr = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
        }
        if (vr != VK_SUCCESS) {
            if (vr == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VAAPI-VK] K.3 dual QueueSubmit failed %d", (int)vr);
            return;
        }
        VkPresentInfoKHR piA = {};
        piA.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        piA.waitSemaphoreCount = 1;
        piA.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxA];
        piA.swapchainCount     = 1;
        piA.pSwapchains        = &m_Swapchain;
        piA.pImageIndices      = &imgIdxA;
        VkPresentInfoKHR piB = {};
        piB.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        piB.waitSemaphoreCount = 1;
        piB.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxB];
        piB.swapchainCount     = 1;
        piB.pSwapchains        = &m_Swapchain;
        piB.pImageIndices      = &imgIdxB;
        const bool vaapiExtrapOrder = (m_SrvAssistActive && m_SrvExtrap);
        if (vaapiExtrapOrder) {
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                VkResult vrB = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
                if (vrB != VK_SUCCESS && vrB != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VAAPI-VK] K.3 extrap present(real) returned %d", (int)vrB);
                }
            }
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                VkResult vrA2 = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
                if (vrA2 != VK_SUCCESS && vrA2 != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VAAPI-VK] K.3 extrap present(extrap) returned %d", (int)vrA2);
                }
                notePresentResult("VAAPI extrap present", vrA2);
            }
        } else {
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
            }
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                VkResult vrB = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
                if (vrB != VK_SUCCESS && vrB != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VAAPI-VK] K.3 dual present(real) returned %d", (int)vrB);
                }
                notePresentResult("VAAPI dual present", vrB);
            }
        }
    } else {
        VkSemaphore waitSems[1]   = { m_SlotAcquireSem[slot][0] };
        VkSemaphore signalSems[1] = { m_SwapchainRenderDoneSem[imgIdx] };
        VkPipelineStageFlags waitMasks[1] = { VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT };
        VkSubmitInfo si = {};
        si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount   = 1;
        si.pWaitSemaphores      = waitSems;
        si.pWaitDstStageMask    = waitMasks;
        si.commandBufferCount   = 1;
        si.pCommandBuffers      = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores    = signalSems;
        VkResult vr;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
            vr = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
        }
        if (vr != VK_SUCCESS) {
            if (vr == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VAAPI-VK] K.3 single QueueSubmit failed %d", (int)vr);
            return;
        }
        VkPresentInfoKHR pi = {};
        pi.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdx];
        pi.swapchainCount     = 1;
        pi.pSwapchains        = &m_Swapchain;
        pi.pImageIndices      = &imgIdx;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            VkResult vrP = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &pi);
            if (vrP != VK_SUCCESS && vrP != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VAAPI-VK] K.3 single present returned %d", (int)vrP);
            }
            notePresentResult("VAAPI single present", vrP);
        }
    }

    if (log) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VAAPI-VK] K.3 frame#%llu OK dual=%d fruc=%d %ux%u",
                    (unsigned long long)fnum, (int)dualPresentThisFrame, (int)frucActive, W, H);
    }
}

#endif  // HAVE_LIBVA && !Q_OS_WIN32
// §K.linux end -----------------------------------------------------------

// §J.3.e.2.i.3.e — descriptor pool sized for kFrucFramesInFlight
// COMBINED_IMAGE_SAMPLER bindings (one per ring slot).  We pre-allocate
// the descriptor sets at init and re-update each frame to reference the
// new AVVkFrame's image view.
bool VkFrucRenderer::createDescriptorPool()
{
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateDP = (PFN_vkCreateDescriptorPool)pfnGetDeviceProcAddr(
        m_Device, "vkCreateDescriptorPool");
    auto pfnAllocDS = (PFN_vkAllocateDescriptorSets)pfnGetDeviceProcAddr(
        m_Device, "vkAllocateDescriptorSets");
    if (!pfnCreateDP || !pfnAllocDS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.e descriptor PFN load failed");
        return false;
    }

    // §J.3.e.2.i.3.e (v1.3.304 AMD fix v2) — descriptor pool sizing for
    // ycbcr immutable sampler, *driver-queried* multiplier.
    //
    // History:
    //   v1.3.303: ×4 hard-coded over-provision (assumed plane-count + headroom)
    //             — failed on AMD Vega 10 again (Ryzen log 1777706526.log
    //             still hits vkAllocateDescriptorSets failed at line 43).
    //   v1.3.304: query the actual count via vkGetPhysicalDeviceImage-
    //             FormatProperties2 + VkSamplerYcbcrConversionImage-
    //             FormatProperties::combinedImageSamplerDescriptorCount.
    //
    // Spec rationale (Vulkan §14.2.1):
    //   "When using a VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER with a
    //    sampler that uses Y'CBCR conversion, the driver may consume
    //    `combinedImageSamplerDescriptorCount` pool descriptors for each
    //    descriptor in the set."
    //
    // NV reports 1 (so ×1 always worked).  AMD reports up to 6 on some
    // multi-plane pixel formats (driver-internal storage of plane views +
    // mip / sampler caches).  Querying gives the actual number; we pick
    // a conservative fallback of 8 if the query fails (max we've seen on
    // any driver report is 4–6).
    // Default: brute-force over-provision.  Try driver query first to get
    // the exact number, but fall back to a generous static value so we
    // never under-size on drivers where the PFN resolve doesn't surface.
    uint32_t ycbcrDescCount = 16;  // generous static fallback
    bool     queryHit       = false;
    auto pfnGetPDIFP2 = (PFN_vkGetPhysicalDeviceImageFormatProperties2)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceImageFormatProperties2");
    if (!pfnGetPDIFP2) {
        pfnGetPDIFP2 = (PFN_vkGetPhysicalDeviceImageFormatProperties2)
            m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceImageFormatProperties2KHR");
    }
    if (pfnGetPDIFP2 && m_PhysicalDevice != VK_NULL_HANDLE) {
        VkSamplerYcbcrConversionImageFormatProperties ycbcrProps = {
            VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES
        };
        VkImageFormatProperties2 ifp2 = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
        ifp2.pNext = &ycbcrProps;
        VkPhysicalDeviceImageFormatInfo2 ifInfo = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2
        };
        ifInfo.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;  // NV12
        ifInfo.type   = VK_IMAGE_TYPE_2D;
        ifInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        ifInfo.usage  = VK_IMAGE_USAGE_SAMPLED_BIT;
        VkResult vr = pfnGetPDIFP2(m_PhysicalDevice, &ifInfo, &ifp2);
        if (vr == VK_SUCCESS && ycbcrProps.combinedImageSamplerDescriptorCount > 0) {
            // Pick the larger of driver-reported and our fallback so a
            // driver that mis-reports a low value still gets enough pool.
            uint32_t reported = ycbcrProps.combinedImageSamplerDescriptorCount;
            ycbcrDescCount = (reported > ycbcrDescCount) ? reported : ycbcrDescCount;
            queryHit = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.3.e driver-reported ycbcr "
                        "combinedImageSamplerDescriptorCount=%u for NV12 — "
                        "using effective multiplier %u",
                        reported, ycbcrDescCount);
        }
    }
    if (!queryHit) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.3.e ycbcr property query "
                    "unavailable (pfn=%p) — using static multiplier %u",
                    (void*)pfnGetPDIFP2, ycbcrDescCount);
    }

    VkDescriptorPoolSize poolSize = {};
    poolSize.type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSize.descriptorCount = kFrucFramesInFlight * ycbcrDescCount;

    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets       = kFrucFramesInFlight;
    dpCi.poolSizeCount = 1;
    dpCi.pPoolSizes    = &poolSize;
    if (pfnCreateDP(m_Device, &dpCi, nullptr, &m_DescPool) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.e vkCreateDescriptorPool failed");
        return false;
    }

    VkDescriptorSetLayout layouts[kFrucFramesInFlight];
    for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
        layouts[i] = m_DescSetLayout;
    }
    VkDescriptorSetAllocateInfo dsai = {};
    dsai.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool     = m_DescPool;
    dsai.descriptorSetCount = kFrucFramesInFlight;
    dsai.pSetLayouts        = layouts;
    if (pfnAllocDS(m_Device, &dsai, m_SlotDescSet) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.e vkAllocateDescriptorSets failed");
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.e descriptor pool + %u sets ready",
                (unsigned)kFrucFramesInFlight);
    return true;
}

void VkFrucRenderer::destroyDescriptorPool()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyDP = (PFN_vkDestroyDescriptorPool)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyDescriptorPool");
    auto pfnDestroyView = (PFN_vkDestroyImageView)pfnGetDeviceProcAddr(
        m_Device, "vkDestroyImageView");

    // Free any pending image views (per-slot views from the last in-flight
    // frame).  Caller has already drained the queue via vkDeviceWaitIdle
    // (in teardown sequence) so these are safe to destroy.
    for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
        if (m_SlotPendingView[i] && pfnDestroyView) {
            pfnDestroyView(m_Device, m_SlotPendingView[i], nullptr);
            m_SlotPendingView[i] = VK_NULL_HANDLE;
        }
        m_SlotDescSet[i] = VK_NULL_HANDLE;  // freed implicitly with pool
    }
    if (m_DescPool && pfnDestroyDP) {
        pfnDestroyDP(m_Device, m_DescPool, nullptr);
        m_DescPool = VK_NULL_HANDLE;
    }
}

// §J.3.e.2.i.3.e — cache hot-path PFNs to avoid resolving via
// vkGetDeviceProcAddr on every renderFrame call (~120 fps in worst case).
bool VkFrucRenderer::loadRenderTimePfns()
{
    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    if (!pfnGetDeviceProcAddr) return false;

#define LOAD_RT(name)                                                          \
    m_RtPfn.name = (PFN_vk##name)pfnGetDeviceProcAddr(m_Device, "vk" #name);   \
    if (!m_RtPfn.name) {                                                       \
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,                             \
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.e PFN miss: vk" #name);     \
        return false;                                                          \
    }

    LOAD_RT(AcquireNextImageKHR);
    LOAD_RT(QueuePresentKHR);
    LOAD_RT(QueueSubmit);
    LOAD_RT(BeginCommandBuffer);
    LOAD_RT(EndCommandBuffer);
    LOAD_RT(ResetCommandBuffer);
    LOAD_RT(CmdPipelineBarrier);
    LOAD_RT(CmdBeginRenderPass);
    LOAD_RT(CmdEndRenderPass);
    LOAD_RT(CmdBindPipeline);
    LOAD_RT(CmdBindDescriptorSets);
    LOAD_RT(CmdDraw);
    LOAD_RT(WaitForFences);
    LOAD_RT(ResetFences);
    LOAD_RT(UpdateDescriptorSets);
    LOAD_RT(CreateImageView);
    LOAD_RT(DestroyImageView);
    LOAD_RT(CmdCopyBufferToImage);
    // §J.3.e.2.i.8 Phase 2.5 — image→buffer for native NV12 mirror.
    LOAD_RT(CmdCopyImageToBuffer);

#undef LOAD_RT
    return true;
}

// §J.3.e.2.i.3.e-SW — staging buffer + multi-plane NV12 VkImage for the
// software-decode upload path.  Allocates ONCE for the source resolution
// and reuses the image+buffer per-frame (Y/UV memcpy + cmdCopyBufferToImage).
bool VkFrucRenderer::createSwUploadResources(int width, int height)
{
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateBuffer = (PFN_vkCreateBuffer)getDevPa(m_Device, "vkCreateBuffer");
    auto pfnGetBufMemReq = (PFN_vkGetBufferMemoryRequirements)getDevPa(m_Device, "vkGetBufferMemoryRequirements");
    auto pfnAllocMem    = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnBindBufMem  = (PFN_vkBindBufferMemory)getDevPa(m_Device, "vkBindBufferMemory");
    auto pfnMapMem      = (PFN_vkMapMemory)getDevPa(m_Device, "vkMapMemory");
    auto pfnCreateImage = (PFN_vkCreateImage)getDevPa(m_Device, "vkCreateImage");
    auto pfnGetImgMemReq = (PFN_vkGetImageMemoryRequirements)getDevPa(m_Device, "vkGetImageMemoryRequirements");
    auto pfnBindImgMem  = (PFN_vkBindImageMemory)getDevPa(m_Device, "vkBindImageMemory");
    auto pfnGetMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateBuffer || !pfnGetBufMemReq || !pfnAllocMem || !pfnBindBufMem ||
        !pfnMapMem || !pfnCreateImage || !pfnGetImgMemReq || !pfnBindImgMem ||
        !pfnGetMemProps) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW PFN load failed");
        return false;
    }

    m_SwImageWidth  = width;
    m_SwImageHeight = height;
    // NV12: Y plane = w×h bytes, UV plane = (w×h)/2 bytes (interleaved at half
    // height).  Allocate kFrucFramesInFlight back-to-back per-slot regions so
    // the SW upload path (m_FrucMode=false) can pipeline CPU memcpy of frame N
    // with previous frame N-1's GPU vkCmdCopyBufferToImage.  At 4K (12 MB / slot)
    // this trims ~2-3ms of CPU memcpy off the per-frame critical path; the
    // memory cost (24 MB host-coherent total at 4K, 6 MB at 1080p) is trivial.
    m_SwStagingPerSlot = (size_t)width * height * 3 / 2;
    m_SwStagingSize    = m_SwStagingPerSlot * kFrucFramesInFlight;

    VkPhysicalDeviceMemoryProperties memProps;
    pfnGetMemProps(m_PhysicalDevice, &memProps);
    auto findMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags wanted) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & wanted) == wanted) {
                return (int)i;
            }
        }
        return -1;
    };

    // Staging buffer: host-visible coherent.  STORAGE_BUFFER usage added
    // (in addition to TRANSFER_SRC) so §J.3.e.2.i.4.1 NV12→RGB compute can
    // sample raw NV12 bytes via storage buffer descriptor with Y at offset
    // 0 and UV at offset W*H — avoids an extra image→buffer copy step.
    {
        VkBufferCreateInfo bci = {};
        bci.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size        = m_SwStagingSize;
        bci.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Device, &bci, nullptr, &m_SwStagingBuffer) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW vkCreateBuffer failed");
            return false;
        }
        VkMemoryRequirements mr;
        pfnGetBufMemReq(m_Device, m_SwStagingBuffer, &mr);
        int memTypeIdx = findMemType(mr.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (memTypeIdx < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW no host-visible+coherent memory type");
            return false;
        }
        VkMemoryAllocateInfo mai = {};
        mai.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize  = mr.size;
        mai.memoryTypeIndex = (uint32_t)memTypeIdx;
        if (pfnAllocMem(m_Device, &mai, nullptr, &m_SwStagingMem) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW vkAllocateMemory(staging) failed");
            return false;
        }
        if (pfnBindBufMem(m_Device, m_SwStagingBuffer, m_SwStagingMem, 0) != VK_SUCCESS ||
            pfnMapMem(m_Device, m_SwStagingMem, 0, VK_WHOLE_SIZE, 0, &m_SwStagingMapped) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW staging bind/map failed");
            return false;
        }
    }

    // §J.3.e.2.i.8 Phase 2.5 / §B1a 2026-05-06 — m_SwFrucNv12Buf creation
    // moved to createFrucComputeResources so HW path also gets the mirror
    // buffer (HW renderFrame copies AVVkFrame.img[0] → m_SwFrucNv12Buf for
    // FRUC compute consumption, mirroring SW path's m_SwUploadImage source).

    // Upload image: NV12 multi-plane, sampled + transfer-dst
    {
        VkImageCreateInfo ici = {};
        ici.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType     = VK_IMAGE_TYPE_2D;
        ici.format        = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        ici.extent.width  = (uint32_t)width;
        ici.extent.height = (uint32_t)height;
        ici.extent.depth  = 1;
        ici.mipLevels     = 1;
        ici.arrayLayers   = 1;
        ici.samples       = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling        = VK_IMAGE_TILING_OPTIMAL;
        // §J.3.e.2.i.8 Phase 2.5 — TRANSFER_SRC added so renderFrameSw's graphics
        // cmd buf can vkCmdCopyImageToBuffer this image (NV12) into m_SwFrucNv12Buf
        // for FRUC compute consumption when native VK decode is active.  Avoids
        // FRUC sampling FFmpeg's parallel m_SwStagingBuffer (source asymmetry).
        ici.usage         = VK_IMAGE_USAGE_TRANSFER_DST_BIT
                          | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                          | VK_IMAGE_USAGE_SAMPLED_BIT;
        // §J.3.e.2.i.8 Phase 1.4 — decode queue may also write to this image
        // (vkCmdCopyImage from DPB layer).  Use CONCURRENT sharing across
        // [graphics, decode] QFs to skip ownership transfer barriers.
        uint32_t swQfs[2] = { m_QueueFamily, m_DecodeQueueFamily };
        bool swConcurrent = (m_DecodeQueueFamily != UINT32_MAX) && (m_QueueFamily != m_DecodeQueueFamily);
        ici.sharingMode           = swConcurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        ici.queueFamilyIndexCount = swConcurrent ? 2u : 0u;
        ici.pQueueFamilyIndices   = swConcurrent ? swQfs : nullptr;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (pfnCreateImage(m_Device, &ici, nullptr, &m_SwUploadImage) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW vkCreateImage failed");
            return false;
        }
        VkMemoryRequirements mr;
        pfnGetImgMemReq(m_Device, m_SwUploadImage, &mr);
        int memTypeIdx = findMemType(mr.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memTypeIdx < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW no device-local memory type");
            return false;
        }
        VkMemoryAllocateInfo mai = {};
        mai.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize  = mr.size;
        mai.memoryTypeIndex = (uint32_t)memTypeIdx;
        if (pfnAllocMem(m_Device, &mai, nullptr, &m_SwUploadImageMem) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW vkAllocateMemory(image) failed");
            return false;
        }
        if (pfnBindImgMem(m_Device, m_SwUploadImage, m_SwUploadImageMem, 0) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW vkBindImageMemory failed");
            return false;
        }
    }

    // Image view with our YCbCr conversion baked in (matches descriptor
    // set layout's immutable sampler).  Built once, reused for all frames.
    {
        auto pfnCreateView = (PFN_vkCreateImageView)getDevPa(m_Device, "vkCreateImageView");
        VkSamplerYcbcrConversionInfo convInfo = {};
        convInfo.sType      = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
        convInfo.conversion = m_YcbcrConversion;

        VkImageViewCreateInfo vci = {};
        vci.sType      = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.pNext      = &convInfo;
        vci.image      = m_SwUploadImage;
        vci.viewType   = VK_IMAGE_VIEW_TYPE_2D;
        vci.format     = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        vci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount     = 1;
        vci.subresourceRange.layerCount     = 1;
        if (pfnCreateView(m_Device, &vci, nullptr, &m_SwUploadView) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW vkCreateImageView failed");
            return false;
        }
    }

    // Descriptor sets — both ring slots' descriptor sets point at the
    // same upload image view (we don't need per-slot views since the
    // image is single-buffered and reused).  Update once.
    {
        VkDescriptorImageInfo dii = {};
        dii.imageView   = m_SwUploadView;
        dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet wds[kFrucFramesInFlight] = {};
        for (uint32_t i = 0; i < kFrucFramesInFlight; i++) {
            wds[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds[i].dstSet          = m_SlotDescSet[i];
            wds[i].dstBinding      = 0;
            wds[i].descriptorCount = 1;
            wds[i].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wds[i].pImageInfo      = &dii;
        }
        m_RtPfn.UpdateDescriptorSets(m_Device, kFrucFramesInFlight, wds, 0, nullptr);
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.3.e-SW upload resources ready: "
                "%dx%d NV12, staging=%zu B, image=DEVICE_LOCAL",
                width, height, m_SwStagingSize);
    return true;
}

void VkFrucRenderer::destroySwUploadResources()
{
    if (m_Device == VK_NULL_HANDLE) return;
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyView   = (PFN_vkDestroyImageView)getDevPa(m_Device, "vkDestroyImageView");
    auto pfnDestroyImage  = (PFN_vkDestroyImage)getDevPa(m_Device, "vkDestroyImage");
    auto pfnDestroyBuffer = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
    auto pfnFreeMem       = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
    auto pfnUnmapMem      = (PFN_vkUnmapMemory)getDevPa(m_Device, "vkUnmapMemory");

    if (m_SwUploadView && pfnDestroyView) {
        pfnDestroyView(m_Device, m_SwUploadView, nullptr);
        m_SwUploadView = VK_NULL_HANDLE;
    }
    if (m_SwUploadImage && pfnDestroyImage) {
        pfnDestroyImage(m_Device, m_SwUploadImage, nullptr);
        m_SwUploadImage = VK_NULL_HANDLE;
    }
    if (m_SwUploadImageMem && pfnFreeMem) {
        pfnFreeMem(m_Device, m_SwUploadImageMem, nullptr);
        m_SwUploadImageMem = VK_NULL_HANDLE;
    }
    if (m_SwStagingMapped && pfnUnmapMem) {
        pfnUnmapMem(m_Device, m_SwStagingMem);
        m_SwStagingMapped = nullptr;
    }
    if (m_SwStagingBuffer && pfnDestroyBuffer) {
        pfnDestroyBuffer(m_Device, m_SwStagingBuffer, nullptr);
        m_SwStagingBuffer = VK_NULL_HANDLE;
    }
    // §B1a 2026-05-06 — m_SwFrucNv12Buf release moved to
    // destroyFrucComputeResources (FRUC-owned across SW + HW path).
    if (m_SwStagingMem && pfnFreeMem) {
        pfnFreeMem(m_Device, m_SwStagingMem, nullptr);
        m_SwStagingMem = VK_NULL_HANDLE;
    }
}

// =====================================================================
// §J.3.e.2.i.4 — FRUC compute pipeline integration
//
// Port of PlVkRenderer::initFrucGenericResources / runFrucGenericComputePass
// (plvk.cpp:3604-4180).  Builds 3 compute pipelines (motionest / mv_median /
// warp), allocates planar fp32 RGB buffers + MV buffers, runs the chain
// every frame after our SW upload.
//
// i.4 first ship — placeholder bufRGB pair (zeros), no NV12→RGB feed yet,
// no interp display.  Validates compute pipeline integration in our
// VkFrucRenderer.  Future expansions:
//   • i.4.1 — add NV12→RGB compute feed from m_SwUploadImage
//   • i.4.2 — display m_FrucInterpRgbBuf via dual-present (with §J.3.e.2.i.5)
//
// Shader sources (kFrucMotionEstShaderGlsl etc.) are defined in plvk.cpp;
// extern-declared here so we can compile them without copy/paste.
// =====================================================================

// Forward declarations — defined in plvk.cpp (external linkage; not
// `static`).  Use C++ linkage to match the definitions there.
extern const char* kFrucMotionEstShaderGlsl;
extern const char* kFrucMotionEstBackwardShaderGlsl;     // §J.3.e.2.i.17 v1.4.82
extern const char* kFrucMvUncertaintyFlagShaderGlsl;     // §J.3.e.2.i.19 v1.4.83
extern const char* kFrucMotionEstFine4x4ShaderGlsl;      // §J.3.e.2.i.19 v1.4.83
extern const char* kFrucRgbDownscaleHalfShaderGlsl;      // §J.3.e.2.i.23 v1.4.85
extern const char* kFrucMotionEstHalfResShaderGlsl;      // §J.3.e.2.i.23 v1.4.85
extern const char* kFrucMvMedianShaderGlsl;
extern const char* kFrucWarpShaderGlsl;

// §J.3.e.2.i.4.1 — NV12 → planar fp32 RGB compute shader.  Reuses the
// algorithm from PlVkRenderer's §J.3.e.2.c kNv12RgbShaderGlsl (BT.709
// limited-range YCbCr → linear sRGB), but with a SINGLE input storage
// buffer (m_SwStagingBuffer): binding 0 reads the whole staging buffer
// as uint array; we compute Y plane offsets directly (offset 0..W*H) and
// UV plane offsets (W*H..W*H*3/2).
//
// PlVkRenderer keeps that shader `static` — can't extern.  Inline copy
// here, simplified to single-buffer.
static const char* kVkFrucNv12RgbShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// Single buffer holding NV12: Y plane (W*H bytes) + UV plane (W*H/2 bytes,
// interleaved at half-resolution).  Read as uint32 array (4 bytes/elem).
layout(binding = 0) readonly  buffer NV12_in { uint  data[]; } nv12;
layout(binding = 1) writeonly buffer RGB_out { float data[]; } rgbOut;
layout(push_constant) uniform Params { int w; int h; int uvByteOffset; int _pad; } p;

void main() {
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= p.w || y >= p.h) return;

    // Y at byte offset (y * w + x), within [0, w*h)
    int yByteIdx = y * p.w + x;
    uint yWord   = nv12.data[yByteIdx >> 2];
    uint yByte   = (yWord >> ((yByteIdx & 3) * 8)) & 0xFFu;
    float Y_raw  = float(yByte) * (1.0 / 255.0);

    // UV plane starts at byte offset uvByteOffset (= w*h)
    int chromaX = x >> 1;
    int chromaY = y >> 1;
    int uvByteI = p.uvByteOffset + (chromaY * (p.w >> 1) + chromaX) * 2;
    uint uvWord0 = nv12.data[uvByteI >> 2];
    uint uvWord1 = nv12.data[(uvByteI + 1) >> 2];
    uint cbByte  = (uvWord0 >> ((uvByteI       & 3) * 8)) & 0xFFu;
    uint crByte  = (uvWord1 >> (((uvByteI + 1) & 3) * 8)) & 0xFFu;
    float Cb_raw = float(cbByte) * (1.0 / 255.0);
    float Cr_raw = float(crByte) * (1.0 / 255.0);

    // BT.709 limited-range YCbCr → linear sRGB
    float Y_n  = (Y_raw  - 16.0  / 255.0) * (255.0 / 219.0);
    float Cb_n = (Cb_raw - 128.0 / 255.0) * (255.0 / 224.0);
    float Cr_n = (Cr_raw - 128.0 / 255.0) * (255.0 / 224.0);
    float r = clamp(Y_n + 1.5748 * Cr_n,                       0.0, 1.0);
    float g = clamp(Y_n - 0.1873 * Cb_n - 0.4681 * Cr_n,       0.0, 1.0);
    float b = clamp(Y_n + 1.8556 * Cb_n,                       0.0, 1.0);

    int outIdx    = y * p.w + x;
    int planeSize = p.w * p.h;
    rgbOut.data[outIdx + 0 * planeSize] = r;
    rgbOut.data[outIdx + 1 * planeSize] = g;
    rgbOut.data[outIdx + 2 * planeSize] = b;
}
)GLSL";

// §B-NVOF Phase 5 2026-05-06 — SFIXED5 (Q10.5 fixed-point) → Q1 (×2 of integer
// pixel) format converter.  Reads m_NvOfFlowStaging (storage buffer copy of
// m_NvOfFlowImage VK_FORMAT_R16G16_S10_5_NV), 4 bytes/cell = packed int16
// pair (low=x, high=y) in S10.5 fixed point.  SFIXED5 V represents pixel
// V/32; Q1 = round(pixel * 2) = round(V/16).  Output written to existing
// m_FrucMvFilteredBuf so downstream warp shader consumes unchanged.
//
// §B-NVOF Phase 7D 2026-05-06 — dynamic scale (flowW/mvW × flowH/mvH).
// grid=4 → 2x2 average (4 reads); grid=2 → 4x4 (16 reads); grid=1 → 8x8
// (64 reads). Loop runs at variable bounds determined by push constants.
// §REVIEW-1215 R067：不修——這支 shader 的 `v.x * v.x + v.y * v.y` 與 `4 * mag2s[i]` 用 int 計算，S10.5 的分量接近 ±32768
// 時會溢位（單一分量要超過約 1000 像素的位移才會到）。只影響極端位移時的向量篩選，屬於補幀品質；改型別會改變
// 向量共識的結果，要有畫面比對才驗得了。
static const char* kVkFrucNvOfConvertShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// flowIn.data[idx] = packed int16x2 (low 16 bit = x, high 16 bit = y), each
// component is signed Q10.5 fixed-point flow vector.
layout(binding = 0, std430) readonly buffer FlowIn {
    int data[];
} flowIn;

// mvOut.data is pairs of int (Q1 x, Q1 y), matches m_FrucMvFilteredBuf.
layout(binding = 1, std430) writeonly buffer MvOut {
    int data[];
} mvOut;

layout(push_constant) uniform PC {
    uint flowW;
    uint flowH;
    uint mvW;
    uint mvH;
} p;

ivec2 readFlow(uint x, uint y) {
    if (x >= p.flowW || y >= p.flowH) return ivec2(0);
    int packed = flowIn.data[y * p.flowW + x];
    int rawX = (packed << 16) >> 16;
    int rawY = packed >> 16;
    return ivec2(rawX, rawY);
}

void main() {
    uint mvX = gl_GlobalInvocationID.x;
    uint mvY = gl_GlobalInvocationID.y;
    if (mvX >= p.mvW || mvY >= p.mvH) return;

    // §B-NVOF A'.2 2026-05-07 — consensus-max instead of plain average.
    //
    // Why: testufo + most game content has small fast-moving subjects (UFO,
    // mouse cursor, particle, projectile) on mostly-static background.  An
    // 8-px MV cell covers up to 64 source pixels = 16 NVOF flow cells (at
    // grid=2).  When the subject occupies only 1-3 of those 16 cells, plain
    // averaging dilutes its motion by 5-15× toward 0:
    //
    //   1 cell  with flow = 60 SFIXED5  (real UFO motion ~ 30 pixels)
    //   15 cells with flow = 0          (static stars)
    //   →  average = 60/16 = 3.75       (rounds to Q1=0 → cross-fade)
    //
    // The §B-DUMP-MV log on testufo confirmed this: 85% MV=0 + max only 5
    // LSB Q1 across full 240×135 grid even though UFO moves 30+ px/frame.
    //
    // Fix:
    //   1. Find max-magnitude flow cell (the strongest signal in the block)
    //   2. Apply noise floor: ignore if max² < 16 (= < 0.125 px).  NVOF gives
    //      random spikes of 4-8 LSB in low-contrast / repetitive textures
    //      (star fields, gradient skies); these are noise, not real motion.
    //   3. Consensus: count cells with mag² >= 0.25 * maxMag² (within half
    //      magnitude of max).  ≥2 in agreement = real motion → average them
    //      (smooths sub-pixel jitter); <2 = lone spike → use max as-is but
    //      we already passed noise floor so likely UFO partially in cell.
    //
    // Trade-off vs plain max: consensus check rejects isolated noise spikes
    // (lone cell with random 4-8 LSB on static background) but preserves
    // genuine motion (multiple cells in similar direction on subject).

    uint scaleX = p.flowW / p.mvW;
    uint scaleY = p.flowH / p.mvH;
    uint count  = scaleX * scaleY;
    uint fxBase = mvX * scaleX;
    uint fyBase = mvY * scaleY;

    // Read all flow cells + compute magnitudes.
    // Buffer with worst-case grid=1 (64 cells) static array bounded.
    const uint MAX_CELLS = 64u;
    ivec2 cells[MAX_CELLS];
    int   mag2s[MAX_CELLS];
    uint  n = 0u;
    int   maxMag2 = 0;
    ivec2 maxFlow = ivec2(0);
    for (uint dy = 0u; dy < scaleY; dy++) {
        for (uint dx = 0u; dx < scaleX; dx++) {
            ivec2 v = readFlow(fxBase + dx, fyBase + dy);
            int m2 = v.x * v.x + v.y * v.y;
            if (n < MAX_CELLS) {
                cells[n] = v;
                mag2s[n] = m2;
                n++;
            }
            if (m2 > maxMag2) {
                maxMag2 = m2;
                maxFlow = v;
            }
        }
    }

    // Noise floor: SFIXED5 has 1/32 px resolution. mag² < 16 = magnitude < 4
    // SFIXED5 = < 0.125 px.  Below this, treat as static (noise).
    const int NOISE_FLOOR_MAG2 = 16;
    if (maxMag2 < NOISE_FLOOR_MAG2) {
        uint idx0 = (mvY * p.mvW + mvX) * 2u;
        mvOut.data[idx0]      = 0;
        mvOut.data[idx0 + 1u] = 0;
        return;
    }

    // Consensus: gather cells with mag² >= maxMag² / 4 (within ±50% magnitude).
    // Multiply threshold instead of float division for integer safety.
    int threshScaled = maxMag2;  // compare 4 * mag² >= maxMag²
    ivec2 consensusSum = ivec2(0);
    int   consensusN   = 0;
    for (uint i = 0u; i < n; i++) {
        if (4 * mag2s[i] >= threshScaled) {
            consensusSum += cells[i];
            consensusN++;
        }
    }

    // ≥2 cells in consensus = real subject motion (average them for sub-pixel
    // smoothness).  Lone cell above noise floor = use max as-is (likely a
    // UFO/cursor partially overlapping a single MV cell — better to keep the
    // motion than zero it).
    ivec2 chosen = (consensusN >= 2)
                 ? (consensusSum / consensusN)
                 : maxFlow;

    // SFIXED5 (1/32 px) → Q1 (1/2 px).  Divide by 16, signed round-toward-0.
    // §B-NVOF Phase 7A reverted Q5 attempt: per-cell Q5 was noisier than Q1
    // averaging-then-quantising.  Now with consensus-max upstream, Q1 still
    // adequate (warp threshold = 1 px = 2 LSB Q1).  Q5 sample-direct path
    // remains a candidate if A'.2 still has dilution issues.
    ivec2 q1 = chosen / 16;

    uint outIdx = (mvY * p.mvW + mvX) * 2u;
    mvOut.data[outIdx]      = q1.x;
    mvOut.data[outIdx + 1u] = q1.y;
}
)GLSL";

// §J.3.e.X Path β.5 — bilinear up shader for flow tensors with magnitude
// scaling.  RIFE-v4-lite emits flow values in pixels at the model's spatial
// dim (e.g. 256×128); to use them at source dim (e.g. 1920×1080) the values
// themselves must be scaled by srcW/inferW (x channels) or srcH/inferH (y).
// Channel layout: ch 0 = flow_prev.x, ch 1 = flow_prev.y, ch 2 = flow_curr.x,
// ch 3 = flow_curr.y.  Even channels (0/2) get magScaleW; odd (1/3) magScaleH.
// Mask (1ch) doesn't use this shader; it uses the regular bilinear pipeline
// which has scale = 1.0 effectively.
static const char* kRifeFlowBilinearShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set=0, binding=0) readonly  buffer InBuf  { float in_buf[];  };
layout(set=0, binding=1) writeonly buffer OutBuf { float out_buf[]; };
layout(push_constant) uniform PC {
    int   inH;
    int   inW;
    int   outH;
    int   outW;
    int   channels;
    float scaleH;     // input H / output H (bilinear sample positioning)
    float scaleW;     // input W / output W
    float magScaleX;  // = output W / input W (flow x magnitude scaling)
    float magScaleY;  // = output H / input H (flow y magnitude scaling)
} pc;
void main() {
    int ow = int(gl_GlobalInvocationID.x);
    int oh = int(gl_GlobalInvocationID.y);
    int c  = int(gl_GlobalInvocationID.z);
    if (ow >= pc.outW || oh >= pc.outH || c >= pc.channels) return;

    float inh_f = (float(oh) + 0.5) * pc.scaleH - 0.5;
    float inw_f = (float(ow) + 0.5) * pc.scaleW - 0.5;
    int ih0 = int(floor(inh_f)); int iw0 = int(floor(inw_f));
    float fh = inh_f - float(ih0); float fw = inw_f - float(iw0);
    int ih1 = ih0 + 1; int iw1 = iw0 + 1;
    ih0 = clamp(ih0, 0, pc.inH - 1);
    ih1 = clamp(ih1, 0, pc.inH - 1);
    iw0 = clamp(iw0, 0, pc.inW - 1);
    iw1 = clamp(iw1, 0, pc.inW - 1);

    int planeBase = c * pc.inH * pc.inW;
    float v00 = in_buf[planeBase + ih0 * pc.inW + iw0];
    float v01 = in_buf[planeBase + ih0 * pc.inW + iw1];
    float v10 = in_buf[planeBase + ih1 * pc.inW + iw0];
    float v11 = in_buf[planeBase + ih1 * pc.inW + iw1];
    float v0  = v00 * (1.0 - fw) + v01 * fw;
    float v1  = v10 * (1.0 - fw) + v11 * fw;
    float v   = v0  * (1.0 - fh) + v1  * fh;

    // Magnitude scale: even ch = x flow → magScaleX, odd ch = y flow → magScaleY.
    if ((c & 1) == 0) v *= pc.magScaleX;
    else              v *= pc.magScaleY;

    out_buf[(c * pc.outH + oh) * pc.outW + ow] = v;
}
)GLSL";

// §J.3.e.X Path β.5.1 — native-res warp+blend shader, samples flow + mask
// at INFER DIM (no bilinear UP needed).  Saves 41 MB/frame allocation +
// write bandwidth + 2 dispatches vs β.5.0.
//
// Reads:
//   prev_1080p    (CHW fp32, 3 channels, source dim)
//   curr_1080p    (CHW fp32, 3 channels, source dim)
//   flow_inferDim (4 channels = prev_x, prev_y, curr_x, curr_y at infer dim)
//   mask_inferDim (1 channel at infer dim)
// Writes:
//   interp_out (CHW fp32, 3 channels, source dim)
//
// Per output pixel (x, y) at source dim:
//   1. Compute infer-dim coordinates (xi, yi) = (x * inferW/srcW, y * inferH/srcH)
//   2. Bilinear-sample flow at (xi, yi) → (dxP, dyP, dxC, dyC) at infer-dim units
//   3. Scale flow by magScale = srcDim/inferDim → motion vectors at source-dim
//   4. Bilinear-sample mask at (xi, yi) → m
//   5. prev_warped = sample prev at (x + dxP * magScale, y + dyP * magScale)
//   6. curr_warped = sample curr at (x + dxC * magScale, y + dyC * magScale)
//   7. out = prev_warped * m + curr_warped * (1 - m)
static const char* kRifeNativeWarpShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set=0, binding=0) readonly  buffer PrevBuf { float prev_buf[]; };
layout(set=0, binding=1) readonly  buffer CurrBuf { float curr_buf[]; };
layout(set=0, binding=2) readonly  buffer FlowBuf { float flow_buf[]; };  // 4ch CHW @ infer dim
layout(set=0, binding=3) readonly  buffer MaskBuf { float mask_buf[]; };  // 1ch HW @ infer dim
layout(set=0, binding=4) writeonly buffer OutBuf  { float out_buf[];  };
layout(push_constant) uniform PC {
    int   W;       // source width
    int   H;       // source height
    int   inferW;  // flow + mask width (infer dim)
    int   inferH;  // flow + mask height
    float magScaleX;  // = float(W) / float(inferW)  — flow magnitude scaling
    float magScaleY;  // = float(H) / float(inferH)
    int   _pad0;
    int   _pad1;
} pc;

// Bilinear sample helper for source-dim buffers (used by prev/curr)
float sampleSrcPrev(int channelBase, float x, float y) {
    int x0 = int(floor(x)); int y0 = int(floor(y));
    int x1 = x0 + 1; int y1 = y0 + 1;
    float fx = x - float(x0); float fy = y - float(y0);
    x0 = clamp(x0, 0, pc.W - 1); x1 = clamp(x1, 0, pc.W - 1);
    y0 = clamp(y0, 0, pc.H - 1); y1 = clamp(y1, 0, pc.H - 1);
    float v00 = prev_buf[channelBase + y0 * pc.W + x0];
    float v01 = prev_buf[channelBase + y0 * pc.W + x1];
    float v10 = prev_buf[channelBase + y1 * pc.W + x0];
    float v11 = prev_buf[channelBase + y1 * pc.W + x1];
    float v0 = v00 * (1.0 - fx) + v01 * fx;
    float v1 = v10 * (1.0 - fx) + v11 * fx;
    return v0 * (1.0 - fy) + v1 * fy;
}
float sampleSrcCurr(int channelBase, float x, float y) {
    int x0 = int(floor(x)); int y0 = int(floor(y));
    int x1 = x0 + 1; int y1 = y0 + 1;
    float fx = x - float(x0); float fy = y - float(y0);
    x0 = clamp(x0, 0, pc.W - 1); x1 = clamp(x1, 0, pc.W - 1);
    y0 = clamp(y0, 0, pc.H - 1); y1 = clamp(y1, 0, pc.H - 1);
    float v00 = curr_buf[channelBase + y0 * pc.W + x0];
    float v01 = curr_buf[channelBase + y0 * pc.W + x1];
    float v10 = curr_buf[channelBase + y1 * pc.W + x0];
    float v11 = curr_buf[channelBase + y1 * pc.W + x1];
    float v0 = v00 * (1.0 - fx) + v01 * fx;
    float v1 = v10 * (1.0 - fx) + v11 * fx;
    return v0 * (1.0 - fy) + v1 * fy;
}
// §J.3.e.X Path β.5.2 — Catmull-Rom bicubic upsampling for infer-dim
// flow + mask (256x128 -> 1080p, 7.5x ratio).  Bilinear was visibly
// blurring high-frequency content vs sharp real frame; bicubic 4x4
// kernel preserves edges much better.  ~16 buffer reads + 20 ALU ops
// per sample (vs bilinear 4 reads + 3 lerps), warp shader cost goes
// from ~0.4ms to ~0.8ms on RTX 3060 — still well within 60fps DUAL
// 16.7ms budget.  Catmull-Rom alpha=-0.5 (standard).
//
// sampleSrcPrev / sampleSrcCurr stay bilinear because those are source-
// dim sub-pixel samples (not upsampling), where bilinear's smoothness
// is correct (warp displacement isn't an edge-preserving operation).
//
// Mask is sigmoid output [0,1].  Catmull-Rom can overshoot at sharp
// transitions; clamp to [0,1] at end of sampleMask.

// Catmull-Rom weights for fractional offset fx in [0, 1).  Returns
// weights for samples at integer offsets {-1, 0, +1, +2} relative to
// floor(x).  alpha=-0.5 form:
//   d in [0,1]: 1.5*d^3 - 2.5*d^2 + 1
//   d in [1,2]: -0.5*d^3 + 2.5*d^2 - 4*d + 2
vec4 catmullRomWeights(float fx) {
    float d0 = 1.0 + fx;       // |sample(-1) - x| in [1, 2]
    float d1 = fx;             // |sample( 0) - x| in [0, 1]
    float d2 = 1.0 - fx;       // |sample(+1) - x| in [0, 1]
    float d3 = 2.0 - fx;       // |sample(+2) - x| in [1, 2]
    float w0 = -0.5 * d0*d0*d0 + 2.5 * d0*d0 - 4.0 * d0 + 2.0;
    float w1 =  1.5 * d1*d1*d1 - 2.5 * d1*d1 + 1.0;
    float w2 =  1.5 * d2*d2*d2 - 2.5 * d2*d2 + 1.0;
    float w3 = -0.5 * d3*d3*d3 + 2.5 * d3*d3 - 4.0 * d3 + 2.0;
    return vec4(w0, w1, w2, w3);
}

// Bicubic sample helper for infer-dim flow buffer (4 channels packed CHW)
float sampleFlowChan(int chanIdx, float x, float y) {
    int xi = int(floor(x));
    int yi = int(floor(y));
    float fx = x - float(xi);
    float fy = y - float(yi);
    vec4 wx = catmullRomWeights(fx);
    vec4 wy = catmullRomWeights(fy);
    int base = chanIdx * pc.inferH * pc.inferW;
    int cx0 = clamp(xi - 1, 0, pc.inferW - 1);
    int cx1 = clamp(xi    , 0, pc.inferW - 1);
    int cx2 = clamp(xi + 1, 0, pc.inferW - 1);
    int cx3 = clamp(xi + 2, 0, pc.inferW - 1);
    float row[4];
    for (int dy = 0; dy < 4; ++dy) {
        int yc = clamp(yi - 1 + dy, 0, pc.inferH - 1);
        int rowBase = base + yc * pc.inferW;
        float v0 = flow_buf[rowBase + cx0];
        float v1 = flow_buf[rowBase + cx1];
        float v2 = flow_buf[rowBase + cx2];
        float v3 = flow_buf[rowBase + cx3];
        row[dy] = v0 * wx.x + v1 * wx.y + v2 * wx.z + v3 * wx.w;
    }
    return row[0] * wy.x + row[1] * wy.y + row[2] * wy.z + row[3] * wy.w;
}
// Bicubic sample for infer-dim mask (1 channel HW); clamps to [0,1]
// because Catmull-Rom can overshoot at sigmoid sharp transitions.
float sampleMask(float x, float y) {
    int xi = int(floor(x));
    int yi = int(floor(y));
    float fx = x - float(xi);
    float fy = y - float(yi);
    vec4 wx = catmullRomWeights(fx);
    vec4 wy = catmullRomWeights(fy);
    int cx0 = clamp(xi - 1, 0, pc.inferW - 1);
    int cx1 = clamp(xi    , 0, pc.inferW - 1);
    int cx2 = clamp(xi + 1, 0, pc.inferW - 1);
    int cx3 = clamp(xi + 2, 0, pc.inferW - 1);
    float row[4];
    for (int dy = 0; dy < 4; ++dy) {
        int yc = clamp(yi - 1 + dy, 0, pc.inferH - 1);
        int rowBase = yc * pc.inferW;
        float v0 = mask_buf[rowBase + cx0];
        float v1 = mask_buf[rowBase + cx1];
        float v2 = mask_buf[rowBase + cx2];
        float v3 = mask_buf[rowBase + cx3];
        row[dy] = v0 * wx.x + v1 * wx.y + v2 * wx.z + v3 * wx.w;
    }
    float r = row[0] * wy.x + row[1] * wy.y + row[2] * wy.z + row[3] * wy.w;
    return clamp(r, 0.0, 1.0);
}

void main() {
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    int c = int(gl_GlobalInvocationID.z);
    if (x >= pc.W || y >= pc.H || c >= 3) return;

    // Map source pixel → infer-dim sample position (centered).
    // Use center-aligned convention: out pixel (x, y) center at (x+0.5, y+0.5)
    // in source domain, that maps to infer-dim center at scale ratio.
    float xi = (float(x) + 0.5) * float(pc.inferW) / float(pc.W) - 0.5;
    float yi = (float(y) + 0.5) * float(pc.inferH) / float(pc.H) - 0.5;

    // Sample flow + mask at infer dim, scale flow magnitude to source-dim units.
    float dxP = sampleFlowChan(0, xi, yi) * pc.magScaleX;
    float dyP = sampleFlowChan(1, xi, yi) * pc.magScaleY;
    float dxC = sampleFlowChan(2, xi, yi) * pc.magScaleX;
    float dyC = sampleFlowChan(3, xi, yi) * pc.magScaleY;
    float m   = sampleMask(xi, yi);

    int channelBase = c * pc.H * pc.W;
    float pSamp = sampleSrcPrev(channelBase, float(x) + dxP, float(y) + dyP);
    float cSamp = sampleSrcCurr(channelBase, float(x) + dxC, float(y) + dyC);

    out_buf[channelBase + y * pc.W + x] = pSamp * m + cSamp * (1.0 - m);
}
)GLSL";

// §FLAT-FRUC-SRV（2026-12-01）：Linux/Vulkan server 協力補幀 compute shader
// 1:1 移植自 shaders/d3d11_srvfruc_warp.hlsl（純 Vulkan 1.1 GLSL 450，無 NVIDIA 依賴）。
//   mode == 0（內插，t=0.5）：6 候選（vb, v00, v10, v01, v11, 0）依亮度差 exp(-err/sigma) 加權，
//     含靜止快路徑與一致運動合併快路徑。
//   mode == 1（外推，k=t）：out(p) = curr(p + t * vb)。
static const char* kVkFrucSrvWarpShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0, std430) readonly  buffer PrevRGB   { float data[]; } prevFrame;
layout(binding = 1, std430) readonly  buffer CurrRGB   { float data[]; } currFrame;
layout(binding = 2, std430) readonly  buffer SrvField  { float data[]; } srvField;
layout(binding = 3, std430) writeonly buffer InterpRGB { float data[]; } interpFrame;

layout(push_constant) uniform Params {
    uint  width;
    uint  height;
    uint  gridW;
    uint  gridH;
    float t;
    float sigma;
    vec2  gridCell;   // §REVIEW-1203 #4：每格在 FRUC 緩衝上的像素數，x、y 分開（offset 24，8 位元組對齊）
    uint  mode;
} pc;

float lum(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

vec2 cellVec(ivec2 c) {
    ivec2 cc = clamp(c, ivec2(0), ivec2(int(pc.gridW) - 1, int(pc.gridH) - 1));
    int idx = (cc.y * int(pc.gridW) + cc.x) * 2;
    return vec2(srvField.data[idx], srvField.data[idx + 1]);
}

vec3 fetchPrev(int x, int y) {
    int xx = clamp(x, 0, int(pc.width) - 1);
    int yy = clamp(y, 0, int(pc.height) - 1);
    int planeSize = int(pc.width) * int(pc.height);
    int idx = yy * int(pc.width) + xx;
    return vec3(prevFrame.data[idx],
                prevFrame.data[idx + planeSize],
                prevFrame.data[idx + 2 * planeSize]);
}

vec3 fetchCurr(int x, int y) {
    int xx = clamp(x, 0, int(pc.width) - 1);
    int yy = clamp(y, 0, int(pc.height) - 1);
    int planeSize = int(pc.width) * int(pc.height);
    int idx = yy * int(pc.width) + xx;
    return vec3(currFrame.data[idx],
                currFrame.data[idx + planeSize],
                currFrame.data[idx + 2 * planeSize]);
}

vec3 samplePrev(vec2 pos) {
    vec2 sp = pos - 0.5;
    int x0 = int(floor(sp.x));
    int y0 = int(floor(sp.y));
    vec2 f = sp - vec2(float(x0), float(y0));
    vec3 c00 = fetchPrev(x0,     y0);
    vec3 c10 = fetchPrev(x0 + 1, y0);
    vec3 c01 = fetchPrev(x0,     y0 + 1);
    vec3 c11 = fetchPrev(x0 + 1, y0 + 1);
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}

vec3 sampleCurr(vec2 pos) {
    vec2 sp = pos - 0.5;
    int x0 = int(floor(sp.x));
    int y0 = int(floor(sp.y));
    vec2 f = sp - vec2(float(x0), float(y0));
    vec3 c00 = fetchCurr(x0,     y0);
    vec3 c10 = fetchCurr(x0 + 1, y0);
    vec3 c01 = fetchCurr(x0,     y0 + 1);
    vec3 c11 = fetchCurr(x0 + 1, y0 + 1);
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}

void writeOut(uint x, uint y, vec3 col) {
    int planeSize = int(pc.width) * int(pc.height);
    int idx = int(y) * int(pc.width) + int(x);
    interpFrame.data[idx]                 = col.r;
    interpFrame.data[idx + planeSize]     = col.g;
    interpFrame.data[idx + 2 * planeSize] = col.b;
}

void evalCand(vec2 p, vec2 m, inout vec3 acc, inout float wsum) {
    vec3 a = samplePrev(p + pc.t * m);
    vec3 b = sampleCurr(p - (1.0 - pc.t) * m);
    float w = exp(-abs(lum(a) - lum(b)) / pc.sigma);
    acc += w * mix(a, b, pc.t);
    wsum += w;
}

void main() {
    uint x = gl_GlobalInvocationID.x;
    uint y = gl_GlobalInvocationID.y;
    if (x >= pc.width || y >= pc.height) return;

    vec2 p = vec2(float(x), float(y)) + 0.5;
    vec2 g = p / pc.gridCell - 0.5;
    ivec2 g0 = ivec2(floor(g));
    vec2 f = g - vec2(g0);

    vec2 v00 = cellVec(g0);
    vec2 v10 = cellVec(g0 + ivec2(1, 0));
    vec2 v01 = cellVec(g0 + ivec2(0, 1));
    vec2 v11 = cellVec(g0 + ivec2(1, 1));
    vec2 vb = mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);

    // §FLAT-FRUC-SRV-AUTO：信心不足時重複（2＝重複上一張、3＝重複這一張），不做位移。
    if (pc.mode == 2u) {
        writeOut(x, y, fetchPrev(int(x), int(y)));
        return;
    }
    if (pc.mode == 3u) {
        writeOut(x, y, fetchCurr(int(x), int(y)));
        return;
    }
    if (pc.mode == 1u) {
        writeOut(x, y, sampleCurr(p + pc.t * vb));
        return;
    }

    vec2 d01 = v00 - v10;
    vec2 d02 = v00 - v01;
    vec2 d03 = v00 - v11;
    float maxDiffSq = max(max(dot(d01, d01), dot(d02, d02)), dot(d03, d03));

    if (maxDiffSq == 0.0 && dot(v00, v00) == 0.0) {
        vec3 a = fetchPrev(int(x), int(y));
        vec3 b = fetchCurr(int(x), int(y));
        writeOut(x, y, mix(a, b, pc.t));
        return;
    }

    if (maxDiffSq < 0.25) {
        vec3 a1 = samplePrev(p + pc.t * vb);
        vec3 b1 = sampleCurr(p - (1.0 - pc.t) * vb);
        float w1 = 5.0 * exp(-abs(lum(a1) - lum(b1)) / pc.sigma);

        vec3 a0 = fetchPrev(int(x), int(y));
        vec3 b0 = fetchCurr(int(x), int(y));
        float w0 = exp(-abs(lum(a0) - lum(b0)) / pc.sigma);

        writeOut(x, y, (w1 * mix(a1, b1, pc.t) + w0 * mix(a0, b0, pc.t)) / max(w1 + w0, 1e-6));
        return;
    }

    vec3 acc = vec3(0.0);
    float wsum = 0.0;
    evalCand(p, vb,        acc, wsum);
    evalCand(p, v00,       acc, wsum);
    evalCand(p, v10,       acc, wsum);
    evalCand(p, v01,       acc, wsum);
    evalCand(p, v11,       acc, wsum);
    evalCand(p, vec2(0.0), acc, wsum);
    writeOut(x, y, acc / max(wsum, 1e-6));
}
)GLSL";

#include <ncnn/gpu.h>  // for ncnn::compile_spirv_module + ncnn::Option

bool VkFrucRenderer::createFrucComputeResources(int width, int height)
{
    if (m_FrucReady || m_FrucDisabled) return m_FrucReady;

    const uint32_t BLOCK_SIZE = 8;  // §B-quality (b) reverted — block 16 在純水平 motion 引入強烈 Y 軸抖動
    const uint32_t mvW = ((uint32_t)width  + BLOCK_SIZE - 1) / BLOCK_SIZE;
    const uint32_t mvH = ((uint32_t)height + BLOCK_SIZE - 1) / BLOCK_SIZE;
    m_FrucMvWidth  = mvW;
    m_FrucMvHeight = mvH;
    m_FrucSrcWidth  = (uint32_t)width;
    m_FrucSrcHeight = (uint32_t)height;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.4 init: enter (W=%d H=%d block=%u mv=%ux%u)",
                width, height, BLOCK_SIZE, mvW, mvH);

    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateShaderModule = (PFN_vkCreateShaderModule)getDevPa(m_Device, "vkCreateShaderModule");
    auto pfnCreateDsl          = (PFN_vkCreateDescriptorSetLayout)getDevPa(m_Device, "vkCreateDescriptorSetLayout");
    auto pfnCreatePipeLay      = (PFN_vkCreatePipelineLayout)getDevPa(m_Device, "vkCreatePipelineLayout");
    auto pfnCreateComputePipes = (PFN_vkCreateComputePipelines)getDevPa(m_Device, "vkCreateComputePipelines");
    auto pfnCreateBuffer       = (PFN_vkCreateBuffer)getDevPa(m_Device, "vkCreateBuffer");
    auto pfnGetBufMemReq       = (PFN_vkGetBufferMemoryRequirements)getDevPa(m_Device, "vkGetBufferMemoryRequirements");
    auto pfnAllocMem           = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnBindBufMem         = (PFN_vkBindBufferMemory)getDevPa(m_Device, "vkBindBufferMemory");
    auto pfnCreateDescPool     = (PFN_vkCreateDescriptorPool)getDevPa(m_Device, "vkCreateDescriptorPool");
    auto pfnAllocDescSets      = (PFN_vkAllocateDescriptorSets)getDevPa(m_Device, "vkAllocateDescriptorSets");
    auto pfnUpdateDescSets     = (PFN_vkUpdateDescriptorSets)getDevPa(m_Device, "vkUpdateDescriptorSets");
    auto pfnGetPdMemProps      = (PFN_vkGetPhysicalDeviceMemoryProperties)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateShaderModule || !pfnCreateDsl || !pfnCreatePipeLay || !pfnCreateComputePipes
        || !pfnCreateBuffer || !pfnGetBufMemReq || !pfnAllocMem || !pfnBindBufMem
        || !pfnCreateDescPool || !pfnAllocDescSets || !pfnUpdateDescSets || !pfnGetPdMemProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.4 PFN load failed");
        m_FrucDisabled = true;
        return false;
    }

    // §J.3.e.2.i.4 — ncnn::compile_spirv_module needs ncnn's Vulkan context
    // initialised.  PlVkRenderer does this via create_gpu_instance_external
    // (sharing libplacebo's VkDevice).  We don't have libplacebo here; use
    // the plain create_gpu_instance() which creates ncnn's own context.
    // Idempotent: returns 0 if already initialised.
    int ncnnInit = ncnn::create_gpu_instance();
    if (ncnnInit == 0) {
        // Successfully created or already created (idempotent).  Track
        // refcount so destroyFrucComputeResources knows to call destroy
        // when the last renderer instance tears down.
        m_NcnnInited = true;
        s_NcnnRefCount.fetch_add(1, std::memory_order_relaxed);
    } else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.4 ncnn::create_gpu_instance failed rc=%d "
                    "(may already be claimed; compile may still work)", ncnnInit);
    }

    auto buildPipeline = [&](const char* tag, const char* glsl, int numBindings,
                              uint32_t pcSize,
                              VkShaderModule& outMod, VkDescriptorSetLayout& outDsl,
                              VkPipelineLayout& outPL, VkPipeline& outPipe) -> bool {
        std::vector<uint32_t> spirv;
        ncnn::Option opt;
        if (ncnn::compile_spirv_module(glsl, opt, spirv) != 0 || spirv.empty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.4 %s: compile_spirv_module failed", tag);
            return false;
        }
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = spirv.size() * sizeof(uint32_t);
        smCi.pCode = spirv.data();
        if (pfnCreateShaderModule(m_Device, &smCi, nullptr, &outMod) != VK_SUCCESS) return false;
        std::vector<VkDescriptorSetLayoutBinding> dslB(numBindings);
        for (int i = 0; i < numBindings; i++) {
            dslB[i].binding = (uint32_t)i;
            dslB[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            dslB[i].descriptorCount = 1;
            dslB[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dslCi = {};
        dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslCi.bindingCount = (uint32_t)numBindings;
        dslCi.pBindings = dslB.data();
        if (pfnCreateDsl(m_Device, &dslCi, nullptr, &outDsl) != VK_SUCCESS) return false;
        VkPushConstantRange pcRange = {};
        pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        pcRange.size = pcSize;
        VkPipelineLayoutCreateInfo plCi = {};
        plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plCi.setLayoutCount = 1;
        plCi.pSetLayouts = &outDsl;
        plCi.pushConstantRangeCount = pcSize > 0 ? 1 : 0;
        plCi.pPushConstantRanges = pcSize > 0 ? &pcRange : nullptr;
        if (pfnCreatePipeLay(m_Device, &plCi, nullptr, &outPL) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpCi.stage.module = outMod;
        cpCi.stage.pName = "main";
        cpCi.layout = outPL;
        if (pfnCreateComputePipes(m_Device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &outPipe) != VK_SUCCESS) return false;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.4 %s: pipeline built (spv=%zu B, %d bind, pc=%u B)",
                    tag, spirv.size() * sizeof(uint32_t), numBindings, pcSize);
        return true;
    };

    // §J.3.e.2.i.4.1 — NV12 → RGB compute pipeline (2 bindings, 16-byte
    // push const = w/h/uvByteOffset/_pad).
    if (!buildPipeline("NV12->RGB", kVkFrucNv12RgbShaderGlsl, 2, 16,
                        m_FrucNv12RgbShaderMod, m_FrucNv12RgbDsl,
                        m_FrucNv12RgbPipeLay, m_FrucNv12RgbPipeline)) {
        m_FrucDisabled = true; return false;
    }

    // §J.3.e.2.i.23 (v1.4.85) Pyramid — ME bumped 4→5 bindings (binding 4 =
    // half-res MV), push const 24→28 byte (added uint hasHalfMvPredictor).
    if (!buildPipeline("ME", kFrucMotionEstShaderGlsl, 5, 28,
                        m_FrucMeShaderMod, m_FrucMeDsl, m_FrucMePipeLay, m_FrucMePipeline)) {
        m_FrucDisabled = true; return false;
    }
    if (!buildPipeline("Median", kFrucMvMedianShaderGlsl, 2, 16,
                        m_FrucMedianShaderMod, m_FrucMedianDsl, m_FrucMedianPipeLay, m_FrucMedianPipeline)) {
        m_FrucDisabled = true; return false;
    }
    // §J.3.e.2.i.17 (v1.4.82) — Backward ME pipeline (bidirectional Phase A).
    // 4 bindings: prevRGB, currRGB, fwdMV (predictor), outBwdMV. Push const
    // 24 byte (same struct as forward ME).
    if (!buildPipeline("MEBackward", kFrucMotionEstBackwardShaderGlsl, 4, 24,
                        m_FrucMeBackwardShaderMod, m_FrucMeBackwardDsl,
                        m_FrucMeBackwardPipeLay, m_FrucMeBackwardPipeline)) {
        m_FrucDisabled = true; return false;
    }
    // §J.3.e.2.i.23 (v1.4.85) Pyramid — RGB ½ downscale (2 bind, 16 byte pc).
    if (!buildPipeline("DownscaleHalf", kFrucRgbDownscaleHalfShaderGlsl, 2, 16,
                        m_FrucDownscaleHalfShaderMod, m_FrucDownscaleHalfDsl,
                        m_FrucDownscaleHalfPipeLay, m_FrucDownscaleHalfPipeline)) {
        m_FrucDisabled = true; return false;
    }
    // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid — ½/¼ ME 共用同 pipeline
    // (4 bind: prevRGB, currRGB, coarserMV, outMV; 28 byte pc with hasCoarserMvPredictor).
    if (!buildPipeline("MEHalf", kFrucMotionEstHalfResShaderGlsl, 4, 28,
                        m_FrucMeHalfShaderMod, m_FrucMeHalfDsl,
                        m_FrucMeHalfPipeLay, m_FrucMeHalfPipeline)) {
        m_FrucDisabled = true; return false;
    }
    // §J.3.e.2.i.19 (v1.4.83) Phase B — Uncertainty flag pre-pass (3 bind, 16 byte pc).
    if (!buildPipeline("Flag", kFrucMvUncertaintyFlagShaderGlsl, 3, 16,
                        m_FrucFlagShaderMod, m_FrucFlagDsl,
                        m_FrucFlagPipeLay, m_FrucFlagPipeline)) {
        m_FrucDisabled = true; return false;
    }
    // §J.3.e.2.i.19 (v1.4.83) Phase B — 4×4 fine ME (5 bind, 24 byte pc).
    if (!buildPipeline("Fine4x4", kFrucMotionEstFine4x4ShaderGlsl, 5, 24,
                        m_FrucFine4x4ShaderMod, m_FrucFine4x4Dsl,
                        m_FrucFine4x4PipeLay, m_FrucFine4x4Pipeline)) {
        m_FrucDisabled = true; return false;
    }
    // §J.3.e.2.i.19 (v1.4.83) Phase B — Warp bumped 6→8 bindings (binding 6 =
    // fineMV, binding 7 = flag buf). Push const 36→40 byte (added uint hasFineMv).
    // §β.11.b — Push const 40→44 byte (added float edgeMvThreshold).
    if (!buildPipeline("Warp", kFrucWarpShaderGlsl, 8, 44,
                        m_FrucWarpShaderMod, m_FrucWarpDsl, m_FrucWarpPipeLay, m_FrucWarpPipeline)) {
        m_FrucDisabled = true; return false;
    }
    // §B-NVOF Phase 5 — converter pipeline (only if NV OF wanted; cheap to
    // always build when env var enabled even if OF session creation fails
    // later).  4 push consts (uint flowW/H + uint mvW/H = 16 B), 2 storage
    // buffer bindings (flow staging input + mv filtered output).
    if (vkfrucWantNvOfFromUserOrEnv() && !m_SrvAssistRequested) {
        if (!buildPipeline("NvOFConvert", kVkFrucNvOfConvertShaderGlsl, 2, 16,
                           m_FrucNvOfConvertShaderMod, m_FrucNvOfConvertDsl,
                           m_FrucNvOfConvertPipeLay, m_FrucNvOfConvertPipeline)) {
            // Non-fatal: just disable OF chain consumption.  Caller falls back
            // to block-matching ME (m_FrucMePipeline already built above).
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] NvOFConvert pipeline build failed — "
                        "OF will still execute but result not consumed");
        }
    }

    // §FRUC-XPLAT 2026-06-19 — auto-enable native RIFE on non-NVIDIA GPUs.
    // ★ MUST run BEFORE the m_RifeNativeMode-gated bilinear/warp pipeline
    // builds below.  此偵測原本放在 createFrucComputeResources 的「尾端」
    // （bilinear build 之後），導致非-NVIDIA 且沒下 VIPLE_VKFRUC_NATIVE_RIFE
    // 時，bilinear pipeline 在此處被 skip（m_RifeNativeMode 當下仍=0）→
    // 之後 createRifeNativeResources 因「bilinear pipeline missing」失敗 →
    // 默默退回 block-match（AMD RADV offline9 2026-06-18 實證 auto-enable
    // 完全跑不到 RIFE）。把 vendor 偵測提前到這裡，下面的 gate 才看得到正確值。
    // 背景：native RIFE 預設關，只因 NVIDIA 特定 device-lost crash (RTX 3060 +
    // NV 596.144)。AMD/Intel 上 (a) 無 NVOF → RIFE 是唯一有感路徑，(b) 那個
    // NVIDIA crash 不適用，(c) 早期 RADV coopmat crash 已由 §β.12.fix 修掉
    // (tiled fallback)。必須 gate 在硬體 vendor，不能 gate 在 noNvof：NVIDIA +
    // VIPLE_VKFRUC_NV_OF=0 也會 noNvof=true，但在 NVIDIA 開 native RIFE 會撞
    // device-lost crash。
    if (!m_TestFrameOnly && !m_SrvAssistRequested && !m_RifeNativeMode && m_FrucMode
            && m_pfnGetInstanceProcAddr && m_PhysicalDevice != VK_NULL_HANDLE) {
        auto pfnGetProps = (PFN_vkGetPhysicalDeviceProperties)
            m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceProperties");
        if (pfnGetProps) {
            VkPhysicalDeviceProperties props{};
            pfnGetProps(m_PhysicalDevice, &props);
            const bool isNvidia = (props.vendorID == 0x10DE);
            if (!isNvidia) {
                m_RifeNativeMode = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-RIFE-β] §FRUC-XPLAT non-NVIDIA GPU "
                    "(vendorID=0x%04x '%s') → auto-enabling native RIFE (no NVOF here; "
                    "NVIDIA device-lost crash N/A; coopmat crash fixed via §β.12.fix "
                    "tiled fallback)", props.vendorID, props.deviceName);
            }
        }
    }

    // §J.3.e.X Path β.4 — bilinear scale pipeline (down: source RGB →
    // RIFE infer dim, up: RIFE output → m_FrucInterpRgbBuf).  Push consts
    // = 28 bytes (5 ints + 2 floats) rounded to 32 for alignment, 2
    // storage buffer bindings (in / out).  Shader text comes from
    // rife_native_vk.cpp's getInterpBilinearShaderGlsl().
    // §J.3.e.Y 5Y v1.4.63 — shader carries BLOB_T/R/W markers since
    // v1.4.60; must wrap through applyBlobMacros before glslang.  Caller
    // side (vkfruc) buffers are always fp32 (m_RifeDownPrev/Curr/Interp,
    // m_FrucInterpRgbBuf) so pass useFp16Blob=false unconditionally; the
    // fp32↔fp16 conversion lives inside the RIFE module's
    // runInferenceGpuFlow boundary, not here.
    if (m_RifeNativeMode) {
        const std::string bilinearSrc = viple::rife_native_vk::applyBlobMacros(
            viple::rife_native_vk::getInterpBilinearShaderGlsl(),
            /*useFp16Blob*/ false);
        if (!buildPipeline("RifeBilinear",
                           bilinearSrc.c_str(),
                           2, 32,
                           m_RifeBilinearShaderMod, m_RifeBilinearDsl,
                           m_RifeBilinearPipeLay, m_RifeBilinearPipeline)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β] bilinear pipeline build failed — "
                "RIFE init will fall back");
            // Don't disable FRUC overall.  m_RifeNativeMode will be
            // cleared in createRifeNativeResources when this pipeline
            // isn't ready.
        }

        // β.5: extra pipelines for flow extraction path.
        // Flow bilinear up shader: 2 bindings, push const = 36 bytes (5 int + 4 float)
        if (!buildPipeline("RifeFlowBilinear",
                           kRifeFlowBilinearShaderGlsl,
                           2, 36,
                           m_RifeFlowBilinearShaderMod, m_RifeFlowBilinearDsl,
                           m_RifeFlowBilinearPipeLay, m_RifeFlowBilinearPipeline)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β5] flow bilinear pipeline build failed — "
                "β.5 flow path will fall back to β.4 bilinear-up RGB");
        }
        // Native warp shader: 5 bindings, push const = 32 bytes
        // (W, H, inferW, inferH ints + magScaleX, magScaleY floats + 2 pad ints).
        if (!buildPipeline("RifeNativeWarp",
                           kRifeNativeWarpShaderGlsl,
                           5, 32,
                           m_RifeNativeWarpShaderMod, m_RifeNativeWarpDsl,
                           m_RifeNativeWarpPipeLay, m_RifeNativeWarpPipeline)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β5] native warp pipeline build failed — "
                "β.5 will fall back to β.4");
        }
    }

    // === Allocate buffers (DEVICE_LOCAL) ===
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(m_PhysicalDevice, &memProps);
    auto pickMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags want) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want)
                return (int)i;
        }
        return -1;
    };
    // §REVIEW-1215 R067：不修——async 鏈的 queue family 所有權 barrier 不對稱（m_SwFrucNv12Buf、m_FrucCurrRgbBuf 只轉移
    // 單向），而且對下面建成 CONCURRENT 的 interp buffer 用了明確的 family index（規格要求 IGNORED）。都是規格層面的違規，
    // 目前的驅動上沒有出過可見問題；修正要改每幀 compute／graphics 兩邊的 barrier，改錯會 device lost，
    // 要開 validation layer 在 NVIDIA、AMD、Intel 各跑一次才驗得了。
    // §J.3.e.2.i.10 Phase 2B step 4 (v1.4.55) — same CONCURRENT-sharing
    // gate as createRifeNativeResources::allocBuf: cross-queue buffers
    // span {graphics QF, compute QF} when async-compute infra is live.
    // m_FrucInterpRgbBuf / m_FrucInterpRgbBuf2 are written by compute-
    // queue warp dispatches and read by graphics-queue render-passes,
    // so they need CONCURRENT just like the RIFE down/flow/mask
    // buffers.  m_FrucPrevRgbBuf / m_FrucCurrRgbBuf / m_FrucMvBuf* stay
    // single-queue (graphics-only nv12rgb + ME + median chain).
    const bool sharingAcrossQfs2 = m_AsyncComputeAvailable
                                && m_QueueFamily != UINT32_MAX
                                && m_ComputeQueueFamily != UINT32_MAX
                                && m_QueueFamily != m_ComputeQueueFamily;
    const uint32_t crossQfs2[2] = { m_QueueFamily, m_ComputeQueueFamily };
    auto allocBuf = [&](VkDeviceSize size, VkBufferUsageFlags usage,
                         VkBuffer& outBuf, VkDeviceMemory& outMem,
                         bool crossQueue = false) -> bool {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = usage;
        if (crossQueue && sharingAcrossQfs2) {
            bci.sharingMode           = VK_SHARING_MODE_CONCURRENT;
            bci.queueFamilyIndexCount = 2;
            bci.pQueueFamilyIndices   = crossQfs2;
        } else {
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        if (pfnCreateBuffer(m_Device, &bci, nullptr, &outBuf) != VK_SUCCESS) return false;
        VkMemoryRequirements memReq = {};
        pfnGetBufMemReq(m_Device, outBuf, &memReq);
        int mti = pickMemType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mti < 0) return false;
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = memReq.size;
        mai.memoryTypeIndex = (uint32_t)mti;
        if (pfnAllocMem(m_Device, &mai, nullptr, &outMem) != VK_SUCCESS) return false;
        return pfnBindBufMem(m_Device, outBuf, outMem, 0) == VK_SUCCESS;
    };
    const VkDeviceSize sizeRGB  = (VkDeviceSize)width * height * 3 * sizeof(float);
    const VkDeviceSize sizeMV   = (VkDeviceSize)mvW * mvH * 2 * sizeof(int);
    // §B1a 2026-05-06 — NV12 mirror buffer (was created in
    // createSwUploadResources / m_SwStagingSize).  Same size formula —
    // width*height*1.5 (Y plane W*H + UV plane W*H/2) × kFrucFramesInFlight
    // for back-to-back per-slot regions.  HW path also needs this buffer:
    // renderFrame copies AVVkFrame.img[0] (NV12 multi-plane VkImage) to
    // this buffer via vkCmdCopyImageToBuffer for FRUC NV12→RGB compute
    // consumption.  SW path keeps populating it via cmdCopyImageToBuffer
    // from m_SwUploadImage, identical wire format.
    const VkDeviceSize sizeNV12 = (VkDeviceSize)width * height * 3 / 2
                                  * kFrucFramesInFlight;

    // §J.3.e.2.i.8 Phase 1.5c — TRANSFER_SRC_BIT added because runFrucComputeChain
    // ends with vkCmdCopyBuffer m_FrucCurrRgbBuf → m_FrucPrevRgbBuf for next-
    // frame ME ping-pong.  Validation VUID-vkCmdCopyBuffer-srcBuffer-00118 fires
    // without it (caught in v1.3.287 PARALLEL mode test with VK_LAYER_KHRONOS_validation).
    if (!allocBuf(sizeRGB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                         | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                  m_FrucPrevRgbBuf, m_FrucPrevRgbBufMem)
        || !allocBuf(sizeRGB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     m_FrucCurrRgbBuf, m_FrucCurrRgbBufMem)
        // §J.3.e.2.i.8 Phase 1.5c — TRANSFER_SRC on m_FrucMvBuf because the
        // median pass cmdCopyBuffer's it into m_FrucMvFilteredBuf.
        || !allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     m_FrucMvBuf, m_FrucMvBufMem)
        // §J.3.e.2.i.15 (v1.4.80) — TRANSFER_SRC added: post-frame copy 此
        // buffer 到 m_FrucPrevMvBuf 給下一幀 temporal coherence proxy 用.
        || !allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     m_FrucMvFilteredBuf, m_FrucMvFilteredMem)
        // §J.3.e.2.i.17 (v1.4.82) — Backward MV buffers (bidirectional Phase A).
        || !allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucMvBackwardBuf, m_FrucMvBackwardBufMem)
        || !allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucMvBackwardFilteredBuf, m_FrucMvBackwardFilteredMem)
        // §J.3.e.2.i.19 (v1.4.83) Phase B — uncertainty flag buf (1 uint per
        // 8×8 block) + fine MV buf (4× sizeMV at fine 4×4 resolution).
        || !allocBuf((VkDeviceSize)mvW * mvH * sizeof(uint32_t),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucRefineFlagBuf, m_FrucRefineFlagBufMem)
        || !allocBuf((VkDeviceSize)mvW * 2 * mvH * 2 * 2 * sizeof(int),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucMvFineBuf, m_FrucMvFineBufMem)
        // §J.3.e.2.i.23 (v1.4.85) Pyramid — ½ res RGB buffers (¼ size of full
        // res RGB each) + ½ res MV buffer (¼ size of full res MV).
        || !allocBuf((VkDeviceSize)(width / 2) * (height / 2) * 3 * sizeof(float),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucPrevRgbHalfBuf, m_FrucPrevRgbHalfBufMem)
        || !allocBuf((VkDeviceSize)(width / 2) * (height / 2) * 3 * sizeof(float),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucCurrRgbHalfBuf, m_FrucCurrRgbHalfBufMem)
        || !allocBuf((VkDeviceSize)(mvW / 2) * (mvH / 2) * 2 * sizeof(int),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucMvHalfBuf, m_FrucMvHalfBufMem)
        // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid — ¼ res RGB + MV (1/16 size).
        || !allocBuf((VkDeviceSize)(width / 4) * (height / 4) * 3 * sizeof(float),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucPrevRgbQuarterBuf, m_FrucPrevRgbQuarterBufMem)
        || !allocBuf((VkDeviceSize)(width / 4) * (height / 4) * 3 * sizeof(float),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucCurrRgbQuarterBuf, m_FrucCurrRgbQuarterBufMem)
        || !allocBuf((VkDeviceSize)(mvW / 4) * (mvH / 4) * 2 * sizeof(int),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucMvQuarterBuf, m_FrucMvQuarterBufMem)
        || !allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_FrucPrevMvBuf, m_FrucPrevMvMem)
        // §B-DUMP needs TRANSFER_SRC for vkCmdCopyBuffer interp → staging.
        // §J.3.e.X Path β.2 需要 TRANSFER_DST 因為 RifeNativeExecutor.
        // runInferenceGpu 內部 vkCmdCopyBuffer(out0_blob → m_FrucInterpRgbBuf)
        // 把 RIFE 推論結果搬進來；warp shader 寫的時候是 STORAGE，但 RIFE
        // 路徑改成 transfer write — 兩個 path 共用一個 buffer 都需要支援.
        // §J.3.e.2.i.10 Phase 2B step 4 (v1.4.55) — cross-queue: compute
        // queue writes (warp dispatch from RIFE chain) → graphics queue
        // reads (interp fragment-sample in render pass).
        || !allocBuf(sizeRGB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                            | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     m_FrucInterpRgbBuf, m_FrucInterpRgbMem, /*crossQueue=*/true)
        // §B2 2026-05-06 — TRIPLE 第二份 interp output buffer.
        // 在 createFrucComputeResources 永遠 alloc 一份（即使 dual mode 也
        // 浪費一塊 buffer），保持 VkDescriptorSet update 邏輯簡單；single-
        // present 模式已 short-circuit 不會 alloc 整個 FRUC chain.
        // (TRANSFER_SRC/DST 同上 reasons — 即使 β.1/β.2 不用 TRIPLE，
        // §B-DUMP 還是會 copy 它）.
        || !allocBuf(sizeRGB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                            | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     m_FrucInterpRgbBuf2, m_FrucInterpRgbBuf2Mem, /*crossQueue=*/true)
        // §B1a — NV12 mirror, TRANSFER_DST so HW path's cmdCopyImageToBuffer
        // can write into it; STORAGE_BUFFER so NV12→RGB compute reads as
        // raw bytes via Y@offset 0 / UV@offset W*H.  No TRANSFER_SRC since
        // we never copy this buffer onwards.
        || !allocBuf(sizeNV12, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     m_SwFrucNv12Buf, m_SwFrucNv12BufMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.4 init: buffer alloc failed");
        m_FrucDisabled = true;
        return false;
    }

    // === Descriptor pool: 7 sets × (2+2+4+2+4+4+2) = 20 storage-buffer descriptors ===
    // (§B-NVOF Phase 5 added NvOFConvert desc set: 2 bindings (flow staging + mv filtered),
    //  allocated lazily in createOpticalFlowSession after m_NvOfFlowStaging exists.)
    // (i.4.1 added NV12→RGB with 2 bindings → 1 more set, 2 more descriptors)
    // (Phase 2.5 added 2nd NV12→RGB descriptor set whose binding 0 points at
    //  m_SwFrucNv12Buf for native-decode source → +1 set, +2 descriptors)
    // (v1.3.278 reverted Phase 2.5h per-slot variant — single descset only.)
    // (§B2 2026-05-06 added 2nd warp desc set for TRIPLE → +1 set, +4 descriptors.)
    VkDescriptorPoolSize pSize = {};
    pSize.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    // §J.3.e.X Path β.4 — 3 extra desc sets for bilinear down/up pipeline
    // (DownPrev / DownCurr / UpInterp), each with 2 storage bindings → +6.
    // Bumped maxSets 7 → 10, descriptorCount 20 → 26.
    // §J.3.e.X Path β.5 — 3 more sets: UpFlow (2 bindings), UpMask (2 bindings),
    // NativeWarp (5 bindings).  +9 storage descriptors.  Bumped 10→13, 26→35.
    // §J.3.e.2.i.15 (v1.4.80) — warp 2 sets each bumped 4→5 bindings = +2 desc.
    // §J.3.e.2.i.17 (v1.4.82) — +2 sets (MeBackward 4 bind + MedianBackward 2
    // bind = 6 desc) + warp sets each bumped 5→6 bindings (+2 desc) = +8 desc.
    // §J.3.e.2.i.19 (v1.4.83) Phase B — +2 sets (Flag 3 bind + Fine4x4 5 bind
    // = 8 desc) + warp sets each bumped 6→8 bindings (+4 desc) = +12 desc.
    // §J.3.e.2.i.23 (v1.4.85) Pyramid — +3 sets (DownscaleHalfPrev 2 +
    // DownscaleHalfCurr 2 + MEHalf 3 = 7 desc) + ME 4→5 bindings (+1 desc) = +8.
    // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid — ½ ME bumped 3→4 bind (+1 desc
    // ×1 set) + 3 new sets (DownscaleHalfPrevQuarter 2 + DownscaleHalfCurrQuarter 2
    // + MEQuarter 4 = 8 desc) = +9 desc.  Total 65→74, sets 20→23.
    // §FLAT-FRUC-SRV（2026-12-01）：+2 sets (m_SrvWarpDescSet[0..1], 4 bind each) → 82 / 25。
    pSize.descriptorCount = 82;
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = 25;
    dpCi.poolSizeCount = 1;
    dpCi.pPoolSizes = &pSize;
    if (pfnCreateDescPool(m_Device, &dpCi, nullptr, &m_FrucDescPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.4 init: vkCreateDescriptorPool failed");
        m_FrucDisabled = true; return false;
    }

    auto allocAndUpdateSet = [&](VkDescriptorSetLayout dsl,
                                  std::vector<VkBuffer> bufs,
                                  VkDescriptorSet& outDs) -> bool {
        VkDescriptorSetAllocateInfo asi = {};
        asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        asi.descriptorPool = m_FrucDescPool;
        asi.descriptorSetCount = 1;
        asi.pSetLayouts = &dsl;
        if (pfnAllocDescSets(m_Device, &asi, &outDs) != VK_SUCCESS) return false;
        std::vector<VkDescriptorBufferInfo> bi(bufs.size());
        std::vector<VkWriteDescriptorSet> wr(bufs.size());
        for (size_t i = 0; i < bufs.size(); i++) {
            bi[i].buffer = bufs[i];
            bi[i].offset = 0;
            bi[i].range = VK_WHOLE_SIZE;
            wr[i] = {};
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstSet = outDs;
            wr[i].dstBinding = (uint32_t)i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wr[i].pBufferInfo = &bi[i];
        }
        pfnUpdateDescSets(m_Device, (uint32_t)wr.size(), wr.data(), 0, nullptr);
        return true;
    };

    // §J.3.e.2.i.4.1 NV12→RGB descriptor: binding 0 = staging buffer
    // (entire NV12), binding 1 = currRGB output buffer.
    //
    // §J.3.e.2.i.8 Phase 2.5 — second NV12→RGB descriptor set with the same DSL
    // but binding 0 pointing at m_SwFrucNv12Buf (gpu-only NV12 mirror filled by
    // graphics-queue image→buffer copy from m_SwUploadImage when native VK
    // decode is active).  runFrucComputeChain selects between the two via the
    // useNativeSrc parameter.
    if (!allocAndUpdateSet(m_FrucNv12RgbDsl,
                           { m_SwStagingBuffer, m_FrucCurrRgbBuf },
                           m_FrucNv12RgbDescSet)
        || !allocAndUpdateSet(m_FrucNv12RgbDsl,
                              { m_SwFrucNv12Buf, m_FrucCurrRgbBuf },
                              m_FrucNv12RgbDescSetNative)
        // §J.3.e.2.i.23 (v1.4.85) Pyramid — ME 加 binding 4 = m_FrucMvHalfBuf
        // (½ res MV from pyramid coarse pass).  hasHalfMvPredictor=1 啟用.
        || !allocAndUpdateSet(m_FrucMeDsl,
                              { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf, m_FrucPrevMvBuf, m_FrucMvBuf, m_FrucMvHalfBuf },
                              m_FrucMeDescSet)
        // §J.3.e.2.i.23 (v1.4.85) Pyramid — RGB ½ downscale prev: in=prevRgb, out=prevRgbHalf
        || !allocAndUpdateSet(m_FrucDownscaleHalfDsl,
                              { m_FrucPrevRgbBuf, m_FrucPrevRgbHalfBuf },
                              m_FrucDownscaleHalfPrevDescSet)
        // §J.3.e.2.i.23 (v1.4.85) Pyramid — RGB ½ downscale curr: in=currRgb, out=currRgbHalf
        || !allocAndUpdateSet(m_FrucDownscaleHalfDsl,
                              { m_FrucCurrRgbBuf, m_FrucCurrRgbHalfBuf },
                              m_FrucDownscaleHalfCurrDescSet)
        // §J.3.e.2.i.23 (v1.4.85) Pyramid — ½ res ME desc set (4 bind incl. ¼ MV)
        || !allocAndUpdateSet(m_FrucMeHalfDsl,
                              { m_FrucPrevRgbHalfBuf, m_FrucCurrRgbHalfBuf, m_FrucMvQuarterBuf, m_FrucMvHalfBuf },
                              m_FrucMeHalfDescSet)
        // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid — downscale ½→¼ prev
        || !allocAndUpdateSet(m_FrucDownscaleHalfDsl,
                              { m_FrucPrevRgbHalfBuf, m_FrucPrevRgbQuarterBuf },
                              m_FrucDownscaleHalfPrevQuarterDescSet)
        // §J.3.e.2.i.24 — downscale ½→¼ curr
        || !allocAndUpdateSet(m_FrucDownscaleHalfDsl,
                              { m_FrucCurrRgbHalfBuf, m_FrucCurrRgbQuarterBuf },
                              m_FrucDownscaleHalfCurrQuarterDescSet)
        // §J.3.e.2.i.24 — ¼ res ME (reuse ½ ME pipeline, stub binding 2 ¼ MV)
        // hasCoarserMvPredictor=0 so binding 2 not read; bind quarter MV self as stub.
        || !allocAndUpdateSet(m_FrucMeHalfDsl,
                              { m_FrucPrevRgbQuarterBuf, m_FrucCurrRgbQuarterBuf, m_FrucMvQuarterBuf, m_FrucMvQuarterBuf },
                              m_FrucMeQuarterDescSet)
        || !allocAndUpdateSet(m_FrucMedianDsl,
                              { m_FrucMvBuf, m_FrucMvFilteredBuf },
                              m_FrucMedianDescSet)
        // §J.3.e.2.i.17 (v1.4.82) — Backward ME desc set. binding 0/1 = RGB,
        // 2 = fwd MV (m_FrucMvBuf, raw forward) as predictor, 3 = output bwd MV.
        || !allocAndUpdateSet(m_FrucMeBackwardDsl,
                              { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf, m_FrucMvBuf, m_FrucMvBackwardBuf },
                              m_FrucMeBackwardDescSet)
        // §J.3.e.2.i.17 (v1.4.82) — Backward median desc set: reuses median
        // pipeline + DSL, just different I/O buffers.
        || !allocAndUpdateSet(m_FrucMedianDsl,
                              { m_FrucMvBackwardBuf, m_FrucMvBackwardFilteredBuf },
                              m_FrucMedianBackwardDescSet)
        // §J.3.e.2.i.19 (v1.4.83) Phase B — Flag pre-pass desc set:
        //   0 = fwdMV (filtered), 1 = bwdMV (filtered), 2 = flag buf out
        || !allocAndUpdateSet(m_FrucFlagDsl,
                              { m_FrucMvFilteredBuf, m_FrucMvBackwardFilteredBuf, m_FrucRefineFlagBuf },
                              m_FrucFlagDescSet)
        // §J.3.e.2.i.19 (v1.4.83) Phase B — Fine 4×4 ME desc set:
        //   0 = prevRGB, 1 = currRGB, 2 = fwdMV (filtered, parent),
        //   3 = flag buf, 4 = fine MV out
        || !allocAndUpdateSet(m_FrucFine4x4Dsl,
                              { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf, m_FrucMvFilteredBuf,
                                m_FrucRefineFlagBuf, m_FrucMvFineBuf },
                              m_FrucFine4x4DescSet)
        // §J.3.e.2.i.19 (v1.4.83) Phase B — Warp now has 8 bindings:
        //   4 = prevMv (temporal), 5 = bwdMv (occlusion),
        //   6 = fineMv (4×4 refined), 7 = refineFlag (parent gate)
        || !allocAndUpdateSet(m_FrucWarpDsl,
                              { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf, m_FrucMvFilteredBuf,
                                m_FrucInterpRgbBuf, m_FrucPrevMvBuf, m_FrucMvBackwardFilteredBuf,
                                m_FrucMvFineBuf, m_FrucRefineFlagBuf },
                              m_FrucWarpDescSet)
        || !allocAndUpdateSet(m_FrucWarpDsl,
                              { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf, m_FrucMvFilteredBuf,
                                m_FrucInterpRgbBuf2, m_FrucPrevMvBuf, m_FrucMvBackwardFilteredBuf,
                                m_FrucMvFineBuf, m_FrucRefineFlagBuf },
                              m_FrucWarpDescSet2)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.4 init: descriptor set alloc/update failed");
        m_FrucDisabled = true; return false;
    }

    // §J.3.e.2.i.6 GPU timestamp query pool + timestampPeriod cache.
    // Optional — failure here doesn't block FRUC compute, just disables timing.
    {
        auto pfnCreateQueryPool = (PFN_vkCreateQueryPool)getDevPa(m_Device, "vkCreateQueryPool");
        auto pfnGetPhysProps    = (PFN_vkGetPhysicalDeviceProperties)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetPhysicalDeviceProperties");
        if (pfnCreateQueryPool && pfnGetPhysProps) {
            VkPhysicalDeviceProperties props = {};
            pfnGetPhysProps(m_PhysicalDevice, &props);
            m_FrucTimerNsPerTick = (double)props.limits.timestampPeriod;
            VkQueryPoolCreateInfo qpCi = {};
            qpCi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qpCi.queryType  = VK_QUERY_TYPE_TIMESTAMP;
            // §J.3.g v2: 6 timestamps × kFrucFramesInFlight slots so we can
            // attribute per-stage GPU time (NV12RGB / ME / Median / Warp /
            // Copy).  Was 2 (chain start + end only).
            qpCi.queryCount = 6 * kFrucFramesInFlight;
            if (pfnCreateQueryPool(m_Device, &qpCi, nullptr, &m_FrucTimerPool) != VK_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.6 timestamp pool create failed (non-fatal)");
                m_FrucTimerPool = VK_NULL_HANDLE;
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.6 timestamp pool ready "
                            "(period=%.2f ns/tick, %u queries)",
                            m_FrucTimerNsPerTick, qpCi.queryCount);
            }
            // §J.3.e.2.i.10 Phase 2B (v1.4.59) — second pool just for the
            // 3-cmd-buf split path: 6 timestamps × kFrucFramesInFlight slots
            // (preCmd start/end, cmpCmd start/end, postCmd start/end).
            // Non-fatal — failure here just disables phase 2B profiling.
            VkQueryPoolCreateInfo qpCi2B = qpCi;
            qpCi2B.queryCount = 6 * kFrucFramesInFlight;
            if (pfnCreateQueryPool(m_Device, &qpCi2B, nullptr, &m_Phase2BTimerPool) != VK_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B timestamp pool create failed (non-fatal)");
                m_Phase2BTimerPool = VK_NULL_HANDLE;
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B timestamp pool "
                            "ready (%u queries)", qpCi2B.queryCount);
            }
            // §J.3.e.2.i.33 (v1.4.95) — third pool for HW path frucChainAsyncActiveHw
            // GPU benchmark: 6 timestamps × kFrucFramesInFlight slots.
            // §J.3.e.2.i.34 (v1.4.96) — 4 → 6 加 cmpCmd internal start/end
            // (cross-QF timestamp).
            // Non-fatal — failure 只 disable async chain profiling, 不影響
            // functional path.
            VkQueryPoolCreateInfo qpCiFCA = qpCi;
            qpCiFCA.queryCount = 6 * kFrucFramesInFlight;
            if (pfnCreateQueryPool(m_Device, &qpCiFCA, nullptr, &m_FrucChainAsyncTimerPool) != VK_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.33 FRUC chain async timestamp pool create failed (non-fatal)");
                m_FrucChainAsyncTimerPool = VK_NULL_HANDLE;
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.33 FRUC chain async timestamp pool "
                            "ready (%u queries)", qpCiFCA.queryCount);
            }
            // §J.3.e.2.i.36 (v1.4.98) — fourth pool for sync (single-cmd HW
            // path) total GPU benchmark: 2 timestamps × kFrucFramesInFlight.
            // 跟 async PROF 對比量化 parallelism gain.  Non-fatal.
            VkQueryPoolCreateInfo qpCiFCS = qpCi;
            qpCiFCS.queryCount = 2 * kFrucFramesInFlight;
            if (pfnCreateQueryPool(m_Device, &qpCiFCS, nullptr, &m_FrucChainSyncTimerPool) != VK_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.36 FRUC chain sync timestamp pool create failed (non-fatal)");
                m_FrucChainSyncTimerPool = VK_NULL_HANDLE;
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i.36 FRUC chain sync timestamp pool "
                            "ready (%u queries)", qpCiFCS.queryCount);
            }
        }
    }

    m_FrucReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.4 init: PASS — 3 pipelines + 6 buffers + 3 descSets ready "
                "(sizeRGB=%llu, sizeMV=%llu)",
                (unsigned long long)sizeRGB, (unsigned long long)sizeMV);

    // §FLAT-FRUC-SRV（2026-12-01）：建立 server 協力補幀的 Vulkan compute 管線與向量緩衝。
    // 失敗時保持 m_SrvAssistActive=false，自動退回上面已建好的 Generic block-match 管線。
    if (m_SrvAssistRequested) {
        bool srvOk = buildPipeline("SrvAssistWarp", kVkFrucSrvWarpShaderGlsl, 4, 36,
                                   m_SrvWarpShaderMod, m_SrvWarpDsl,
                                   m_SrvWarpPipeLay, m_SrvWarpPipeline);
        auto pfnMapMemory = (PFN_vkMapMemory)getDevPa(m_Device, "vkMapMemory");
        m_SrvFieldMaxCells = std::max<size_t>((size_t)(((width + 7) / 8 + 2) * ((height + 7) / 8 + 2)), 16u);
        const VkDeviceSize fieldBytes = (VkDeviceSize)m_SrvFieldMaxCells * 2 * sizeof(float);
        if (srvOk && pfnMapMemory) {
            for (uint32_t s = 0; s < kFrucFramesInFlight && srvOk; ++s) {
                VkBufferCreateInfo fbci = {};
                fbci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                fbci.size = fieldBytes;
                fbci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                fbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                if (pfnCreateBuffer(m_Device, &fbci, nullptr, &m_SrvFieldBuf[s]) != VK_SUCCESS) {
                    srvOk = false;
                    break;
                }
                VkMemoryRequirements memReq = {};
                pfnGetBufMemReq(m_Device, m_SrvFieldBuf[s], &memReq);
                int mti = pickMemType(memReq.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                if (mti < 0) {
                    srvOk = false;
                    break;
                }
                VkMemoryAllocateInfo mai = {};
                mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                mai.allocationSize = memReq.size;
                mai.memoryTypeIndex = (uint32_t)mti;
                if (pfnAllocMem(m_Device, &mai, nullptr, &m_SrvFieldMem[s]) != VK_SUCCESS ||
                    pfnBindBufMem(m_Device, m_SrvFieldBuf[s], m_SrvFieldMem[s], 0) != VK_SUCCESS) {
                    srvOk = false;
                    break;
                }
                void* mapped = nullptr;
                if (pfnMapMemory(m_Device, m_SrvFieldMem[s], 0, fieldBytes, 0, &mapped) != VK_SUCCESS || !mapped) {
                    srvOk = false;
                    break;
                }
                m_SrvFieldMapped[s] = static_cast<float*>(mapped);
                std::memset(m_SrvFieldMapped[s], 0, (size_t)fieldBytes);
                if (!allocAndUpdateSet(m_SrvWarpDsl,
                                       { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf, m_SrvFieldBuf[s], m_FrucInterpRgbBuf },
                                       m_SrvWarpDescSet[s])) {
                    srvOk = false;
                    break;
                }
            }
        } else {
            srvOk = false;
        }
        if (srvOk) {
            m_SrvAssistActive = true;
            m_SrvHaveLast = false;
            m_SrvInitTimeMs = 0;
            m_SrvGotAnyVector = false;
            m_SrvFramesSeen = 0;
            m_SrvLastWarpMs = 0.0;
            m_SrvLastChainMs = 0.0;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] using server-assisted interpolation (%s) %ux%u on Vulkan device '%s' (vendor 0x%04x)",
                        m_SrvExtrap ? "extrapolate, no added latency" : "interpolate",
                        (unsigned)width, (unsigned)height, m_DeviceNameStr.c_str(), (unsigned)m_DeviceVendorId);
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] Vulkan server-assisted backend init failed - falling back to Generic");
        }
    }

    // §B-NVOF Phase 3c — best-effort OF session create.  Failure non-fatal
    // (m_NvOfReady stays false → chain falls back to block-matching ME).
    if (!m_SrvAssistRequested && m_NvOfFuncList) {
        createOpticalFlowSession((uint32_t)width, (uint32_t)height);
    }

    // §B-DUMP 2026-05-07 — best-effort diagnostic frame dump init
    // (no-op if VIPLE_VKFRUC_DUMP_DIR unset).  Must be called AFTER
    // m_FrucSrcWidth/Height stamped above and m_FrucCurrRgbBuf alloc'd
    // (so dump staging size matches actual buffer size).
    initFrameDump();

    // §J.3.e.2.i.11 (v1.4.67) — cross-hardware FRUC auto-tier benchmark.
    // 在 createRifeNativeResources 之前跑一次 InterpBilinear dispatch 量
    // GPU wall-clock，根據結果分級 tier 並更新 QSettings.  Skip 條件：
    //   1. 已 cache 過該 GPU 的 benchmark (prefs->vkfrucBenchmarkNs > 0
    //      且 prefs->vkfrucDetectedGpuName 跟當前 GPU name 一致)
    //   2. 缺 m_GraphicsQueue / m_Instance / m_PhysicalDevice / m_Device
    // 失敗 (bench=0) fallback v1.4.66 heuristic tier 不覆寫.
    //
    // Threshold (wall-clock InterpBilinear 256→512×16ch on 3060L ≈ 1.5ms):
    //   < 1.0 ms → QUALITY
    //   1.0-2.5 ms → BALANCED
    //   2.5-6.0 ms → PERFORMANCE
    //   > 6.0 ms → ENTRY
    // Wall-clock 包含 CPU enqueue + ncnn glslang compile + GPU dispatch +
    // fence wait. 因為 warmup pass 已先吃掉 glslang compile cost，measure
    // 主要是 GPU dispatch + CPU sync (~0.5ms 固定)。
    if (!m_SrvAssistRequested) {
    if (auto* prefs = StreamingPreferences::get()) {
        VkPhysicalDeviceProperties pdpBench = {};
        auto pfnGetInstPa = (PFN_vkGetInstanceProcAddr)m_pfnGetInstanceProcAddr;
        auto pfnGetPDPropsBench = (PFN_vkGetPhysicalDeviceProperties)pfnGetInstPa(
            m_Instance, "vkGetPhysicalDeviceProperties");
        if (pfnGetPDPropsBench) pfnGetPDPropsBench(m_PhysicalDevice, &pdpBench);
        const QString currentGpuName = QString::fromUtf8(pdpBench.deviceName);
        // §J.3.e.2.i.11 (v1.4.73) — invalidate stale v1.4.68-72 cache where
        // benchmark wrongly measured CPU compile time (~490ms on any HW).
        // Real GPU dispatch is <50ms even on weak iGPU; treat anything
        // larger as the broken v1.4.68 measurement and force rerun with
        // the new outSubmitWaitNs-based accurate measurement.
        constexpr qint64 kSaneMaxNs = 50LL * 1000LL * 1000LL;  // 50 ms
        // §J.3.e.2.i.60 (v1.4.130) — invalidate v1.4.67-129 cache where threshold
        // bucket 比 v1.4.130 嚴 (ENTRY <2.5ms vs <6ms). 舊 cache 的 7.27ms RTX 3060
        // Laptop 被誤判 ENTRY, 在 unified autotier 下 cap=T1 砍 NVOF/TRIPLE 太兇.
        // 重跑 benchmark 用新 threshold 修正 (cold-start 雖仍 ~7ms 但會被分到
        // PERFORMANCE 而非 ENTRY, 對應 cap=T2 而非 T1).
        // Invalidation strategy: 若 detectedTier == ENTRY but heuristic 認為更高
        // (BALANCED/QUALITY) → 強制 re-benchmark. 避免擦掉真正 ENTRY GPU 的 cache.
        bool forceRerunForThresholdChange = false;
        // 注意: 此處 heuristicTier 在更前面的 v1.4.66 area 已設好 prefs;
        // 若 prefs->vkfrucDetectedTier 被 v1.4.67-129 benchmark 覆寫成 ENTRY,
        // 但 prefs 本身沒記 heuristicTier. 折衷: 若 cached benchmark > 5ms 且
        // tier == ENTRY 且 GPU name 含 "RTX"/"GTX"/"Radeon"/"Arc"  (discrete GPU
        // 字串), 推測是舊 threshold 誤判, 強制重量.
        if (prefs->vkfrucBenchmarkNs > 5'000'000LL
            && prefs->vkfrucDetectedTier == StreamingPreferences::VGT_ENTRY) {
            const QString gpu = prefs->vkfrucDetectedGpuName;
            if (gpu.contains("RTX", Qt::CaseInsensitive)
                || gpu.contains("GTX", Qt::CaseInsensitive)
                || gpu.contains("Radeon", Qt::CaseInsensitive)
                || gpu.contains("Arc", Qt::CaseInsensitive)
                || gpu.contains("GeForce", Qt::CaseInsensitive)) {
                forceRerunForThresholdChange = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.60 v1.4.130 invalidating "
                    "cache (was %lldns=ENTRY, GPU='%s' looks like discrete; "
                    "舊 threshold <6ms 太嚴, 新 <10ms 重量)",
                    (long long)prefs->vkfrucBenchmarkNs, qPrintable(gpu));
            }
        }
        const bool cacheValid = (prefs->vkfrucBenchmarkNs > 0)
                             && (prefs->vkfrucBenchmarkNs < kSaneMaxNs)
                             && (prefs->vkfrucDetectedGpuName == currentGpuName)
                             && !forceRerunForThresholdChange;
        if (cacheValid) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.11 v1.4.67 cache hit: "
                "gpu='%s' benchmark=%.3fms tier=%d (cached, skipping rerun)",
                currentGpuName.toUtf8().constData(),
                (double)prefs->vkfrucBenchmarkNs / 1.0e6,
                (int)prefs->vkfrucDetectedTier);
        } else if (m_GraphicsQueue && m_PhysicalDevice && m_Device && m_Instance) {
            viple::rife_native_vk::VulkanCtx benchCtx = {};
            benchCtx.instance            = m_Instance;
            benchCtx.physicalDevice      = m_PhysicalDevice;
            benchCtx.device              = m_Device;
            benchCtx.computeQueue        = m_GraphicsQueue;  // graphics QF supports compute
            benchCtx.computeQueueFamily  = m_QueueFamily;
            benchCtx.getInstanceProcAddr = (void*)m_pfnGetInstanceProcAddr;
            const uint64_t benchNs = viple::rife_native_vk::benchmarkInterpBilinearOnce(benchCtx);
            if (benchNs > 0) {
                // §J.3.e.2.i.60 (v1.4.130) — relaxed thresholds. 觀察 v1.4.129
                // RTX 3060 Laptop benchmark cold-start 量到 7.27ms (>6ms 舊 cutoff)
                // 被誤判 ENTRY, 但實際 chain idle 0.74ms 應為 BALANCED-QUALITY.
                // benchmark 對 GPU clock state / 首發 shader compilation 敏感,
                // 用較寬鬆 threshold 容忍 cold-start. 真實過載仍由 runtime
                // autotier (chain_mean 30 連幀 > 8ms 降階) 動態抓.
                StreamingPreferences::VkfrucGpuTier benchTier;
                if      (benchNs <  2'000'000ULL)       benchTier = StreamingPreferences::VGT_QUALITY;     // < 2ms
                else if (benchNs <  5'000'000ULL)       benchTier = StreamingPreferences::VGT_BALANCED;    // 2-5ms
                else if (benchNs < 10'000'000ULL)       benchTier = StreamingPreferences::VGT_PERFORMANCE; // 5-10ms
                else                                    benchTier = StreamingPreferences::VGT_ENTRY;       // >= 10ms
                const char* benchTierName =
                    benchTier == StreamingPreferences::VGT_QUALITY     ? "QUALITY"     :
                    benchTier == StreamingPreferences::VGT_BALANCED    ? "BALANCED"    :
                    benchTier == StreamingPreferences::VGT_PERFORMANCE ? "PERFORMANCE" :
                    benchTier == StreamingPreferences::VGT_ENTRY       ? "ENTRY"       : "UNKNOWN";
                const char* heurTierName =
                    prefs->vkfrucDetectedTier == StreamingPreferences::VGT_QUALITY     ? "QUALITY"     :
                    prefs->vkfrucDetectedTier == StreamingPreferences::VGT_BALANCED    ? "BALANCED"    :
                    prefs->vkfrucDetectedTier == StreamingPreferences::VGT_PERFORMANCE ? "PERFORMANCE" :
                    prefs->vkfrucDetectedTier == StreamingPreferences::VGT_ENTRY       ? "ENTRY"       : "UNKNOWN";
                const bool match = (benchTier == prefs->vkfrucDetectedTier);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.11 v1.4.67 measured: "
                    "%.3fms → tier=%s (heuristic=%s, match=%d)",
                    (double)benchNs / 1.0e6, benchTierName, heurTierName, match);
                prefs->vkfrucBenchmarkNs   = (qint64)benchNs;
                prefs->vkfrucDetectedTier  = benchTier;  // 以 benchmark 為主
                prefs->vkfrucDetectedGpuName = currentGpuName;
                prefs->save();
                m_DetectedGpuTier = (int)benchTier;
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.11 v1.4.67 dispatch failed; "
                    "falling back to v1.4.66 heuristic tier=%d", (int)prefs->vkfrucDetectedTier);
            }
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.11 v1.4.67 skipped: "
                "VulkanCtx incomplete (no graphics queue / device)");
        }
    }

    // §J.3.e.X Path β — eager init of native RIFE executor (β.1 = init-only
    // proof of life on this VkDevice; β.2 will wire it into runFrucComputeChain).
    // Failure non-fatal: m_RifeNativeReady stays false, block-match remains active.
    //
    // v1.4.145 §J.3.e.X Path β.12 — coopmat extension gate（已整合 §β.12.fix）。
    //
    // 根本原因確認（v1.4.191 Vega 10 實機 crash）：
    //   buildExecState → buildPipelineCache 在 RADV RAVEN/GFX9 上能成功建立
    //   含 WMMA opcode 的 VkPipeline（SPIR-V 合法），但 GPU 執行到
    //   v_wmma_f32_16x16x16_f16 時 ACO crash（SIGABRT）。
    //
    // §β.12.fix（v1.4.192 实现）：
    //   buildPipelineCache 在 physicalDevice 無 VK_KHR/NV_cooperative_matrix
    //   時直接 skip Conv2D_CoopMat pipeline 建立（留 null）。
    //   → dispatchConvolution 正確 fallback 到 tiled 路徑，無執行時 crash。
    //
    // 此處 gate 保留用來 log，但不再 hard-block（實際防護在 rife_native_vk.cpp）。

    // §FRUC-XPLAT 2026-06-19 — 非-NVIDIA native-RIFE 自動啟用偵測已「上移」到
    // bilinear/warp pipeline build 之前（搜尋 "auto-enable native RIFE on
    // non-NVIDIA GPUs"）。它必須在那些 build 之前跑；原本放在這裡（build 之後）
    // 會讓 bilinear pipeline 沒被建 → createRifeNativeResources 因
    // "bilinear pipeline missing" 失敗 → 默默退回 block-match。到這裡
    // m_RifeNativeMode 已是正確值，直接進 createRifeNativeResources。
    if (m_RifeNativeMode) {
        bool hasCoopmat = false;
        if (m_pfnGetInstanceProcAddr && m_PhysicalDevice != VK_NULL_HANDLE) {
            auto pfnEnumDevExts = (PFN_vkEnumerateDeviceExtensionProperties)
                m_pfnGetInstanceProcAddr(m_Instance, "vkEnumerateDeviceExtensionProperties");
            if (pfnEnumDevExts) {
                uint32_t extCount = 0;
                pfnEnumDevExts(m_PhysicalDevice, nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                pfnEnumDevExts(m_PhysicalDevice, nullptr, &extCount, exts.data());
                for (const auto& e : exts) {
                    if (std::strcmp(e.extensionName, "VK_KHR_cooperative_matrix") == 0 ||
                        std::strcmp(e.extensionName, "VK_NV_cooperative_matrix") == 0) {
                        hasCoopmat = true;
                        break;
                    }
                }
            }
        }
        if (!hasCoopmat) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β] §β.12 no cooperative_matrix ext — "
                "RIFE init will use tiled Conv fallback (§β.12.fix in rife_native_vk.cpp "
                "skips CoopMat pipeline; fp32 path safe on non-coopmat devices).");
        }
        if (!createRifeNativeResources(width, height)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β] init failed — block-match path remains active");
            m_RifeNativeMode  = false;
            m_RifeNativeReady = false;
        }
    }
    } // end if (!m_SrvAssistRequested)

    return true;
}

void VkFrucRenderer::destroyFrucComputeResources()
{
    // §REVIEW-1215 R067：createFrucComputeResources 在 NV12->RGB 或 ME pipeline 建到一半失敗時，m_FrucMePipeline 還是空的，
    // 原本的條件會直接 return，漏掉 ncnn 的 refcount（最後一個沒還就不會 destroy_gpu_instance）與已建好的 shader module／layout。
    // 完全沒嘗試建補幀（下面四個也都是空的）時照舊提前 return。
    if (!m_FrucReady && !m_FrucMePipeline && !m_NcnnInited
        && !m_FrucNv12RgbShaderMod && !m_FrucMeShaderMod) return;
    if (m_Device == VK_NULL_HANDLE) return;

    // §J.3.e.X Path β — tear down native RIFE first.  Holds VkPipelines /
    // VkBuffers tied to m_Device so it must release before the device-level
    // teardown below.
    destroyRifeNativeResources();

    // §B-DUMP — tear down dump first (joins writer thread, frees staging).
    teardownFrameDump();

    // §B-NVOF Phase 3c — destroy OF session before tearing down compute
    // chain (so registered resources unwind in the correct order).
    destroyOpticalFlowSession();

    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnDestroyPipe     = (PFN_vkDestroyPipeline)getDevPa(m_Device, "vkDestroyPipeline");
    auto pfnDestroyPL       = (PFN_vkDestroyPipelineLayout)getDevPa(m_Device, "vkDestroyPipelineLayout");
    auto pfnDestroyDsl      = (PFN_vkDestroyDescriptorSetLayout)getDevPa(m_Device, "vkDestroyDescriptorSetLayout");
    auto pfnDestroyShader   = (PFN_vkDestroyShaderModule)getDevPa(m_Device, "vkDestroyShaderModule");
    auto pfnDestroyBuf      = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
    auto pfnFreeMem         = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
    auto pfnUnmapMemory     = (PFN_vkUnmapMemory)getDevPa(m_Device, "vkUnmapMemory");
    auto pfnDestroyDescPool = (PFN_vkDestroyDescriptorPool)getDevPa(m_Device, "vkDestroyDescriptorPool");

#define DESTROY_PIPE(p, l, d, s)                                          \
    if (p && pfnDestroyPipe)   { pfnDestroyPipe(m_Device,   p, nullptr); p = VK_NULL_HANDLE; } \
    if (l && pfnDestroyPL)     { pfnDestroyPL(m_Device,     l, nullptr); l = VK_NULL_HANDLE; } \
    if (d && pfnDestroyDsl)    { pfnDestroyDsl(m_Device,    d, nullptr); d = VK_NULL_HANDLE; } \
    if (s && pfnDestroyShader) { pfnDestroyShader(m_Device, s, nullptr); s = VK_NULL_HANDLE; }
    DESTROY_PIPE(m_FrucNv12RgbPipeline, m_FrucNv12RgbPipeLay, m_FrucNv12RgbDsl, m_FrucNv12RgbShaderMod)
    DESTROY_PIPE(m_FrucMePipeline,      m_FrucMePipeLay,      m_FrucMeDsl,      m_FrucMeShaderMod)
    DESTROY_PIPE(m_FrucMedianPipeline,  m_FrucMedianPipeLay,  m_FrucMedianDsl,  m_FrucMedianShaderMod)
    DESTROY_PIPE(m_FrucWarpPipeline,    m_FrucWarpPipeLay,    m_FrucWarpDsl,    m_FrucWarpShaderMod)
    // §J.3.e.2.i.17 (v1.4.82) — Backward ME pipeline
    DESTROY_PIPE(m_FrucMeBackwardPipeline, m_FrucMeBackwardPipeLay,
                 m_FrucMeBackwardDsl,      m_FrucMeBackwardShaderMod)
    // §J.3.e.2.i.19 (v1.4.83) Phase B — flag + fine4x4 pipelines
    DESTROY_PIPE(m_FrucFlagPipeline,    m_FrucFlagPipeLay,
                 m_FrucFlagDsl,         m_FrucFlagShaderMod)
    DESTROY_PIPE(m_FrucFine4x4Pipeline, m_FrucFine4x4PipeLay,
                 m_FrucFine4x4Dsl,      m_FrucFine4x4ShaderMod)
    // §J.3.e.2.i.23 (v1.4.85) Pyramid — downscale half + ½ res ME pipelines
    DESTROY_PIPE(m_FrucDownscaleHalfPipeline, m_FrucDownscaleHalfPipeLay,
                 m_FrucDownscaleHalfDsl,      m_FrucDownscaleHalfShaderMod)
    DESTROY_PIPE(m_FrucMeHalfPipeline,        m_FrucMeHalfPipeLay,
                 m_FrucMeHalfDsl,             m_FrucMeHalfShaderMod)
    // §J.3.e.X Path β.4
    DESTROY_PIPE(m_RifeBilinearPipeline, m_RifeBilinearPipeLay,
                 m_RifeBilinearDsl,      m_RifeBilinearShaderMod)
    // §J.3.e.X Path β.5
    DESTROY_PIPE(m_RifeFlowBilinearPipeline, m_RifeFlowBilinearPipeLay,
                 m_RifeFlowBilinearDsl,      m_RifeFlowBilinearShaderMod)
    DESTROY_PIPE(m_RifeNativeWarpPipeline,   m_RifeNativeWarpPipeLay,
                 m_RifeNativeWarpDsl,        m_RifeNativeWarpShaderMod)
    DESTROY_PIPE(m_SrvWarpPipeline,          m_SrvWarpPipeLay,
                 m_SrvWarpDsl,               m_SrvWarpShaderMod)
    // §REVIEW-1215 R067：NVOF converter 的 pipeline 在 createFrucComputeResources 建，原本沒有任何地方銷毀
    // （descriptor set 出自 m_FrucDescPool，下面 pool 銷毀時一併釋放，這裡只清 handle）
    DESTROY_PIPE(m_FrucNvOfConvertPipeline,  m_FrucNvOfConvertPipeLay,
                 m_FrucNvOfConvertDsl,       m_FrucNvOfConvertShaderMod)
    m_FrucNvOfConvertDescSet = VK_NULL_HANDLE;
#undef DESTROY_PIPE

    for (uint32_t s = 0; s < kFrucFramesInFlight; ++s) {
        if (m_SrvFieldMapped[s] && m_SrvFieldMem[s] && pfnUnmapMemory) {
            pfnUnmapMemory(m_Device, m_SrvFieldMem[s]);
        }
        m_SrvFieldMapped[s] = nullptr;
        m_SrvWarpDescSet[s] = VK_NULL_HANDLE;
        if (m_SrvFieldBuf[s] && pfnDestroyBuf) {
            pfnDestroyBuf(m_Device, m_SrvFieldBuf[s], nullptr);
            m_SrvFieldBuf[s] = VK_NULL_HANDLE;
        }
        if (m_SrvFieldMem[s] && pfnFreeMem) {
            pfnFreeMem(m_Device, m_SrvFieldMem[s], nullptr);
            m_SrvFieldMem[s] = VK_NULL_HANDLE;
        }
    }
    m_SrvFieldMaxCells = 0;
    m_SrvAssistActive = false;

#define DESTROY_BUF(b, m)                                          \
    if (b && pfnDestroyBuf) { pfnDestroyBuf(m_Device, b, nullptr); b = VK_NULL_HANDLE; } \
    if (m && pfnFreeMem)    { pfnFreeMem(m_Device,    m, nullptr); m = VK_NULL_HANDLE; }
    DESTROY_BUF(m_FrucPrevRgbBuf,    m_FrucPrevRgbBufMem)
    DESTROY_BUF(m_FrucCurrRgbBuf,    m_FrucCurrRgbBufMem)
    DESTROY_BUF(m_FrucMvBuf,         m_FrucMvBufMem)
    DESTROY_BUF(m_FrucMvFilteredBuf, m_FrucMvFilteredMem)
    DESTROY_BUF(m_FrucPrevMvBuf,     m_FrucPrevMvMem)
    // §J.3.e.2.i.17 (v1.4.82)
    DESTROY_BUF(m_FrucMvBackwardBuf,         m_FrucMvBackwardBufMem)
    DESTROY_BUF(m_FrucMvBackwardFilteredBuf, m_FrucMvBackwardFilteredMem)
    // §J.3.e.2.i.19 (v1.4.83) Phase B
    DESTROY_BUF(m_FrucRefineFlagBuf, m_FrucRefineFlagBufMem)
    DESTROY_BUF(m_FrucMvFineBuf,     m_FrucMvFineBufMem)
    // §J.3.e.2.i.23 (v1.4.85) Pyramid
    DESTROY_BUF(m_FrucPrevRgbHalfBuf, m_FrucPrevRgbHalfBufMem)
    DESTROY_BUF(m_FrucCurrRgbHalfBuf, m_FrucCurrRgbHalfBufMem)
    DESTROY_BUF(m_FrucMvHalfBuf,      m_FrucMvHalfBufMem)
    // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid
    DESTROY_BUF(m_FrucPrevRgbQuarterBuf, m_FrucPrevRgbQuarterBufMem)
    DESTROY_BUF(m_FrucCurrRgbQuarterBuf, m_FrucCurrRgbQuarterBufMem)
    DESTROY_BUF(m_FrucMvQuarterBuf,      m_FrucMvQuarterBufMem)
    DESTROY_BUF(m_FrucInterpRgbBuf,  m_FrucInterpRgbMem)
    // §B2 2026-05-06 — TRIPLE 第二份 interp output buffer.
    DESTROY_BUF(m_FrucInterpRgbBuf2, m_FrucInterpRgbBuf2Mem)
    // §B1a 2026-05-06 — m_SwFrucNv12Buf moved here from
    // destroySwUploadResources (FRUC-owned, used by both SW + HW path).
    DESTROY_BUF(m_SwFrucNv12Buf,     m_SwFrucNv12BufMem)
#undef DESTROY_BUF

    if (m_FrucDescPool && pfnDestroyDescPool) {
        pfnDestroyDescPool(m_Device, m_FrucDescPool, nullptr);
        m_FrucDescPool = VK_NULL_HANDLE;
    }

    // §J.3.e.2.i.6 timestamp pool
    auto pfnDestroyQueryPool = (PFN_vkDestroyQueryPool)getDevPa(m_Device, "vkDestroyQueryPool");
    if (m_FrucTimerPool && pfnDestroyQueryPool) {
        pfnDestroyQueryPool(m_Device, m_FrucTimerPool, nullptr);
        m_FrucTimerPool = VK_NULL_HANDLE;
    }
    // §J.3.e.2.i.10 Phase 2B (v1.4.59) — phase2B-only timestamp pool
    if (m_Phase2BTimerPool && pfnDestroyQueryPool) {
        pfnDestroyQueryPool(m_Device, m_Phase2BTimerPool, nullptr);
        m_Phase2BTimerPool = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < kFrucFramesInFlight; ++i) m_Phase2BTimerArmed[i] = false;
    // §J.3.e.2.i.33 (v1.4.95) — frucChainAsyncActiveHw timestamp pool
    if (m_FrucChainAsyncTimerPool && pfnDestroyQueryPool) {
        pfnDestroyQueryPool(m_Device, m_FrucChainAsyncTimerPool, nullptr);
        m_FrucChainAsyncTimerPool = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < kFrucFramesInFlight; ++i) m_FrucChainAsyncTimerArmed[i] = false;
    // §J.3.e.2.i.36 (v1.4.98) — sync (single-cmd HW path) timestamp pool
    if (m_FrucChainSyncTimerPool && pfnDestroyQueryPool) {
        pfnDestroyQueryPool(m_Device, m_FrucChainSyncTimerPool, nullptr);
        m_FrucChainSyncTimerPool = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < kFrucFramesInFlight; ++i) m_FrucChainSyncTimerArmed[i] = false;

    // §J.3.e.2.i.6 teardown crash fix — when the last ref drops, call
    // ncnn::destroy_gpu_instance() so ncnn's internal Vulkan resources
    // are released BEFORE process exit (their static dtors otherwise hit
    // stale state that we already destroyed → SIGSEGV).  Use fetch_sub:
    // returns OLD value, so old==1 means we're the last one releasing.
    if (m_NcnnInited) {
        if (s_NcnnRefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.6 last ref — calling "
                        "ncnn::destroy_gpu_instance()");
            ncnn::destroy_gpu_instance();
        }
        m_NcnnInited = false;
    }

    m_FrucReady = false;
}

void VkFrucRenderer::prepareSrvAssistField(const AVFrame* frame, uint32_t width, uint32_t height, uint32_t slot, bool use)
{
    // §FLAT-FRUC-SRV-AUTO（2026-12-02）：主機／本機量到體驗指標超標時，這一場先回到 Generic block-match；
    // 60/180/300 秒後（且向量又開始流動）再試。切換只在繪製執行緒內改旗標，不動串流。
    if (use && m_SrvAssistActive && FlatMv::autoDisabled()) {
        char detail[256];
        FlatMv::formatAutoOffDetail(detail, sizeof(detail));
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] auto-disabled (%s): %s - switching to Generic block-match without interrupting the stream",
                    FlatMv::autoOffReasonCode(), detail[0] ? detail : "measured thresholds exceeded");
        m_SrvAssistActive = false;
        m_SrvExtrap = false;
        m_SrvRepeat = 0;
        m_SrvHaveLast = false;
        FlatMv::scheduleRetry(60000);
    }
    if (!m_SrvAssistActive && FlatMv::expected() && use && FlatMv::shouldRetryServerAssist()) {
        m_SrvAssistActive = m_SrvWarpPipeline != VK_NULL_HANDLE;
        if (m_SrvAssistActive) {
            m_SrvHaveLast = false;
            m_SrvLastFrameNumber = 0;
            m_SrvInitTimeMs = 0;
            m_SrvGotAnyVector = false;
            m_SrvFramesSeen = 0;
            m_SrvRepeat = 0;
            m_SrvExtrap = (StreamingPreferences::get(nullptr) &&
                           StreamingPreferences::get(nullptr)->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] re-enabled server-assisted interpolation (Vulkan) after auto-disable");
        }
    }
    if (!m_SrvAssistActive || slot >= kFrucFramesInFlight || !m_SrvFieldMapped[slot]) {
        return;
    }
    if (use) {
        m_SrvRepeat = 0;  // 預設照向量位移；信心不足的那一張再改成重複
    }

    // §FLAT-FRUC-SRV-AV1（2026-12-01）：協商後若超過 2 秒仍未收到任何向量（例如舊 server 遇到不支援的編碼或未送向量），
    // 自動切回既有 Generic block-match 並寫原因，避免一直停在零向量混合。
    if (use && !m_SrvGotAnyVector) {
        if (m_SrvInitTimeMs == 0) {
            m_SrvInitTimeMs = SDL_GetTicks64();
        }
        m_SrvFramesSeen++;
        // §REVIEW-1215 R067：不修——這裡用解碼執行緒的累計值 auWith 判斷「收過向量」，不是這條執行緒實際 take() 到的次數；
        // 向量有到但 PTS 一直對不上時，2 秒逾時不會觸發。改判斷依據會改變主機協力補幀退回 Generic 的時機（狀態轉移），
        // 要有能重現「有向量但對不上」的主機才驗得了。
        if (FlatMv::stats().auWith.load(std::memory_order_relaxed) > 0) {
            m_SrvGotAnyVector = true;
        } else {
            const uint64_t elapsedMs = SDL_GetTicks64() - m_SrvInitTimeMs;
            const bool alreadyUnavailable = FlatMv::unavailableReason() != FlatMv::UnavailableReason::None;
            if (alreadyUnavailable || (elapsedMs >= 2000 && (m_SrvFramesSeen >= 10 || elapsedMs >= 2500))) {
                if (!alreadyUnavailable) {
                    FlatMv::markFallbackToGeneric(FlatMv::UnavailableReason::NoVectorsTimeout);
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] no motion vectors received after %llu ms (%d frames, codec=%d, auWithout=%u, reason=%s) - switching to Generic interpolation",
                            (unsigned long long)elapsedMs, m_SrvFramesSeen, FlatMv::codec(),
                            FlatMv::stats().auWithout.load(std::memory_order_relaxed),
                            FlatMv::unavailableReasonCode(FlatMv::unavailableReason()));
                m_SrvAssistActive = false;
                m_SrvExtrap = false;
                m_SrvHaveLast = false;
                m_TierCap = (int)VkFrucTier::T1;
                m_CurrentTier.store((int)VkFrucTier::T1, std::memory_order_relaxed);
                return;
            }
        }
    }

    FlatMv::Field f;
    // §REVIEW-1215 R067：不成立——use == false（補幀暫停、節流丟幀）時仍 take() 是刻意的：呼叫端特地為被丟的幀呼叫這支函式，
    // 把那一幀的向量從 ring 取走並推進 m_SrvLastFrameNumber；不取的話下一幀反而會被判成不連續而退回 blend。
    const bool got = frame && frame->pts != AV_NOPTS_VALUE && FlatMv::take(frame->pts, f);
    bool ok = false;
    bool wroteVectors = false;
    bool lowConf = false;

    if (got) {
        const bool contiguous = m_SrvHaveLast && f.frameNumber == m_SrvLastFrameNumber + 1;
        m_SrvLastFrameNumber = f.frameNumber;
        m_SrvHaveLast = true;
        lowConf = (f.flags & flat_mv_wire::k_flag_low_confidence) != 0;
        ok = contiguous && !f.xy.empty() && f.gridW > 0 && f.gridH > 0 && f.srcW > 0 && f.srcH > 0 &&
             (size_t)f.gridW * (size_t)f.gridH <= m_SrvFieldMaxCells;
        if (use && ok && lowConf) {
            // §FLAT-FRUC-SRV-AUTO：信心不足時重複上一張（內插）／這一張（外推），不照錯的向量拉畫面。
            // 外推（低延遲）先顯示真幀再顯示補幀，原本固定重複上一張，快速轉視角時畫面會倒退一張（§REVIEW-1215 R067）。
            m_SrvRepeat = (int)SrvWarp::repeatMode(m_SrvExtrap);
            static std::atomic<bool> s_repeatLogged{false};
            if (!s_repeatLogged.exchange(true)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] low-confidence vectors: repeating the %s frame (Vulkan, %s)",
                            m_SrvRepeat == (int)SrvWarp::kModeRepeatCurrent ? "current" : "previous",
                            m_SrvExtrap ? "extrapolate" : "interpolate");
            }
            m_SrvFieldMapped[slot][0] = 0.0f;
            m_SrvFieldMapped[slot][1] = 0.0f;
            m_SrvCurGridW = 1;
            m_SrvCurGridH = 1;
            m_SrvCurCellPx = 16.0f;
            m_SrvCurCellPxY = 16.0f;
        }
        else if (use && ok) {
            // 向量是 server 擷取解析度的像素：換算到 FRUC 緩衝尺寸（串流解析度，可能不同）
            const float sx = width > 0 ? (float)width / (float)f.srcW : 1.0f;
            const float sy = height > 0 ? (float)height / (float)f.srcH : 1.0f;
            float* dst = m_SrvFieldMapped[slot];
            const size_t nCells = (size_t)f.gridW * (size_t)f.gridH;
            for (size_t i = 0; i < nCells; ++i) {
                dst[2 * i]     = f.xy[2 * i] * sx;
                dst[2 * i + 1] = f.xy[2 * i + 1] * sy;
            }
            m_SrvCurGridW = f.gridW;
            m_SrvCurGridH = f.gridH;
            // §REVIEW-1203 #4：格寬兩軸分開（FRUC 緩衝與 server 擷取的長寬比可能不同）
            m_SrvCurCellPx = (float)f.cell * sx;
            m_SrvCurCellPxY = (float)f.cell * sy;
            wroteVectors = true;
        } else if (use && (f.flags & 0x01)) {
            ok = true; // 靜止：零向量本來就對（算「用向量」，因為結果正確）
            m_SrvFieldMapped[slot][0] = 0.0f;
            m_SrvFieldMapped[slot][1] = 0.0f;
            m_SrvCurGridW = 1;
            m_SrvCurGridH = 1;
            m_SrvCurCellPx = 16.0f;
            m_SrvCurCellPxY = 16.0f;
        } else if (use) {
            m_SrvFieldMapped[slot][0] = 0.0f;
            m_SrvFieldMapped[slot][1] = 0.0f;
            m_SrvCurGridW = 1;
            m_SrvCurGridH = 1;
            m_SrvCurCellPx = 16.0f;
            m_SrvCurCellPxY = 16.0f;
        }
    } else {
        m_SrvHaveLast = false;
        if (use) {
            m_SrvFieldMapped[slot][0] = 0.0f;
            m_SrvFieldMapped[slot][1] = 0.0f;
            m_SrvCurGridW = 1;
            m_SrvCurGridH = 1;
            m_SrvCurCellPx = 16.0f;
            m_SrvCurCellPxY = 16.0f;
        }
    }

    m_SrvCurHadVectors = wroteVectors;
    if (use) {
        auto& st = FlatMv::stats();
        if (ok && got && lowConf) {
            st.lowConfidence++;
        } else if (ok && got) {
            st.used++;
        } else {
            st.fallbackBlend++;
        }
        st.gpuUsX100.store((uint32_t)(m_SrvLastWarpMs * 100.0), std::memory_order_relaxed);
        FlatMv::noteFrucGpuMs(m_SrvLastWarpMs);
    }
    FlatMv::maybeLog();
}

// =================================================================
// §J.3.e.X Path β — native RIFE Vulkan integration
// =================================================================
//
// β.1 (this scaffold): init-only proof of life.  Constructs a
// RifeNativeExecutor on VkFrucRenderer 既有的 m_Instance / m_Device /
// m_GraphicsQueue 並 call initialize().  Verifies that the Path β
// premise holds —— ncnnfruc Final.3b 在 NV driver 596.144 撞到的
// dual-VkDevice INITIALIZATION_FAILED 不再發生（因為 Path β
// 完全跳過 ncnn::create_gpu_instance() 的 dedicated VkDevice）.
//
// 不換 chain；ME→median→warp 路徑保留．成功只會在 log 印一行
// `[VIPLE-VKFRUC-RIFE-β] init OK ...`，跟著啟動 stream 後接 β.2.
//
// β.2 (next phase): adds runInferenceGpu(cmd, in0, in1, t, out)
// public API on RifeNativeExecutor + Site 4 chain branch in
// runFrucComputeChain.

bool VkFrucRenderer::createRifeNativeResources(int width, int height)
{
    if (m_RifeNativeReady) return true;
    if (m_Device == VK_NULL_HANDLE
        || m_PhysicalDevice == VK_NULL_HANDLE
        || m_Instance == VK_NULL_HANDLE
        || m_GraphicsQueue == VK_NULL_HANDLE
        || !m_pfnGetInstanceProcAddr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] handles not ready — abort init");
        return false;
    }

    // β.4 — pick infer dim small enough that all RIFE blobs fit BAR AND
    // matches the model's hardcoded /128 alignment requirement.
    //
    // RIFE-v4.25-lite root cause (確認 2026-05-08 via trace_rife_shapes.py):
    //   Layer Resize_47 has hardcoded scale = 1/32 (param 1=2=3.125e-2),
    //   followed by Conv_48 + Conv_50 each stride=2.  So the deepest
    //   encoder feature is at input/128 spatial dim, then the decoder
    //   upsamples by Resize_87 with hardcoded scale ×32 + ConvTranspose
    //   stride 2 + PixelShuffle r=2 (= ×128 total).
    //
    //   Path A (encoder skip): input/128 × 128 = inputH if inputH /128 整除,
    //   else integer-div rounds up giving H = ceil(input/128) × 128.
    //   Path B (decoder direct): input/4 × 4 = input always.
    //   For Add_503 to match, both must equal inputH → require inputH
    //   to be /128 exactly.  Empirical fail matrix at 1080p source:
    //     256×128: PASS (128 = 1×128)
    //     384×192: FAIL (192 = 1.5×128 → 256 vs 192 mismatch)
    //     448×224: FAIL (224 = 1.75×128 → 256 vs 224 mismatch)
    //     512×288: FAIL (288 = 2.25×128 → 384 vs 288 mismatch)
    //
    // 修法：inferW/H 都 round 到 /128 multiple (NOT /32 as before).
    // Override via VIPLE_VKFRUC_RIFE_INFER_DIM=N (width; height auto by aspect).
    // Default 256 → 256×128 for 1080p source.  Latency table on
    // RTX 3060 Laptop (measured 2026-05-08 via [VIPLE-VKFRUC-GPU-PROF]):
    //   256×128 = ~12ms total chain  ✓ fits 60fps DUAL budget (16.7ms)
    //   512×256 = ~30ms total chain  ✗ over budget (drops fps)
    //   768×384 / 1024×512 = even slower, unusable for live
    // Quality scales the other direction (256 has heavy bilinear-up blur).
    // Faster GPUs (RTX 4070+) likely fit 512×256 or higher; user opts in
    // via UI (Settings → Video → Vulkan FRUC → Native RIFE infer dim) or
    // VIPLE_VKFRUC_RIFE_INFER_DIM=512 / 768 / 1024 env var (must be /128).
    //
    // §J.3.e.X β.5.3 (D-lite, 2026-05-08) — round UP instead of DOWN.
    // Previously a user passing e.g. VIPLE_VKFRUC_RIFE_INFER_DIM=192
    // (between 128 and 256) got snapped DOWN to 128 — the opposite of
    // what they wanted (more quality than 128).  Round UP so 192 → 256
    // (slight latency hit, more quality) better matches user intent.
    // Full D (true 192 / 320 / 448 support via asymmetric Add center-
    // crop in inferShapes + dispatchBinaryOp) deferred — the RIFE-v4-
    // lite Add_503 mismatch needs careful per-layer center-crop logic
    // that's a larger undertaking; backlog item, see TODO.md §J.3.e.X.
    int inferW = vkfrucNativeRifeInferDimFromUserOrEnv();
    // §RIFE-TIER-BLIND：用與 detectInitialTierCap() 相同的無光流條件夾到 128，
    // 避免沒光流硬體的 NVIDIA 卡（GTX 16／10 系列）在 T4 上限下仍開 256。
    if (qEnvironmentVariableIntValue("VIPLE_VKFRUC_RIFE_INFER_DIM") <= 0
            && inferW > 128
            && noOpticalFlow()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] §RIFE-TIER-BLIND no optical flow queue → capping "
            "inferDim %d → 128 (match autotier T4 cap)",
            inferW);
        inferW = 128;
    }
    inferW = ((inferW + 127) / 128) * 128;
    if (inferW < 128) inferW = 128;
    int inferH = (int)((double)inferW * (double)height / (double)width + 0.5);
    inferH = ((inferH + 127) / 128) * 128;
    if (inferH < 128) inferH = 128;
    m_RifeNativeInferW = inferW;
    m_RifeNativeInferH = inferH;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-RIFE-β] β.4 infer dim chosen: %dx%d (source %dx%d, "
        "down ratio %.2fx)",
        inferW, inferH, width, height, (double)width / (double)inferW);

    // β.4 prerequisite: bilinear pipeline must have built earlier in
    // createFrucComputeResources.  Without it we can't down/upscale.
    if (m_RifeBilinearPipeline == VK_NULL_HANDLE) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] init failed: bilinear pipeline missing — "
            "createFrucComputeResources didn't build it (m_RifeNativeMode "
            "may have been false at that point)");
        return false;
    }

    viple::rife_native_vk::VulkanCtx ctx;
    ctx.instance            = m_Instance;
    ctx.physicalDevice      = m_PhysicalDevice;
    ctx.device              = m_Device;
    // §J.3.e.2.i.10 Phase 2B step 4 (v1.4.55) — when async-compute is
    // wired (env=1 + dedicated compute QF + Phase 2A infra READY), route
    // RIFE inference recording onto the compute queue/family so caller
    // can later submit the cmpCmd buffer to m_ComputeQueue.  Without
    // this hand-off, runInferenceGpu records onto whatever cmd buffer
    // the caller provides; with this hand-off, RifeNativeExecutor's
    // internal cmd pool (used by standalone smoke tests) also binds to
    // the compute QF.  Falls back to graphics QF when async path is
    // not requested or unavailable — bit-identical to v1.4.54.
    const bool asyncCtxActive = m_AsyncComputeRequested
                             && m_AsyncComputeAvailable
                             && m_ComputeQueue != VK_NULL_HANDLE
                             && m_ComputeQueueFamily != UINT32_MAX
                             && m_QueueFamily != m_ComputeQueueFamily;
    if (asyncCtxActive) {
        ctx.computeQueueFamily = m_ComputeQueueFamily;
        ctx.computeQueue       = m_ComputeQueue;
        ctx.concurrentSharingQfs[0]  = m_QueueFamily;
        ctx.concurrentSharingQfs[1]  = m_ComputeQueueFamily;
        ctx.concurrentSharingQfCount = 2;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] §J.3.e.2.i.10 Phase 2B ctx wired to "
            "dedicated compute QF=%u queue=%p (graphics QF=%u); "
            "CONCURRENT sharing across both for hand-off buffers",
            m_ComputeQueueFamily, (void*)m_ComputeQueue, m_QueueFamily);
    } else {
        ctx.computeQueueFamily = m_QueueFamily;
        ctx.computeQueue       = m_GraphicsQueue;
    }
    ctx.getInstanceProcAddr = (void*)m_pfnGetInstanceProcAddr;

    // §SLIM 2026-05-23 — was: Path::getDataFilePath("rife-v4.25-lite")
    // which only finds the bundle when the deploy dir ships flownet.bin.
    // Slim releases (§SLIM Phase 3, commit 4456df5) drop flownet.bin from
    // the zip and rely on ModelFetcher's lazy fetch — so we now share the
    // same ensureRifeModelDir() resolver as NCNN backend (modelfetcher.h):
    //   1. deploy dir has both .param + .bin → use it directly
    //   2. deploy has .param only → fetch .bin into %LOCALAPPDATA% cache +
    //      copy .param next to it, return cache dir
    //   3. neither found / no network → empty; fallback block-match path.
    QString modelDir = ensureRifeModelDir("rife-v4.25-lite");
    if (modelDir.isEmpty()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] init failed: ensureRifeModelDir returned empty "
            "(flownet.param missing OR flownet.bin lazy fetch failed; see "
            "[VIPLE-FRUC-MODEL] / [VIPLE-MODELFETCH] log lines for cause)");
        return false;
    }

    viple::rife_native_vk::RifeNativeExecutor::InitOptions opts;
    opts.ctx = ctx;
    opts.modelDir = modelDir;
    opts.in0Shape.c = 3;
    opts.in0Shape.h = m_RifeNativeInferH;
    opts.in0Shape.w = m_RifeNativeInferW;
    opts.in1Shape.c = 3;
    opts.in1Shape.h = m_RifeNativeInferH;
    opts.in1Shape.w = m_RifeNativeInferW;
    opts.in2Shape.c = 1;
    opts.in2Shape.h = 1;
    opts.in2Shape.w = 1;
    // Cross-launch pipeline cache — saves ~50-300ms on cold start once
    // populated.  Distinct file from ncnnfruc Final.3b 的 cache so Path β
    // 跟 NCNN swap 各自累積（GPU+driver 版本相依，不能跨用）.
    opts.pipelineCachePath = Path::getCacheFileInfo(
        QString::fromLatin1("rife_vkfruc_path_b_pipe.cache"))
        .absoluteFilePath();
    // β.2 — VkFrucRenderer 用 kFrucFramesInFlight (=2) 個 cmd buf ring.
    // 對齊 RifeNativeExecutor 的 per-slot descPool 數量，這樣 beginFrame
    // 拿到 slotIdx 就能 reset 對應的 pool（前一個 cmd 已經 retire 過 fence wait）.
    opts.numFrameSlots = (int)kFrucFramesInFlight;

    m_RifeNative = new viple::rife_native_vk::RifeNativeExecutor();
    if (!m_RifeNative->initialize(opts)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] init failed: RifeNativeExecutor.initialize() "
            "returned false (modelDir=%s, infer=%dx%d) — block-match path "
            "remains active",
            qUtf8Printable(modelDir),
            m_RifeNativeInferW, m_RifeNativeInferH);
        delete m_RifeNative;
        m_RifeNative = nullptr;
        return false;
    }

    auto outShape = m_RifeNative->outputShape();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-RIFE-β] init OK inferDim=%dx%d outShape=%dx%dx%d "
        "modelDir=%s cache=%s",
        m_RifeNativeInferW, m_RifeNativeInferH,
        outShape.c, outShape.h, outShape.w,
        qUtf8Printable(modelDir),
        qUtf8Printable(opts.pipelineCachePath));

    // β.4 — alloc 3 down/up intermediate buffers (DEVICE_LOCAL, planar
    // fp32 CHW) at infer dim.
    //   m_RifeDownPrev:   target of bilinear downscale of m_FrucPrevRgbBuf
    //   m_RifeDownCurr:   target of bilinear downscale of m_FrucCurrRgbBuf
    //   m_RifeDownInterp: target of RIFE inference (becomes source of
    //                     bilinear upscale to m_FrucInterpRgbBuf).
    auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCreateBuffer    = (PFN_vkCreateBuffer)getDevPa(m_Device, "vkCreateBuffer");
    auto pfnGetBufMemReq    = (PFN_vkGetBufferMemoryRequirements)getDevPa(m_Device, "vkGetBufferMemoryRequirements");
    auto pfnAllocMem        = (PFN_vkAllocateMemory)getDevPa(m_Device, "vkAllocateMemory");
    auto pfnBindBufMem      = (PFN_vkBindBufferMemory)getDevPa(m_Device, "vkBindBufferMemory");
    auto pfnAllocDescSets   = (PFN_vkAllocateDescriptorSets)getDevPa(m_Device, "vkAllocateDescriptorSets");
    auto pfnUpdateDescSets  = (PFN_vkUpdateDescriptorSets)getDevPa(m_Device, "vkUpdateDescriptorSets");
    auto pfnGetPdMemProps   = (PFN_vkGetPhysicalDeviceMemoryProperties)
        m_pfnGetInstanceProcAddr(m_Instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateBuffer || !pfnGetBufMemReq || !pfnAllocMem || !pfnBindBufMem
        || !pfnAllocDescSets || !pfnUpdateDescSets || !pfnGetPdMemProps) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] β.4 PFN load failed");
        m_RifeNative->shutdown();
        delete m_RifeNative;
        m_RifeNative = nullptr;
        return false;
    }

    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(m_PhysicalDevice, &memProps);
    auto pickMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags want) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i))
                && (memProps.memoryTypes[i].propertyFlags & want) == want) return (int)i;
        }
        return -1;
    };
    // §J.3.e.2.i.10 Phase 2B step 4 (v1.4.55) — when async-compute is
    // available, the down/flow/mask/interp buffers below are written by
    // graphics-queue dispatches and read by compute-queue (or vice
    // versa).  Skip explicit queue-family ownership transfer (QFOT)
    // barrier paired-pair complexity by promoting these specific buffers
    // to VK_SHARING_MODE_CONCURRENT spanning {graphics QF, compute QF}.
    // Buffer is short-lived fp32 planar (256 KiB – 1.5 MiB), so the
    // potential tile-layout perf cost on NV is negligible vs the
    // silent-corruption risk of a wrong release/acquire pair.  Caller
    // still needs access-mask + pipeline-stage barriers; CONCURRENT
    // only waives the QF-ownership clause of VK_*_BARRIER structs.
    const bool sharingAcrossQfs = m_AsyncComputeAvailable
                               && m_QueueFamily != UINT32_MAX
                               && m_ComputeQueueFamily != UINT32_MAX
                               && m_QueueFamily != m_ComputeQueueFamily;
    const uint32_t crossQfs[2] = { m_QueueFamily, m_ComputeQueueFamily };
    auto allocBuf = [&](VkDeviceSize size, VkBufferUsageFlags usage,
                        VkBuffer& outBuf, VkDeviceMemory& outMem) -> bool {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size  = size;
        bci.usage = usage;
        if (sharingAcrossQfs) {
            bci.sharingMode           = VK_SHARING_MODE_CONCURRENT;
            bci.queueFamilyIndexCount = 2;
            bci.pQueueFamilyIndices   = crossQfs;
        } else {
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        if (pfnCreateBuffer(m_Device, &bci, nullptr, &outBuf) != VK_SUCCESS) return false;
        VkMemoryRequirements memReq = {};
        pfnGetBufMemReq(m_Device, outBuf, &memReq);
        int mti = pickMemType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mti < 0) return false;
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize  = memReq.size;
        mai.memoryTypeIndex = (uint32_t)mti;
        if (pfnAllocMem(m_Device, &mai, nullptr, &outMem) != VK_SUCCESS) return false;
        return pfnBindBufMem(m_Device, outBuf, outMem, 0) == VK_SUCCESS;
    };
    const VkDeviceSize sizeDown =
        (VkDeviceSize)inferW * inferH * 3 * sizeof(float);
    const VkBufferUsageFlags downUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                       | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                                       | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!allocBuf(sizeDown, downUsage, m_RifeDownPrev,   m_RifeDownPrevMem)
        || !allocBuf(sizeDown, downUsage, m_RifeDownCurr,   m_RifeDownCurrMem)
        || !allocBuf(sizeDown, downUsage, m_RifeDownInterp, m_RifeDownInterpMem)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] β.4 down-buffer alloc failed (size=%llu B each)",
            (unsigned long long)sizeDown);
        // Don't goto-cleanup — destroyRifeNativeResources picks up partial state.
        m_RifeNative->shutdown();
        delete m_RifeNative;
        m_RifeNative = nullptr;
        return false;
    }

    // Allocate 3 desc sets from m_FrucDescPool (already bumped to maxSets=10).
    // Bindings: 0 = in, 1 = out (both STORAGE_BUFFER, read-only on 0, write on 1).
    auto allocBilinearDs = [&](VkBuffer inBuf, VkBuffer outBuf,
                                VkDescriptorSet& outDs) -> bool {
        VkDescriptorSetAllocateInfo asi = {};
        asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        asi.descriptorPool = m_FrucDescPool;
        asi.descriptorSetCount = 1;
        asi.pSetLayouts = &m_RifeBilinearDsl;
        if (pfnAllocDescSets(m_Device, &asi, &outDs) != VK_SUCCESS) return false;
        VkDescriptorBufferInfo dbi[2] = {};
        dbi[0].buffer = inBuf;  dbi[0].range = VK_WHOLE_SIZE;
        dbi[1].buffer = outBuf; dbi[1].range = VK_WHOLE_SIZE;
        VkWriteDescriptorSet wds[2] = {};
        for (int i = 0; i < 2; ++i) {
            wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds[i].dstSet = outDs;
            wds[i].dstBinding = (uint32_t)i;
            wds[i].descriptorCount = 1;
            wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wds[i].pBufferInfo = &dbi[i];
        }
        pfnUpdateDescSets(m_Device, 2, wds, 0, nullptr);
        return true;
    };
    if (!allocBilinearDs(m_FrucPrevRgbBuf,  m_RifeDownPrev,    m_RifeBilinearDownPrevDs)
        || !allocBilinearDs(m_FrucCurrRgbBuf,  m_RifeDownCurr,    m_RifeBilinearDownCurrDs)
        || !allocBilinearDs(m_RifeDownInterp,  m_FrucInterpRgbBuf, m_RifeBilinearUpInterpDs)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-RIFE-β] β.4 bilinear desc set alloc failed");
        m_RifeNative->shutdown();
        delete m_RifeNative;
        m_RifeNative = nullptr;
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-RIFE-β] β.4 down/up resources ready: 3 buffers @ %llu B each, "
        "3 bilinear desc sets bound",
        (unsigned long long)sizeDown);

    // §J.3.e.X Path β.5 — alloc flow + mask buffers + 3 desc sets if β.5 active
    // and pipelines built.  Failure → log + fall back to β.4 (m_Beta5Enabled = false).
    bool beta5OK = false;
    if (m_Beta5Enabled
        && m_RifeFlowBilinearPipeline != VK_NULL_HANDLE
        && m_RifeNativeWarpPipeline   != VK_NULL_HANDLE) {

        // β.5.1: sample flow + mask at infer dim directly in warp shader.
        // Drops m_RifeFlow1080Buf (33 MB) + m_RifeMask1080Buf (8 MB) and
        // 2 bilinear UP dispatches per frame.  Saves ~1ms chain time.
        const VkDeviceSize sizeFlowSmall  = (VkDeviceSize)inferW * inferH * 4 * sizeof(float);
        const VkDeviceSize sizeMaskSmall  = (VkDeviceSize)inferW * inferH * 1 * sizeof(float);
        const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                       | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                                       | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

        if (allocBuf(sizeFlowSmall,  usage, m_RifeFlowOutBuf,  m_RifeFlowOutMem)
         && allocBuf(sizeMaskSmall,  usage, m_RifeMaskOutBuf,  m_RifeMaskOutMem)) {

            // Helper to allocate descSet from m_FrucDescPool with arbitrary
            // binding count (= bufs.size()).  Bindings are STORAGE_BUFFER.
            auto allocDsAnyN = [&](VkDescriptorSetLayout dsl,
                                    std::vector<VkBuffer> bufs,
                                    VkDescriptorSet& outDs) -> bool {
                VkDescriptorSetAllocateInfo asi = {};
                asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                asi.descriptorPool = m_FrucDescPool;
                asi.descriptorSetCount = 1;
                asi.pSetLayouts = &dsl;
                if (pfnAllocDescSets(m_Device, &asi, &outDs) != VK_SUCCESS) return false;
                std::vector<VkDescriptorBufferInfo> bi(bufs.size());
                std::vector<VkWriteDescriptorSet> wr(bufs.size());
                for (size_t i = 0; i < bufs.size(); ++i) {
                    bi[i].buffer = bufs[i];
                    bi[i].offset = 0;
                    bi[i].range  = VK_WHOLE_SIZE;
                    wr[i] = {};
                    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    wr[i].dstSet = outDs;
                    wr[i].dstBinding = (uint32_t)i;
                    wr[i].descriptorCount = 1;
                    wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    wr[i].pBufferInfo = &bi[i];
                }
                pfnUpdateDescSets(m_Device, (uint32_t)wr.size(), wr.data(), 0, nullptr);
                return true;
            };

            // β.5.1: only NativeWarp DS — sample flow + mask at infer dim
            // directly in shader, no bilinear UPs needed.  binding 2 = flow
            // at infer dim, binding 3 = mask at infer dim.
            if (allocDsAnyN(m_RifeNativeWarpDsl,
                            { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf,
                              m_RifeFlowOutBuf, m_RifeMaskOutBuf,
                              m_FrucInterpRgbBuf },
                            m_RifeNativeWarpDs)) {
                beta5OK = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-RIFE-β5] β.5.1 ready: flow %llu B + mask %llu B at "
                    "infer dim only (sampled in warp shader, no 1080p flow alloc)",
                    (unsigned long long)sizeFlowSmall,
                    (unsigned long long)sizeMaskSmall);
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-RIFE-β5] desc set alloc failed — falling back to β.4");
            }
            // §J.3.e.2.i.10c Phase β.9 — TRIPLE 第二個 warp desc set.
            // 唯一跟 m_RifeNativeWarpDs 不同：output binding (idx 4) 換成
            // m_FrucInterpRgbBuf2 (TRIPLE 用的第二份 interp output).  alloc 失
            // 敗 → m_RifeNativeWarpDs2 留 NULL_HANDLE，runRifeNativeStage 偵
            // 測到會 fallback 不跑 t=2/3 inference (TRIPLE 退化成 DUAL output).
            if (m_TripleMode && beta5OK
                && m_FrucInterpRgbBuf2 != VK_NULL_HANDLE) {
                if (allocDsAnyN(m_RifeNativeWarpDsl,
                                { m_FrucPrevRgbBuf, m_FrucCurrRgbBuf,
                                  m_RifeFlowOutBuf, m_RifeMaskOutBuf,
                                  m_FrucInterpRgbBuf2 },
                                m_RifeNativeWarpDs2)) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-RIFE-β9] TRIPLE second warp DS ready (writes interp2)");
                } else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-RIFE-β9] TRIPLE second warp DS alloc failed — "
                        "RIFE will only run @ t=1/3, second present (t=2/3) reuses interp1");
                }
            }
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β5] flow/mask buffer alloc failed — falling back to β.4");
        }
    }
    if (!beta5OK) {
        m_Beta5Enabled = false;  // disable β.5 path; runRifeNativeStage will use β.4 bilinear-up-RGB
    }

    m_RifeNativeReady = true;
    return true;
}

void VkFrucRenderer::destroyRifeNativeResources()
{
    // β.4 down/up buffers — free first (m_FrucDescPool is freed later
    // by destroyFrucComputeResources, which auto-frees the desc sets).
    if (m_Device != VK_NULL_HANDLE && m_pfnGetInstanceProcAddr) {
        auto getDevPa = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnDestroyBuf = (PFN_vkDestroyBuffer)getDevPa(m_Device, "vkDestroyBuffer");
        auto pfnFreeMem    = (PFN_vkFreeMemory)getDevPa(m_Device, "vkFreeMemory");
        if (pfnDestroyBuf && pfnFreeMem) {
#define DESTROY_BUF(b, m)                                          \
            if (b) { pfnDestroyBuf(m_Device, b, nullptr); b = VK_NULL_HANDLE; } \
            if (m) { pfnFreeMem(m_Device,    m, nullptr); m = VK_NULL_HANDLE; }
            DESTROY_BUF(m_RifeDownPrev,   m_RifeDownPrevMem)
            DESTROY_BUF(m_RifeDownCurr,   m_RifeDownCurrMem)
            DESTROY_BUF(m_RifeDownInterp, m_RifeDownInterpMem)
            // §J.3.e.X Path β.5 — flow + mask buffers
            DESTROY_BUF(m_RifeFlowOutBuf,  m_RifeFlowOutMem)
            DESTROY_BUF(m_RifeMaskOutBuf,  m_RifeMaskOutMem)
            DESTROY_BUF(m_RifeFlow1080Buf, m_RifeFlow1080Mem)
            DESTROY_BUF(m_RifeMask1080Buf, m_RifeMask1080Mem)
#undef DESTROY_BUF
        }
    }
    m_RifeBilinearDownPrevDs = VK_NULL_HANDLE;
    m_RifeBilinearDownCurrDs = VK_NULL_HANDLE;
    m_RifeBilinearUpInterpDs = VK_NULL_HANDLE;
    m_RifeBilinearUpFlowDs   = VK_NULL_HANDLE;
    m_RifeBilinearUpMaskDs   = VK_NULL_HANDLE;
    m_RifeNativeWarpDs       = VK_NULL_HANDLE;

    if (!m_RifeNative) return;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
        "[VIPLE-VKFRUC-RIFE-β] tearing down native RIFE executor");

    m_RifeNative->shutdown();
    delete m_RifeNative;
    m_RifeNative      = nullptr;
    m_RifeNativeReady = false;
    m_RifeNativeInferW = 0;
    m_RifeNativeInferH = 0;
}

bool VkFrucRenderer::runRifeNativeStage(VkCommandBuffer cmd,
                                         uint32_t width, uint32_t height,
                                         uint32_t slotIdx)
{
    if (!m_RifeNativeReady || !m_RifeNative) return false;
    if (m_RifeBilinearPipeline == VK_NULL_HANDLE) return false;
    if (m_RifeDownPrev == VK_NULL_HANDLE
        || m_RifeDownCurr == VK_NULL_HANDLE
        || m_RifeDownInterp == VK_NULL_HANDLE) return false;

    // §RIFE-FRAME（§REVIEW-1215 R064）：這個 slot 的 descriptor pool 每幀在這裡重設一次（slot 的 fence 已等過）。
    // 3 倍與被動模式下面會在同一個 cmd 推論兩次，推論函式自己重設的話第一次綁的 set 會失效。
    if (!m_RifeNative->beginFrame(slotIdx)) return false;

    // §PERF-R3（2026-11-26）：每幀呼叫，改用 createLogicalDevice 查好的指標
    auto pfnCmdPipelineBarrier = m_FrameFns.CmdPipelineBarrier;
    auto pfnCmdBindPipeline    = m_FrameFns.CmdBindPipeline;
    auto pfnCmdBindDescSets    = m_FrameFns.CmdBindDescriptorSets;
    auto pfnCmdPushConst       = m_FrameFns.CmdPushConstants;
    auto pfnCmdDispatch        = m_FrameFns.CmdDispatch;
    auto pfnCmdWriteTimestamp  = m_FrameFns.CmdWriteTimestamp;
    if (!pfnCmdPipelineBarrier || !pfnCmdBindPipeline || !pfnCmdBindDescSets
        || !pfnCmdPushConst || !pfnCmdDispatch) return false;

    // β.4 timing — write into the existing m_FrucTimerPool's slot range
    // [timerBase + 2, timerBase + 4] so the existing
    // [VIPLE-VKFRUC-GPU-PROF] me=…us median=…us warp=…us log gets repurposed:
    //   "me"     = bilinear DOWN time (ts[1] → ts[2])
    //   "median" = RIFE inference time (ts[2] → ts[3])
    //   "warp"   = bilinear UP time (ts[3] → ts[4])
    // Caller (Site 4) computes timerBase from m_FrucTimerSlot but has
    // already advanced the slot for next use.  We need the same base —
    // recompute: the slot just used = (m_FrucTimerSlot + N - 1) % N.
    const uint32_t writeTimerSlot = (m_FrucTimerSlot + kFrucFramesInFlight - 1)
                                    % kFrucFramesInFlight;
    const uint32_t timerBase = writeTimerSlot * 6;
    auto writeTs = [&](uint32_t off) {
        if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
            pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 m_FrucTimerPool, timerBase + off);
        }
    };

    auto bufBarrier = [&](VkBuffer b,
                          VkPipelineStageFlags srcStage,
                          VkPipelineStageFlags dstStage,
                          VkAccessFlags srcAcc, VkAccessFlags dstAcc) {
        VkBufferMemoryBarrier bmb = {};
        bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bmb.srcAccessMask = srcAcc;
        bmb.dstAccessMask = dstAcc;
        bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.buffer = b;
        bmb.size = VK_WHOLE_SIZE;
        pfnCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 1, &bmb, 0, nullptr);
    };
    auto computeBufBarrier = [&](VkBuffer b) {
        bufBarrier(b,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    };

    // Push-constant struct must match getInterpBilinearShaderGlsl exactly
    // (rife_native_vk.cpp:822-830): 5 ints + 2 floats = 28 bytes.
    struct BilinearPC {
        int32_t inH;
        int32_t inW;
        int32_t outH;
        int32_t outW;
        int32_t channels;
        float   scaleH;
        float   scaleW;
    };
    auto dispatchBilinear = [&](VkDescriptorSet ds,
                                int inW, int inH, int outW, int outH) {
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_RifeBilinearPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_RifeBilinearPipeLay,
                           0, 1, &ds, 0, nullptr);
        BilinearPC pc;
        pc.inH = inH;  pc.inW = inW;  pc.outH = outH;  pc.outW = outW;
        pc.channels = 3;
        pc.scaleH = (float)inH / (float)outH;
        pc.scaleW = (float)inW / (float)outW;
        pfnCmdPushConst(cmd, m_RifeBilinearPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                        0, sizeof(pc), &pc);
        // 8x8 workgroup; z = channels=3.
        pfnCmdDispatch(cmd, ((uint32_t)outW + 7) / 8, ((uint32_t)outH + 7) / 8, 3);
    };

    // ---- Down step ----
    // Stage 0 left m_FrucCurrRgbBuf in COMPUTE_SHADER_BIT/SHADER_READ access
    // (computeBufBarrier inside runFrucComputeChain).  Bilinear shader reads
    // it as STORAGE_BUFFER → SHADER_READ.  Pipeline stage transition COMPUTE
    // → COMPUTE is implicit (already at the right stage).  No explicit
    // barrier needed for the read side.  Likewise m_FrucPrevRgbBuf is in
    // COMPUTE_SHADER_BIT/SHADER_READ from the previous frame's stage-4
    // barrier.

    // Bilinear writes m_RifeDown{Prev,Curr} as STORAGE_BUFFER (write-only).
    // No barrier needed before — these buffers are private and not yet
    // touched this frame.  Caller's slot fence wait guarantees previous
    // frame's GPU work on these buffers retired.
    dispatchBilinear(m_RifeBilinearDownPrevDs,
                     (int)width, (int)height,
                     m_RifeNativeInferW, m_RifeNativeInferH);
    dispatchBilinear(m_RifeBilinearDownCurrDs,
                     (int)width, (int)height,
                     m_RifeNativeInferW, m_RifeNativeInferH);

    // Down outputs need to be visible to the RIFE inference's vkCmdCopyBuffer
    // (TRANSFER_READ).  COMPUTE_SHADER_WRITE → TRANSFER_READ.
    bufBarrier(m_RifeDownPrev,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    bufBarrier(m_RifeDownCurr,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    writeTs(2);  // β.4 timing: after bilinear DOWN ("me" slot in GPU-PROF)

    // m_RifeDownInterp: previous-frame state is either COMPUTE_SHADER_READ
    // (from previous bilinear up read) or unwritten (first frame).  Will be
    // overwritten by RIFE's vkCmdCopyBuffer (TRANSFER_WRITE) so we just need
    // any prior reads to complete.
    bufBarrier(m_RifeDownInterp,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT);

    // ---- RIFE inference ----
    // β.5.1 DUAL: 1× inference @ t=0.5 → 1 interp output (m_FrucInterpRgbBuf)
    // β.9   TRIPLE: 2× inference @ t=1/3 + t=2/3 → 2 interp outputs
    //               (m_FrucInterpRgbBuf + m_FrucInterpRgbBuf2)
    // §J.3.e.X Path β.5 — flow extraction + native-res warp path (default).
    if (m_Beta5Enabled
        && m_RifeNativeWarpPipeline   != VK_NULL_HANDLE
        && m_RifeFlowOutBuf  != VK_NULL_HANDLE
        && m_RifeMaskOutBuf  != VK_NULL_HANDLE
        && m_RifeNativeWarpDs     != VK_NULL_HANDLE) {

        // Source RGB buffers stay readable across both warp passes.  Promote
        // once here.
        bufBarrier(m_FrucCurrRgbBuf,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
        bufBarrier(m_FrucPrevRgbBuf,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);

        struct WarpPC {
            int32_t W, H, inferW, inferH;
            float   magScaleX, magScaleY;
            int32_t _pad0, _pad1;
        };
        WarpPC pcW;
        pcW.W = (int32_t)width;  pcW.H = (int32_t)height;
        pcW.inferW = m_RifeNativeInferW;  pcW.inferH = m_RifeNativeInferH;
        pcW.magScaleX = (float)width  / (float)pcW.inferW;
        pcW.magScaleY = (float)height / (float)pcW.inferH;
        pcW._pad0 = 0; pcW._pad1 = 0;

        // Helper: run RIFE inference @ timestep t, then native warp →
        // outBuf via the matching desc set.  Inserts the read-after-write
        // barriers needed for flow/mask sharing across multiple timesteps.
        // `firstPass` controls whether we also clear the prior content of
        // outBuf (TRANSFER_WRITE / SHADER_READ → SHADER_WRITE).
        auto runOneInferAndWarp = [&](float t,
                                       VkBuffer outBuf,
                                       VkDescriptorSet warpDs) -> bool {
            // Inference fills flow/mask via vkCmdCopyBuffer (TRANSFER_WRITE).
            // Caller has already arranged m_RifeDownPrev/Curr in TRANSFER_READ.
            if (!m_RifeNative->runInferenceGpuFlow(cmd, slotIdx,
                    m_RifeDownPrev, m_RifeDownCurr, t,
                    m_RifeFlowOutBuf, m_RifeMaskOutBuf)) {
                return false;
            }
            // Promote flow/mask: TRANSFER_WRITE → SHADER_READ for warp shader.
            bufBarrier(m_RifeFlowOutBuf,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            bufBarrier(m_RifeMaskOutBuf,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            // Promote outBuf to writable.  Allowed prior states: previous-frame
            // SHADER_READ from compositor / TRANSFER_WRITE from race window.
            bufBarrier(outBuf,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                    | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_WRITE_BIT);

            pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                               m_RifeNativeWarpPipeline);
            pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                               m_RifeNativeWarpPipeLay, 0, 1,
                               &warpDs, 0, nullptr);
            pfnCmdPushConst(cmd, m_RifeNativeWarpPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(pcW), &pcW);
            pfnCmdDispatch(cmd, ((uint32_t)width + 7) / 8, ((uint32_t)height + 7) / 8, 3);
            // Promote outBuf to SHADER_READ for downstream display use.
            computeBufBarrier(outBuf);
            return true;
        };

        // §J.3.e.2.i.10c Phase β.9 — TRIPLE: 2× inference @ t=1/3 + t=2/3.
        // Between the two inferences, flow/mask must transition from
        // SHADER_READ (warp1 finished consuming) back to TRANSFER_WRITE
        // (inference 2's vkCmdCopyBuffer overwrites them).
        // §REVIEW-1215 R067：不修——這裡看的是 m_TripleMode，顯示端看的是 m_TripleMode && !m_DynamicDualDowngrade；
        // 動態降成 DUAL 時仍推論兩次，而且 DUAL 顯示的是 t=1/3 那一張。改這個條件會改變降級後的推論次數與顯示的時間點
        // （補幀節拍），要在會觸發動態降級的顯卡上看畫面才能驗；dump 路徑用 m_TripleMode 判斷 triple 也是同一件事。
        const bool tripleAndDual = m_TripleMode
                                && m_RifeNativeWarpDs2 != VK_NULL_HANDLE
                                && m_FrucInterpRgbBuf2 != VK_NULL_HANDLE;
        if (tripleAndDual) {
            // Pass 1: t = 1/3 → m_FrucInterpRgbBuf
            if (!runOneInferAndWarp(1.0f / 3.0f,
                                    m_FrucInterpRgbBuf,
                                    m_RifeNativeWarpDs)) {
                return false;
            }
            // Recycle flow/mask buffers for pass 2: SHADER_READ → TRANSFER_WRITE.
            bufBarrier(m_RifeFlowOutBuf,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            bufBarrier(m_RifeMaskOutBuf,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            // Pass 2: t = 2/3 → m_FrucInterpRgbBuf2
            if (!runOneInferAndWarp(2.0f / 3.0f,
                                    m_FrucInterpRgbBuf2,
                                    m_RifeNativeWarpDs2)) {
                return false;
            }
            writeTs(3);  // approx — single GPU-PROF slot covers both inferences
            writeTs(4);
        } else {
            // DUAL midpoint (or TRIPLE-but-DS2-alloc-failed fallback).
            if (!runOneInferAndWarp(0.5f, m_FrucInterpRgbBuf, m_RifeNativeWarpDs)) {
                return false;
            }
            writeTs(3);  // β.5 timing: RIFE inference complete
            writeTs(4);  // β.5 timing: after native warp
        }

        static std::atomic<bool> s_b5LogOnce{false};
        bool exp = false;
        if (s_b5LogOnce.compare_exchange_strong(exp, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β5] β.5.1 chain active: RIFE flow+mask at "
                "%dx%d (infer dim) → native warp samples bilinear in shader → "
                "%ux%u interp out (%s; no 1080p flow buffers, no separate UP dispatch)",
                m_RifeNativeInferW, m_RifeNativeInferH, width, height,
                tripleAndDual ? "TRIPLE 2× inference" : "DUAL 1× inference");
        }
        return true;
    }

    // β.4 fallback path — single inference @ midpoint, output to interp1.
    // (TRIPLE only supported on β.5.1 path above; β.4 fallback stays DUAL.)
    if (!m_RifeNative->runInferenceGpu(cmd, slotIdx,
            m_RifeDownPrev, m_RifeDownCurr, 0.5f, m_RifeDownInterp)) {
        // Restore source buffers (down inputs untouched, no barrier needed).
        // Caller falls back to ME/median/warp.
        return false;
    }

    writeTs(3);  // β.4 timing: after RIFE inference ("median" slot in GPU-PROF)

    // ---- Up step ----
    // RIFE left m_RifeDownInterp in TRANSFER_WRITE.  Bilinear up reads it as
    // SHADER_READ.  Promote.
    bufBarrier(m_RifeDownInterp,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    // m_FrucInterpRgbBuf: previous state may be COMPUTE_SHADER_READ from the
    // last interp display, or TRANSFER_WRITE/SHADER_READ from previous β
    // path.  Bilinear up writes to it; we need any prior reads done.
    bufBarrier(m_FrucInterpRgbBuf,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
            | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_SHADER_WRITE_BIT);

    dispatchBilinear(m_RifeBilinearUpInterpDs,
                     m_RifeNativeInferW, m_RifeNativeInferH,
                     (int)width, (int)height);

    // Promote m_FrucInterpRgbBuf to COMPUTE_SHADER_READ to match the state
    // the warp shader leaves it in (post-stage-3 barrier in the legacy chain).
    // Existing renderFrame / renderFrameSw expects this state when binding
    // it as a fragment shader input later.
    computeBufBarrier(m_FrucInterpRgbBuf);
    writeTs(4);  // β.4 timing: after bilinear UP ("warp" slot in GPU-PROF)

    return true;
}

// §J.3.e.2.i.10 Phase 2B step 5-6 (v1.4.56) — DUAL-only β.5.1 split helpers.
//
// These mirror runRifeNativeStage's β.5.1 DUAL path (single inference @
// t=0.5) sliced across 3 cmd buffers.  The renderFrame phase2BActive path
// records each helper into preCmd / cmpCmd / postCmd respectively and
// submits them as a chain (4 submits per frame counting the Path D copy
// submit), connected via m_ComputeTimelineSem.
//
// v1.4.56 ships ALL three submits on the graphics queue (no cross-queue
// hand-off yet) so this is purely a cmd-buf split validation step:
// equivalent to the legacy single-cmd-buf path with extra cmd-buf
// boundaries, expected bit-identical behaviour modulo NV driver cache
// flush noise.  v1.4.57 will retarget the cmpCmd submit to m_ComputeQueue
// — that's the step that actually parallelises with graphics work.

bool VkFrucRenderer::recordRifeDown(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                    uint32_t /*slotIdx*/)
{
    if (!m_RifeNativeReady || !m_RifeNative) return false;
    if (m_RifeBilinearPipeline == VK_NULL_HANDLE) return false;
    if (m_RifeDownPrev == VK_NULL_HANDLE
        || m_RifeDownCurr == VK_NULL_HANDLE) return false;

    // §PERF-R3（2026-11-26）：每幀呼叫，改用 createLogicalDevice 查好的指標
    auto pfnCmdPipelineBarrier = m_FrameFns.CmdPipelineBarrier;
    auto pfnCmdBindPipeline    = m_FrameFns.CmdBindPipeline;
    auto pfnCmdBindDescSets    = m_FrameFns.CmdBindDescriptorSets;
    auto pfnCmdPushConst       = m_FrameFns.CmdPushConstants;
    auto pfnCmdDispatch        = m_FrameFns.CmdDispatch;
    if (!pfnCmdPipelineBarrier || !pfnCmdBindPipeline || !pfnCmdBindDescSets
        || !pfnCmdPushConst || !pfnCmdDispatch) return false;

    auto bufBarrier = [&](VkBuffer b,
                          VkPipelineStageFlags srcStage,
                          VkPipelineStageFlags dstStage,
                          VkAccessFlags srcAcc, VkAccessFlags dstAcc) {
        VkBufferMemoryBarrier bmb = {};
        bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bmb.srcAccessMask = srcAcc;
        bmb.dstAccessMask = dstAcc;
        bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.buffer = b;
        bmb.size = VK_WHOLE_SIZE;
        pfnCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 1, &bmb, 0, nullptr);
    };

    struct BilinearPC {
        int32_t inH, inW, outH, outW, channels;
        float   scaleH, scaleW;
    };
    auto dispatchBilinear = [&](VkDescriptorSet ds,
                                int inW, int inH, int outW, int outH) {
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_RifeBilinearPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_RifeBilinearPipeLay,
                           0, 1, &ds, 0, nullptr);
        BilinearPC pc;
        pc.inH = inH;  pc.inW = inW;  pc.outH = outH;  pc.outW = outW;
        pc.channels = 3;
        pc.scaleH = (float)inH / (float)outH;
        pc.scaleW = (float)inW / (float)outW;
        pfnCmdPushConst(cmd, m_RifeBilinearPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                        0, sizeof(pc), &pc);
        pfnCmdDispatch(cmd, ((uint32_t)outW + 7) / 8, ((uint32_t)outH + 7) / 8, 3);
    };

    // m_FrucPrevRgbBuf / m_FrucCurrRgbBuf are in COMPUTE_SHADER_READ from
    // the Stage 0 (nv12rgb) computeBufBarrier emitted earlier in preCmd
    // (caller records nv12rgb just before calling us).  No additional
    // barrier needed before the bilinear DOWN reads them as SHADER_READ.
    dispatchBilinear(m_RifeBilinearDownPrevDs,
                     (int)width, (int)height,
                     m_RifeNativeInferW, m_RifeNativeInferH);
    dispatchBilinear(m_RifeBilinearDownCurrDs,
                     (int)width, (int)height,
                     m_RifeNativeInferW, m_RifeNativeInferH);

    // Promote DOWN outputs to TRANSFER_READ for runInferenceGpuFlow's
    // vkCmdCopyBuffer (in cmpCmd).  Cross-cmd-buf execution dependency is
    // provided by the timeline-sem chain on the submit boundary; this
    // barrier handles the cache flush + access-mask transition.
    bufBarrier(m_RifeDownPrev,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    bufBarrier(m_RifeDownCurr,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    return true;
}

bool VkFrucRenderer::recordRifeInferOnCompute(VkCommandBuffer cmd,
                                               uint32_t /*width*/, uint32_t /*height*/,
                                               uint32_t slotIdx)
{
    if (!m_RifeNativeReady || !m_RifeNative) return false;
    if (m_RifeFlowOutBuf == VK_NULL_HANDLE
        || m_RifeMaskOutBuf == VK_NULL_HANDLE) return false;

    // §PERF-R3（2026-11-26）：每幀呼叫，改用 createLogicalDevice 查好的指標
    auto pfnCmdPipelineBarrier = m_FrameFns.CmdPipelineBarrier;
    if (!pfnCmdPipelineBarrier) return false;

    auto bufBarrier = [&](VkBuffer b,
                          VkPipelineStageFlags srcStage,
                          VkPipelineStageFlags dstStage,
                          VkAccessFlags srcAcc, VkAccessFlags dstAcc) {
        VkBufferMemoryBarrier bmb = {};
        bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bmb.srcAccessMask = srcAcc;
        bmb.dstAccessMask = dstAcc;
        bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.buffer = b;
        bmb.size = VK_WHOLE_SIZE;
        pfnCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 1, &bmb, 0, nullptr);
    };

    // DUAL midpoint only — TRIPLE gated out of phase2BActive in v1.4.56.
    // §RIFE-FRAME：這條路徑每幀只推論這一次，一樣由呼叫端重設 descriptor pool
    if (!m_RifeNative->beginFrame(slotIdx)) return false;
    if (!m_RifeNative->runInferenceGpuFlow(cmd, slotIdx,
            m_RifeDownPrev, m_RifeDownCurr, 0.5f,
            m_RifeFlowOutBuf, m_RifeMaskOutBuf)) {
        return false;
    }
    // Inference left flow/mask in TRANSFER_WRITE (vkCmdCopyBuffer into them).
    // Promote to SHADER_READ for the warp shader (in postCmd).  Cross-cmd-buf
    // execution dep is the timeline sem chain; access-mask flush is here.
    bufBarrier(m_RifeFlowOutBuf,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    bufBarrier(m_RifeMaskOutBuf,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    return true;
}

bool VkFrucRenderer::recordRifeWarp(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                    uint32_t /*slotIdx*/)
{
    if (!m_RifeNativeReady) return false;
    if (m_RifeNativeWarpPipeline == VK_NULL_HANDLE
        || m_RifeNativeWarpDs    == VK_NULL_HANDLE) return false;
    if (m_FrucInterpRgbBuf == VK_NULL_HANDLE) return false;

    // §PERF-R3（2026-11-26）：每幀呼叫，改用 createLogicalDevice 查好的指標
    auto pfnCmdPipelineBarrier = m_FrameFns.CmdPipelineBarrier;
    auto pfnCmdBindPipeline    = m_FrameFns.CmdBindPipeline;
    auto pfnCmdBindDescSets    = m_FrameFns.CmdBindDescriptorSets;
    auto pfnCmdPushConst       = m_FrameFns.CmdPushConstants;
    auto pfnCmdDispatch        = m_FrameFns.CmdDispatch;
    if (!pfnCmdPipelineBarrier || !pfnCmdBindPipeline || !pfnCmdBindDescSets
        || !pfnCmdPushConst || !pfnCmdDispatch) return false;

    auto bufBarrier = [&](VkBuffer b,
                          VkPipelineStageFlags srcStage,
                          VkPipelineStageFlags dstStage,
                          VkAccessFlags srcAcc, VkAccessFlags dstAcc) {
        VkBufferMemoryBarrier bmb = {};
        bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bmb.srcAccessMask = srcAcc;
        bmb.dstAccessMask = dstAcc;
        bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.buffer = b;
        bmb.size = VK_WHOLE_SIZE;
        pfnCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 1, &bmb, 0, nullptr);
    };

    // m_FrucPrev/CurrRgbBuf left in COMPUTE_SHADER_READ by Stage 0 chain
    // (TRANSFER_READ promotion happens later in Stage 4 curr→prev copy).
    // Warp shader reads them as SHADER_READ — no transition needed, but we
    // still emit a memory barrier on m_FrucCurrRgbBuf to drain any stale
    // COMPUTE writes from cross-cmd-buf boundary.  m_FrucPrevRgbBuf is in
    // SHADER_READ from the previous frame's Stage 4 barrier (transfer
    // write → shader read) so it's already cache-coherent for this read.
    bufBarrier(m_FrucCurrRgbBuf,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    // Promote m_FrucInterpRgbBuf to SHADER_WRITE.  Prior state can be
    // COMPUTE_SHADER_READ from compositor / TRANSFER_WRITE from prior
    // race / SHADER_READ — cover all with broad src masks.
    bufBarrier(m_FrucInterpRgbBuf,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
            | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_SHADER_WRITE_BIT);

    struct WarpPC {
        int32_t W, H, inferW, inferH;
        float   magScaleX, magScaleY;
        int32_t _pad0, _pad1;
    };
    WarpPC pcW;
    pcW.W = (int32_t)width;  pcW.H = (int32_t)height;
    pcW.inferW = m_RifeNativeInferW;  pcW.inferH = m_RifeNativeInferH;
    pcW.magScaleX = (float)width  / (float)pcW.inferW;
    pcW.magScaleY = (float)height / (float)pcW.inferH;
    pcW._pad0 = 0; pcW._pad1 = 0;

    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_RifeNativeWarpPipeline);
    pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_RifeNativeWarpPipeLay,
                       0, 1, &m_RifeNativeWarpDs, 0, nullptr);
    pfnCmdPushConst(cmd, m_RifeNativeWarpPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                    0, sizeof(pcW), &pcW);
    pfnCmdDispatch(cmd, ((uint32_t)width + 7) / 8, ((uint32_t)height + 7) / 8, 3);

    // Promote interp output to SHADER_READ for downstream fragment-shader
    // sample (interp render pass below in postCmd).
    bufBarrier(m_FrucInterpRgbBuf,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    return true;
}

// §J.3.e.2.i.26 (v1.4.88) — Cross-queue-family ownership transfer helpers.
//
// Vulkan 規格: 跨 queue family 共享 VK_SHARING_MODE_EXCLUSIVE buffer 必須
// release + acquire 對稱 pair.  release 在 src QF 的 cmd buf, acquire 在
// dst QF 的 cmd buf.  兩 barrier 要對齊 (srcQF / dstQF / srcAccess / dstAccess
// / pipeline stages).
//
// 用法: v1.4.89 把 FRUC chain 拆 cmd buf 時, currRgb (graphics→compute) 跟
// interp (compute→graphics) 都要走 release/acquire pair.
//
// 這 commit (v1.4.87 框架延續) 加 helper 但不接到實際路徑 — 等 v1.4.89.
void VkFrucRenderer::releaseBufferOwnership(VkCommandBuffer cmd, VkBuffer buf,
                                              uint32_t srcQueueFamily, uint32_t dstQueueFamily,
                                              VkAccessFlags srcAccess,
                                              VkPipelineStageFlags srcStage,
                                              VkPipelineStageFlags dstStage)
{
    if (srcQueueFamily == dstQueueFamily) return;  // 同 QF 不需 ownership transfer
    VkBufferMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = 0;  // release: dstAccessMask 必須 0
    b.srcQueueFamilyIndex = srcQueueFamily;
    b.dstQueueFamilyIndex = dstQueueFamily;
    b.buffer = buf;
    b.offset = 0;
    b.size = VK_WHOLE_SIZE;
    m_RtPfn.CmdPipelineBarrier(cmd, srcStage, dstStage,
        0, 0, nullptr, 1, &b, 0, nullptr);
}

void VkFrucRenderer::acquireBufferOwnership(VkCommandBuffer cmd, VkBuffer buf,
                                              uint32_t srcQueueFamily, uint32_t dstQueueFamily,
                                              VkAccessFlags dstAccess,
                                              VkPipelineStageFlags srcStage,
                                              VkPipelineStageFlags dstStage)
{
    if (srcQueueFamily == dstQueueFamily) return;  // 同 QF 不需 ownership transfer
    VkBufferMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b.srcAccessMask = 0;  // acquire: srcAccessMask 必須 0
    b.dstAccessMask = dstAccess;
    b.srcQueueFamilyIndex = srcQueueFamily;
    b.dstQueueFamilyIndex = dstQueueFamily;
    b.buffer = buf;
    b.offset = 0;
    b.size = VK_WHOLE_SIZE;
    m_RtPfn.CmdPipelineBarrier(cmd, srcStage, dstStage,
        0, 0, nullptr, 1, &b, 0, nullptr);
}

// §J.3.e.2.i.27 (v1.4.89) — Record FRUC compute chain into compute QF cmpCmd.
// §J.3.e.2.i.28 (v1.4.90) — caller (renderFrameSw) 接路徑.
// §J.3.e.2.i.29 (v1.4.91) — caller (renderFrame, HW path) 也接路徑.
//
// 角色: 把 runFrucComputeChain 的 dispatch 序列 record 進 compute queue cmd
// buffer (m_ComputeCmdBuf[slot]), 開頭 acquire input buffer ownership
// (graphics → compute), 結尾 release output buffer ownership (compute →
// graphics). 兩個 caller (SW path renderFrameSw + HW path renderFrame) 都
// 在 partA 對稱 release input + partC 對稱 acquire outputs, 串
// m_ComputeTimelineSem 完成跨 QF 同步.
//
// 失敗時 demote m_FrucChainAsyncAvailable=false (永久禁用本 session async
// path), caller 應退回 single-cmd path. demote 時機:
//   - cmpCmd VK_NULL_HANDLE (alloc 失敗)
//   - QF 設定不對 (無 dedicated compute QF, 或 compute QF == graphics QF)
//   - vkBeginCommandBuffer / vkEndCommandBuffer 失敗
//   - runFrucComputeChain dispatch sequence 失敗
//
// Ownership transfer 範圍:
//   acquire (graphics → compute):
//     • m_SwFrucNv12Buf  — graphics QF 用 vkCmdCopyImageToBuffer 寫入 NV12,
//       compute QF chain Stage 0 (NV12→RGB) 讀.
//   release (compute → graphics):
//     • m_FrucInterpRgbBuf  — TRIPLE/DUAL interp slot 1 output, fragment
//       shader 後續 sample.
//     • m_FrucInterpRgbBuf2 — TRIPLE 第 2 interp slot output (2026-05-06 §B2),
//       fragment shader 後續 sample (TRIPLE only).
//     • m_FrucCurrRgbBuf    — §B-quality (d) real-frame render pass 也 sample
//       這個 buffer (m_RealCurrRgbDescSet bind it).
//
// Note: m_FrucPrevRgbBuf / m_FrucMvBuf / m_FrucMvHalfBuf / m_FrucMvQuarterBuf
// 等 chain intermediate buffers 只在 compute QF 內 access (graphics 不讀),
// 不需要 ownership transfer — compute QF first-use 即取得 ownership (Vulkan
// EXCLUSIVE buffer first access semantics; Stage 4 curr→prev copy 也在
// cmpCmd 同 QF 內完成).
bool VkFrucRenderer::recordFrucChainOnCompute(VkCommandBuffer cmpCmd,
                                                uint32_t width, uint32_t height,
                                                uint32_t slot,
                                                VkQueryPool timerPool,
                                                uint32_t    timerBase)
{
    if (!m_FrucChainAsyncAvailable) {
        return false;
    }
    if (cmpCmd == VK_NULL_HANDLE) {
        m_FrucChainAsyncAvailable = false;
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-FRUC-ASYNC] cmpCmd is VK_NULL_HANDLE — demote async path");
        return false;
    }
    if (m_ComputeQueueFamily == UINT32_MAX
        || m_ComputeQueueFamily == m_QueueFamily) {
        // 無 dedicated compute QF (single-QF GPU 或 alloc failure), 跨 QF 沒意義.
        m_FrucChainAsyncAvailable = false;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-FRUC-ASYNC] no dedicated compute QF (compute=%u graphics=%u) "
            "— demote async path",
            (unsigned)m_ComputeQueueFamily, (unsigned)m_QueueFamily);
        return false;
    }

    // Begin compute cmd buf (one-time submit, caller 已先 ResetCommandBuffer).
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_RtPfn.BeginCommandBuffer(cmpCmd, &bi) != VK_SUCCESS) {
        m_FrucChainAsyncAvailable = false;
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-FRUC-ASYNC] vkBeginCommandBuffer(cmpCmd) failed — demote");
        return false;
    }

    // §J.3.e.2.i.34 (v1.4.96) — optional cmpCmd internal GPU timestamp.
    // Caller (HW path) 可傳 timerPool + timerBase 寫 ts[base+0] = cmpCmd
    // TOP_OF_PIPE start (acquire ownership 之前) 跟 ts[base+1] = cmpCmd
    // BOTTOM_OF_PIPE end (release ownership 之後).  SW caller 預設 NULL pool
    // 不啟用.  cmpCmd 在 compute QF, 跟 graphics QF partA/partC 的 timestamp
    // 跨 QF 比較依賴 driver clock sync (typically OK on same physical GPU).
    auto getDevPaCT = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCmdWriteTimestamp_ct = (PFN_vkCmdWriteTimestamp)getDevPaCT(m_Device, "vkCmdWriteTimestamp");
    if (timerPool != VK_NULL_HANDLE && pfnCmdWriteTimestamp_ct) {
        pfnCmdWriteTimestamp_ct(cmpCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 timerPool, timerBase + 0);
    }

    // Acquire input ownership (graphics → compute).
    // graphics-side partA 必須對稱 release m_SwFrucNv12Buf (srcAccess=
    // TRANSFER_WRITE, srcStage=TRANSFER, dstStage=COMPUTE_SHADER) 才能對齊.
    acquireBufferOwnership(cmpCmd, m_SwFrucNv12Buf,
        m_QueueFamily, m_ComputeQueueFamily,
        VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    // Record the FRUC chain dispatches.  runFrucComputeChain 接受 generic
    // VkCommandBuffer, dispatches 在 cmpCmd 上 record 進 compute QF.
    // useNativeSrc=true 對應 m_SwFrucNv12Buf binding (而非 host-coherent
    // m_SwStagingBuffer), 跟 v1.4.86 useNativeDecode=true main-cmd path 一致.
    //
    // 已知限制 (v1.4.90 處理): runFrucComputeChain 內部 read previous
    // timestamps + write timestamps + 非 atomic m_FrucTimerSlot += 1, 若 main
    // path 同一幀也 call 會 race. 本 commit 不接路徑所以不踩; v1.4.90 接路徑
    // 時必須抽出 pure-dispatch helper 隔離 timer/dynamic-tier 邏輯.
    // §REVIEW-1203：告訴 runFrucComputeChain 這次錄在 compute queue（Stage 0 前的 barrier 不可帶 FRAGMENT stage）
    m_FrucChainRecordingOnCompute = true;
    const bool chainOk = runFrucComputeChain(cmpCmd, width, height,
                                             /*useNativeSrc*/true, slot);
    m_FrucChainRecordingOnCompute = false;
    if (!chainOk) {
        m_RtPfn.EndCommandBuffer(cmpCmd);
        m_FrucChainAsyncAvailable = false;
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-FRUC-ASYNC] runFrucComputeChain on cmpCmd failed — demote");
        return false;
    }

    // Release output ownership (compute → graphics).
    // graphics-side partC 必須對稱 acquire 這三個 buffer (dstAccess=
    // SHADER_READ, dstStage=FRAGMENT_SHADER) 才能對齊.
    releaseBufferOwnership(cmpCmd, m_FrucInterpRgbBuf,
        m_ComputeQueueFamily, m_QueueFamily,
        VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    releaseBufferOwnership(cmpCmd, m_FrucInterpRgbBuf2,
        m_ComputeQueueFamily, m_QueueFamily,
        VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    releaseBufferOwnership(cmpCmd, m_FrucCurrRgbBuf,
        m_ComputeQueueFamily, m_QueueFamily,
        VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

    // §J.3.e.2.i.34 (v1.4.96) — cmpCmd BOTTOM_OF_PIPE end timestamp.
    if (timerPool != VK_NULL_HANDLE && pfnCmdWriteTimestamp_ct) {
        pfnCmdWriteTimestamp_ct(cmpCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 timerPool, timerBase + 1);
    }

    if (m_RtPfn.EndCommandBuffer(cmpCmd) != VK_SUCCESS) {
        m_FrucChainAsyncAvailable = false;
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-FRUC-ASYNC] vkEndCommandBuffer(cmpCmd) failed — demote");
        return false;
    }
    return true;
}

// §J.3.e.2.i.37 (v1.4.99) — partC helpers shared by SW + HW
// frucChainAsync paths.  抽 ~150 lines duplicate from renderFrameSw v1.4.90
// / renderFrame v1.4.91+.

// Acquire compute → graphics ownership for interp_1 / interp_2 / curr buffers
// (對應 cmpCmd 內 recordFrucChainOnCompute releaseBufferOwnership at COMPUTE
// → FRAGMENT 層級).  m_FrucInterpRgbBuf 給 dual interp render pass sample,
// m_FrucInterpRgbBuf2 給 TRIPLE interp_2 render pass sample, m_FrucCurrRgbBuf
// 給 §B-quality (d) HW path useCrgbForReal real-frame render pass sample.
void VkFrucRenderer::recordFrucPartC_AcquireOutputs(VkCommandBuffer postCmd)
{
    acquireBufferOwnership(postCmd, m_FrucInterpRgbBuf,
        m_ComputeQueueFamily, m_QueueFamily,
        VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    acquireBufferOwnership(postCmd, m_FrucInterpRgbBuf2,
        m_ComputeQueueFamily, m_QueueFamily,
        VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    acquireBufferOwnership(postCmd, m_FrucCurrRgbBuf,
        m_ComputeQueueFamily, m_QueueFamily,
        VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

// Interp render pass on imgIdx with given descSet (sample m_FrucInterpRgbBuf
// or m_FrucInterpRgbBuf2 via descSet binding).  共用 m_InterpPipeline +
// m_InterpPipelineLayout; push const {srcW, srcH}.  drawOverlayInRenderPass
// 疊 overlay (跟 single-cmd 路徑一致).
//   Dual mode caller: imgIdx=imgIdxA, descSet=m_InterpDescSet (interp_1).
//   Triple mode caller (HW only): imgIdx=imgIdxC, descSet=m_InterpDescSet2
//                                  (interp_2 @ §B2 2026-05-06).
bool VkFrucRenderer::recordFrucPartC_InterpRenderPass(VkCommandBuffer postCmd,
                                                        uint32_t imgIdx,
                                                        VkDescriptorSet descSet,
                                                        int srcW, int srcH,
                                                        bool allowFast)
{
    VkClearValue clearVal = {};
    clearVal.color.float32[3] = 1.0f;

    auto getDevPaIRP = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCmdPushConst = (PFN_vkCmdPushConstants)getDevPaIRP(m_Device, "vkCmdPushConstants");

    VkRenderPassBeginInfo rpbi = {};
    rpbi.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass           = m_RenderPass;
    rpbi.framebuffer          = m_Framebuffers[imgIdx];
    rpbi.renderArea.extent    = m_SwapchainExtent;
    rpbi.clearValueCount      = 1;
    rpbi.pClearValues         = &clearVal;
    writeUpscaleTimestamp(postCmd, true);
    const int fastWhich = (descSet == m_InterpDescSet2) ? 1 : 0;
    const bool fastInterp = allowFast && dispatchFastUpscale(postCmd, fastWhich, srcW, srcH);
    m_RtPfn.CmdBeginRenderPass(postCmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    if (fastInterp) {
        drawFastUpscaleBlit(postCmd);
    } else {
        m_RtPfn.CmdBindPipeline(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
        m_RtPfn.CmdBindDescriptorSets(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      m_InterpPipelineLayout, 0,
                                      1, &descSet, 0, nullptr);
        struct { int srcW, srcH, upscaleMode, _pad; } pcInterp = { srcW, srcH, m_UpscaleMode, 0 };
        if (pfnCmdPushConst) {
            pfnCmdPushConst(postCmd, m_InterpPipelineLayout,
                             VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, sizeof(pcInterp), &pcInterp);
        }
        m_RtPfn.CmdDraw(postCmd, 3, 1, 0, 0);
    }
    writeUpscaleTimestamp(postCmd, false);  // §REVIEW-1203 #40：只量放大，不含 overlay（各路徑同一個定義）
    drawOverlayInRenderPass(postCmd);
    m_RtPfn.CmdEndRenderPass(postCmd);
    return fastInterp;
}

// Real-frame render pass on imgIdx.  useCrgbForReal=true (HW §B-quality (d)
// dual mode) 用 m_InterpPipeline + m_RealCurrRgbDescSet (sample
// m_FrucCurrRgbBuf, compute-NV12→RGB output); =false 用 m_GraphicsPipeline +
// m_SlotDescSet[slot] (sample vkf->img[0] / m_SwUploadImage via ycbcr sampler).
//   SW caller: useCrgbForReal=false 永遠 (SW path 沒 §B-quality (d) 路徑).
//   HW caller: useCrgbForReal 跟 useCrgbForReal var (env 控制) 一致.
// §VKFIX：allowFast＝這個週期補幀幀也走 compute。SW 的 compute chain 每幀都在
// cmpCmd 寫好並 release m_FrucCurrRgbBuf（AcquireOutputs 已接手），所以 SW 不必
// useCrgbForReal 也能讓真實幀走同一套 compute 放大；fragment 退路維持原樣。
bool VkFrucRenderer::recordFrucPartC_RealFrameRenderPass(VkCommandBuffer postCmd,
                                                           uint32_t imgIdx,
                                                           int srcW, int srcH,
                                                           bool useCrgbForReal,
                                                           uint32_t slot,
                                                           bool allowFast)
{
    VkClearValue clearVal = {};
    clearVal.color.float32[3] = 1.0f;

    VkRenderPassBeginInfo rpbi = {};
    rpbi.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass           = m_RenderPass;
    rpbi.framebuffer          = m_Framebuffers[imgIdx];
    rpbi.renderArea.offset    = { 0, 0 };
    rpbi.renderArea.extent    = m_SwapchainExtent;
    rpbi.clearValueCount      = 1;
    rpbi.pClearValues         = &clearVal;
    writeUpscaleTimestamp(postCmd, true);
    const bool fastReal = allowFast && dispatchFastUpscale(postCmd, 2, srcW, srcH);
    m_RtPfn.CmdBeginRenderPass(postCmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    if (fastReal) {
        drawFastUpscaleBlit(postCmd);
    } else if (useCrgbForReal) {
        auto getDevPaRF = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdPushConst = (PFN_vkCmdPushConstants)getDevPaRF(m_Device, "vkCmdPushConstants");

        m_RtPfn.CmdBindPipeline(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
        m_RtPfn.CmdBindDescriptorSets(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      m_InterpPipelineLayout, 0,
                                      1, &m_RealCurrRgbDescSet, 0, nullptr);
        struct { int srcW, srcH, upscaleMode, _pad; } pcReal = { srcW, srcH, m_UpscaleMode, 0 };
        if (pfnCmdPushConst) {
            pfnCmdPushConst(postCmd, m_InterpPipelineLayout,
                             VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, sizeof(pcReal), &pcReal);
        }
    } else {
        m_RtPfn.CmdBindPipeline(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_GraphicsPipeline);
        m_RtPfn.CmdBindDescriptorSets(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      m_GraphicsPipelineLayout, 0,
                                      1, &m_SlotDescSet[slot], 0, nullptr);
        if (m_FrameFns.CmdPushConstants) {
            struct { int srcW, srcH, upscaleMode, _pad; } pcReal = { srcW, srcH, m_UpscaleMode, 0 };
            m_FrameFns.CmdPushConstants(postCmd, m_GraphicsPipelineLayout,
                                        VK_SHADER_STAGE_FRAGMENT_BIT,
                                        0, sizeof(pcReal), &pcReal);
        }
    }
    if (!fastReal) {
        m_RtPfn.CmdDraw(postCmd, 3, 1, 0, 0);
    }
    writeUpscaleTimestamp(postCmd, false);  // §REVIEW-1203 #40：只量放大，不含 overlay（各路徑同一個定義）
    drawOverlayInRenderPass(postCmd);
    m_RtPfn.CmdEndRenderPass(postCmd);
    return fastReal;
}


// §J.3.e.2.i.4 — record FRUC compute chain into the existing renderFrame
// command buffer (we don't use a separate compute queue/cmdpool — runs on
// our universal graphics queue with explicit pipeline barriers).
//
// Push constant layouts (must match the GLSL shader expectations from
// PlVkRenderer):
//   ME     (24 bytes): vec2 invSize / int mvW / int mvH / int blockSize
//                       — but actually: int srcW,srcH,mvW,mvH,blockSize,frameNum
//   Median (16 bytes): int mvW,mvH,radius,reserved
//   Warp   (24 bytes): int srcW,srcH,mvW,mvH,blockSize,frameNum
bool VkFrucRenderer::runFrucComputeChain(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                          bool useNativeSrc, uint32_t slotIdx)
{
    if (!m_FrucReady) return false;

    // §J.3.e.2.i.44 (v1.4.108) — 一次性 NVOF startup state log (Phase A).
    // 讓「default flip 後 NVOF 有沒有實際啟動」一目了然.
    static std::atomic<bool> s_nvOfInitLogged{false};
    bool nvOfLogExp = false;
    if (s_nvOfInitLogged.compare_exchange_strong(nvOfLogExp, true)) {
        const bool wantedByUser = vkfrucWantNvOfFromUserOrEnv();
        const char* reason = m_NvOfReady ? "ACTIVE"
            : (!wantedByUser ? "disabled by user/env"
            : (m_OpticalFlowQueueFamily == UINT32_MAX ? "no NV optical flow queue family"
            : (!m_NvOfApiModule ? "nvofapi64.dll load failed"
            : "session init failed")));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-VKFRUC-NVOF-PROF] startup: %s (m_NvOfReady=%d wantedByUser=%d)",
            reason, (int)m_NvOfReady.load(), (int)wantedByUser);
        m_NvOfProfLastLog = std::chrono::steady_clock::now();
    }

    // §PERF-R3（2026-11-26）：每幀呼叫，改用 createLogicalDevice 查好的指標，不再每幀十次字串查表
    auto pfnCmdBindPipeline    = m_FrameFns.CmdBindPipeline;
    auto pfnCmdBindDescSets    = m_FrameFns.CmdBindDescriptorSets;
    auto pfnCmdPushConst       = m_FrameFns.CmdPushConstants;
    auto pfnCmdDispatch        = m_FrameFns.CmdDispatch;
    auto pfnCmdPipelineBarrier = m_FrameFns.CmdPipelineBarrier;
    auto pfnCmdCopyBuffer      = m_FrameFns.CmdCopyBuffer;
    auto pfnCmdResetQueryPool  = m_FrameFns.CmdResetQueryPool;
    auto pfnCmdWriteTimestamp  = m_FrameFns.CmdWriteTimestamp;
    auto pfnGetQueryPoolResults = m_FrameFns.GetQueryPoolResults;
    if (!pfnCmdBindPipeline || !pfnCmdBindDescSets || !pfnCmdPushConst
        || !pfnCmdDispatch || !pfnCmdPipelineBarrier || !pfnCmdCopyBuffer) return false;

    // §J.3.e.2.i.21 (v1.4.83) — Env gate VIPLE_VKFRUC_FRUC_LEVEL 控制補幀層級.
    // 解碼延遲 vs 視覺品質 trade-off knob.
    //   0: v1.4.74 行為 (只 spatial gradient fade)
    //   1: v1.4.76 行為 (+ temporal coherence)
    //   2: v1.4.80 行為 (+ bidirectional ME + occlusion mask)
    //   3: v1.4.81 行為 (+ 4×4 adaptive ME) — v1.4.83 預設
    //   4: v1.4.82 行為 (+ 半像素 subpix; v1.4.83 已撤, 預留 enum)
    static const int s_FrucLevel =
        qEnvironmentVariableIsSet("VIPLE_VKFRUC_FRUC_LEVEL")
            ? qEnvironmentVariableIntValue("VIPLE_VKFRUC_FRUC_LEVEL") : 3;
    // §J.3.e.2.i.41 (v1.4.105) — chain_level autotier 二次降階.
    // s_FrucLevel 是 env-var 上限; m_EffectiveChainLevel 是 runtime-dynamic
    // 值 (autotier 會在 chain mean 持續過高時往下降, 反向 recover).
    // First-frame init: sentinel <0 → 從 s_FrucLevel 套.
    if (m_EffectiveChainLevel.load(std::memory_order_relaxed) < 0) {
        m_InitialChainLevel = s_FrucLevel;
        m_EffectiveChainLevel.store(s_FrucLevel, std::memory_order_relaxed);
    }
    const int currentChainLevel = m_EffectiveChainLevel.load(std::memory_order_relaxed);
    const bool levelHasTemporal = (currentChainLevel >= 1);
    const bool levelHasBackward = (currentChainLevel >= 2);
    const bool levelHasFine4x4  = (currentChainLevel >= 3);

    // §J.3.e.2.i.6 / §J.3.g v2 — read PREVIOUS pass's 6 timestamps for THIS
    // slot (fence wait at start of renderFrameSw guarantees GPU finished),
    // compute 5 stage deltas + total, accumulate.  Skip on first iteration
    // when not yet armed.
    const uint32_t timerSlot = m_FrucTimerSlot;
    const uint32_t timerBase = timerSlot * 6;
    if (m_FrucTimerPool && pfnGetQueryPoolResults && pfnCmdResetQueryPool
        && pfnCmdWriteTimestamp && m_FrucTimerArmed[timerSlot]) {
        uint64_t ts[6] = {};
        VkResult qr = pfnGetQueryPoolResults(m_Device, m_FrucTimerPool,
            timerBase, 6, sizeof(ts), ts, sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT);
        // ts[5] >= ts[0] is the only sanity check we need; intermediate
        // stages may be equal on some drivers when stage compresses to
        // ~0 ticks (e.g. Median copy on small mvBuf), and that's still
        // a valid measurement — record 0us for that stage.
        if (qr == VK_SUCCESS && ts[5] >= ts[0]) {
            double ns2us = m_FrucTimerNsPerTick / 1000.0;
            for (int i = 0; i < kFrucStageCount; ++i) {
                uint64_t d = (ts[i + 1] >= ts[i]) ? (ts[i + 1] - ts[i]) : 0;
                m_FrucGpuStageUsAccum[i] += (double)d * ns2us;
            }
            double thisFrameChainUs = (double)(ts[5] - ts[0]) * ns2us;
            m_FrucGpuUsAccum += thisFrameChainUs;
            m_FrucGpuUsCount++;

            const double thisFrameChainMs = thisFrameChainUs / 1000.0;
            if (m_SrvAssistActive) {
                const double thisWarpMs = (ts[4] >= ts[3]) ? ((double)(ts[4] - ts[3]) * ns2us / 1000.0) : 0.0;
                const double thisChainMs = thisFrameChainMs;
                m_SrvLastWarpMs = m_SrvLastWarpMs == 0.0 ? thisWarpMs : (0.2 * thisWarpMs + 0.8 * m_SrvLastWarpMs);
                m_SrvLastChainMs = m_SrvLastChainMs == 0.0 ? thisChainMs : (0.2 * thisChainMs + 0.8 * m_SrvLastChainMs);
                FlatMv::stats().gpuUsX100.store((uint32_t)(m_SrvLastWarpMs * 100.0), std::memory_order_relaxed);
                FlatMv::noteFrucGpuMs(m_SrvLastWarpMs);
            }

            // §J.3.e.2.i.22 (v1.4.84) — 動態 TRIPLE/DUAL 降階偵測.
            // 把這幀 chain time 寫進 60-frame ring, 算 mean.
            // env VIPLE_VKFRUC_DYNAMIC_TIER:
            //   0 = 完全關閉 (m_DynamicDualDowngrade 鎖在 false)
            //   1 = 自動 (預設)
            //   2 = 強制 DUAL (m_DynamicDualDowngrade 鎖在 true, debug)
            recordChainSampleMs(thisFrameChainMs, !m_SrvAssistActive);

            // §J.3.e.2.i.44 (v1.4.108) — NVOF chain mean tracking (Phase A).
            // 用 m_NvOfReady 近似這幀是否走 NVOF (useNvOf 是 local bool 在
            // line ~8745 才 compute, 但 m_NvOfReady 是 useNvOf 的 dominant
            // condition; session 初期 1-2 幀差異可接受).
            if (m_NvOfReady) {
                m_NvOfProfChainMsAccum += thisFrameChainMs;
                m_NvOfProfChainSamples++;
            }

            // §J.3.e.2.i.60 (v1.4.127) — unified Vulkan FRUC autotier transition.
            // 讀 chain_mean / chainBusy / NVOF fails, decide tier transition.
            // 跟既有 4 條獨立 autotier 分支並存 (DUAL↔TRIPLE / chain_lv / ASYNC↔SYNC /
            // NVOF demote) — incremental migration, 兩者目前都會跑.
            // 之後階段會把舊分支移除, 全部由此單一 state machine 接管.
            if (!m_SrvAssistActive) {
                runAutotierTransition();
            }

            static const int s_DynamicTierMode =
                qEnvironmentVariableIsSet("VIPLE_VKFRUC_DYNAMIC_TIER")
                    ? qEnvironmentVariableIntValue("VIPLE_VKFRUC_DYNAMIC_TIER") : 1;
            // §J.3.e.2.i.42 (v1.4.106) — anti-thrash tunables.
            // _COOLDOWN_MS=0 退回 v1.4.105 行為 (沒 cool-down).
            // _UPGRADE_FRAMES=60 退回 v1.4.105 行為 (1s 升回 window).
            static const int s_CooldownMs =
                qEnvironmentVariableIsSet("VIPLE_VKFRUC_AUTOTIER_COOLDOWN_MS")
                    ? qEnvironmentVariableIntValue("VIPLE_VKFRUC_AUTOTIER_COOLDOWN_MS") : 30000;
            static const int s_UpgradeFrames =
                qEnvironmentVariableIsSet("VIPLE_VKFRUC_AUTOTIER_UPGRADE_FRAMES")
                    ? qEnvironmentVariableIntValue("VIPLE_VKFRUC_AUTOTIER_UPGRADE_FRAMES") : 300;
            if (m_SrvAssistActive) {
                m_DynamicDualDowngrade.store(false);
            } else if (s_DynamicTierMode == 2) {
                // 強制 DUAL (debug). 不 stamp m_LastDowngradeTime — 避免
                // debug 強制污染 cool-down 狀態.
                m_DynamicDualDowngrade.store(true);
            } else if (s_DynamicTierMode == 1 && m_ChainMeanMsRingFilled >= kChainRingSize) {
                double sum = 0.0;
                for (int i = 0; i < kChainRingSize; ++i) sum += m_ChainMeanMsRing[i];
                double meanMs = sum / kChainRingSize;
                const bool currentlyDowngraded = m_DynamicDualDowngrade.load();

                // §J.3.e.2.i.42 (v1.4.106) — shared cool-down 計算.
                // True-idle bypass: mean<1ms 連 600 frame (10s 真實 desktop
                // idle) 視為 alt-tab 場景, 跳 cool-down 直接升回 (level 1 vs 3
                // 視覺無差但避免 user「卡住低品質」不適感).
                const auto now = std::chrono::steady_clock::now();
                const auto sinceDowngradeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - m_LastDowngradeTime).count();
                if (meanMs < 1.0) {
                    if (m_FramesBelowIdleThreshold < 600) m_FramesBelowIdleThreshold++;
                } else {
                    m_FramesBelowIdleThreshold = 0;
                }
                const bool inCooldown = sinceDowngradeMs < s_CooldownMs
                                        && m_FramesBelowIdleThreshold < 600;

                if (meanMs > 5.0 && !currentlyDowngraded) {
                    if (++m_FramesAboveThreshold >= 30) {
                        m_DynamicDualDowngrade.store(true);
                        m_LastDowngradeTime = now;   // shared cool-down stamp
                        m_FramesAboveThreshold = 0;
                        m_FramesBelowThreshold = 0;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-AUTOTIER] TRIPLE → DUAL (chain mean=%.2fms > 5ms 連續 30 幀)",
                            meanMs);
                    }
                } else if (meanMs < 3.0 && currentlyDowngraded
                           && currentChainLevel >= m_InitialChainLevel
                           && !inCooldown) {
                    // 升回 TRIPLE 條件: chain level 已經回到 env-var 上限 (代表
                    // chain compute 不是負擔), mean < 3ms 連 s_UpgradeFrames
                    // 幀 (v1.4.106: 300 ≈ 5s), 且 cool-down 已過.
                    if (++m_FramesBelowThreshold >= s_UpgradeFrames) {
                        m_DynamicDualDowngrade.store(false);
                        m_FramesAboveThreshold = 0;
                        m_FramesBelowThreshold = 0;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-AUTOTIER] DUAL → TRIPLE (chain mean=%.2fms < 3ms 連續 %d 幀)",
                            meanMs, s_UpgradeFrames);
                    }
                } else {
                    // 反向計數 reset (避免遠端 spike 累積太久觸發誤切)
                    if (meanMs <= 5.0) m_FramesAboveThreshold = 0;
                    if (meanMs >= 3.0) m_FramesBelowThreshold = 0;
                }

                // §J.3.e.2.i.41 (v1.4.105) — chain_level autotier 二次降階.
                // 已經 DUAL 還是 chain compute 過重 (mean > 8ms 連 30 幀) →
                // 把 effective chain_level 從 3→2→1, 卸 Phase B 4×4 ME /
                // bidirectional ME 等重活. 反向: mean < 2.5ms 連 s_UpgradeFrames
                // 幀升回. 只在 DUAL 期間 active (避免 TRIPLE 期間 chain level
                // 降跟 TRIPLE→DUAL 同時觸發, 抖動太快).
                // v1.4.106: skip-level — level 3 + mean > 10ms 直接 3→1
                // 跳過 level 2 (level 2 only 省 20-30%, 寧可一次到位).
                // v1.4.106: upgrade 加 cool-down guard + 300 frame window.
                if (currentlyDowngraded) {
                    if (meanMs > 8.0 && currentChainLevel > 1) {
                        if (++m_FramesAboveChainLevelThresh >= 30) {
                            const bool skipLevel =
                                (currentChainLevel == 3 && meanMs > 10.0);
                            int newLevel = skipLevel ? 1 : (currentChainLevel - 1);
                            m_EffectiveChainLevel.store(newLevel, std::memory_order_relaxed);
                            m_LastDowngradeTime = now;   // shared cool-down stamp
                            m_FramesAboveChainLevelThresh = 0;
                            m_FramesBelowChainLevelThresh = 0;
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC-AUTOTIER] chain_level %d → %d "
                                "(chain mean=%.2fms > 8ms 連續 30 幀, in DUAL%s)",
                                currentChainLevel, newLevel, meanMs,
                                skipLevel ? ", skip-to-1" : "");
                        }
                    } else if (meanMs < 2.5 && currentChainLevel < m_InitialChainLevel
                               && !inCooldown) {
                        if (++m_FramesBelowChainLevelThresh >= s_UpgradeFrames) {
                            int newLevel = currentChainLevel + 1;
                            m_EffectiveChainLevel.store(newLevel, std::memory_order_relaxed);
                            m_FramesAboveChainLevelThresh = 0;
                            m_FramesBelowChainLevelThresh = 0;
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC-AUTOTIER] chain_level %d → %d "
                                "(chain mean=%.2fms < 2.5ms 連續 %d 幀)",
                                currentChainLevel, newLevel, meanMs, s_UpgradeFrames);
                        }
                    } else {
                        if (meanMs <= 8.0) m_FramesAboveChainLevelThresh = 0;
                        if (meanMs >= 2.5) m_FramesBelowChainLevelThresh = 0;
                    }
                }
            } else if (s_DynamicTierMode == 0) {
                m_DynamicDualDowngrade.store(false);
            }

            // §J.3.e.2.i.45 (v1.4.109) — handoff-aware sync fallback re-enable.
            // §J.3.e.2.i.56 (v1.4.121) — metric 改 chainBusy 但 re-enable 邏輯不變.
            // sync 模式期間 chainBusy 沒被量到 (async PROF block 跳過), 用 30s
            // 共用 cool-down 一過就 flip 回 async; 若 chain 仍重 (heavy compute /
            // 低 clock / GPU 滿載), 30 frame 內 chainBusy 偵測會再 demote 回 sync.
            //
            // §R2-θ-spam (本次 review 補強): 加 tier-aware guard.  §J.3.e.2.i.60
            // (v1.4.130) 之後 tier 變成 authoritative source — line 2415 每幀
            // store(!cfgSync.useAsync) 強制 align TempDisabled 跟 tier 設定.
            // 沒這個 guard 的話, T0 tier (useAsync=false) 下 line 2415 每幀
            // store(true), 而這段 cool-down recovery 每幀看到 true → store(false)
            // → SDL_LogInfo, 形成每幀 spam log 死循環 (v1.4.157 一個 session
            // 噴 786 次 ASYNC log).  改成只在 tier 允許 async 時才嘗試 recovery:
            // T0 → line 2415 鎖 sync, 此 block 整段跳過, 不再 toggle TempDisabled.
            // T1+ → 行為跟舊版相同 (chain busy 偵測 demote, cool-down 30s 後 re-enable).
            const auto cfgRecov = tierConfig(
                (VkFrucTier)m_CurrentTier.load(std::memory_order_relaxed));
            if (cfgRecov.useAsync && m_FrucChainAsyncTempDisabled.load(std::memory_order_relaxed)) {
                const auto nowFca = std::chrono::steady_clock::now();
                const auto sinceDgMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    nowFca - m_LastDowngradeTime).count();
                if (sinceDgMs >= 30000) {
                    m_FrucChainAsyncTempDisabled.store(false, std::memory_order_relaxed);
                    m_HandoffMsRingFilled = 0;            // fresh measurement window
                    m_FramesAboveHandoffThresh = 0;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-AUTOTIER] frucChainAsync → ASYNC "
                        "(cool-down 30s 過, 試 async; 若 chain 仍重, 30 frame "
                        "內 chainBusy 偵測會再 demote)");
                }
            }

            // §J.3.e.2.i.44 (v1.4.108) — NVOF 穩定度 60s window flush log.
            // 條件: 有 NVOF activity (dispatches 或 fails > 0) 才印, 避免
            // block-match-only session log spam.  reset 累加器後重新計時.
            const auto nowProf = std::chrono::steady_clock::now();
            const auto elapsedSec = std::chrono::duration_cast<std::chrono::seconds>(
                nowProf - m_NvOfProfLastLog).count();
            // §J.3.e.2.i.53 (v1.4.118) — atomic exchange(0) reads + resets
            // 同時 (worker thread 可能正在 increment). Captures snapshot.
            const uint64_t snapDispatch = m_NvOfProfDispatchCount.load(std::memory_order_relaxed);
            const uint64_t snapFail     = m_NvOfProfFailCount.load(std::memory_order_relaxed);
            // §J.3.e.2.i.54 (v1.4.119) — drop counter snapshot.
            const uint64_t snapDrop     = m_NvOfProfDroppedCount.load(std::memory_order_relaxed);
            if (elapsedSec >= 60 && (snapDispatch + snapFail + snapDrop) > 0) {
                // Reset (worker may increment between load and store; minor undercount OK)
                m_NvOfProfDispatchCount.fetch_sub(snapDispatch, std::memory_order_relaxed);
                m_NvOfProfFailCount.fetch_sub(snapFail, std::memory_order_relaxed);
                m_NvOfProfDroppedCount.fetch_sub(snapDrop, std::memory_order_relaxed);
                const uint64_t total = snapDispatch + snapFail;
                const double failPct = total > 0
                    ? 100.0 * (double)snapFail / (double)total : 0.0;
                // §J.3.e.2.i.54 (v1.4.119) — drop ratio = dropped / (dispatches + drops).
                // 高 drop% → SDK CPU 跟不上 render rate, NVOF 實效率 = 1 - drop%.
                const uint64_t attempts = snapDispatch + snapFail + snapDrop;
                const double dropPct = attempts > 0
                    ? 100.0 * (double)snapDrop / (double)attempts : 0.0;
                const double meanChainMs = m_NvOfProfChainSamples
                    ? m_NvOfProfChainMsAccum / (double)m_NvOfProfChainSamples : 0.0;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF-PROF] period=%llds dispatches=%llu fails=%llu (%.2f%%) "
                    "dropped=%llu (%.2f%% busy-skip, v1.4.119 bounded-queue) "
                    "chain_mean=%.2fms samples=%llu ready=%d grid=%u",
                    (long long)elapsedSec, (unsigned long long)snapDispatch,
                    (unsigned long long)snapFail, failPct,
                    (unsigned long long)snapDrop, dropPct,
                    meanChainMs, (unsigned long long)m_NvOfProfChainSamples,
                    (int)m_NvOfReady.load(), m_NvOfGridSize);
                m_NvOfProfChainMsAccum = 0.0;
                m_NvOfProfChainSamples = 0;
                m_NvOfProfLastLog = nowProf;
            }
        }
    }
    // Reset 6 queries for this slot before re-using.
    if (m_FrucTimerPool && pfnCmdResetQueryPool) {
        pfnCmdResetQueryPool(cmd, m_FrucTimerPool, timerBase, 6);
    }
    m_FrucTimerSlot = (m_FrucTimerSlot + 1) % kFrucFramesInFlight;

    const uint32_t mvW = m_FrucMvWidth;
    const uint32_t mvH = m_FrucMvHeight;
    const uint32_t BLOCK_SIZE = 8;  // §B-quality (b) reverted — block 16 在純水平 motion 引入強烈 Y 軸抖動
    const uint32_t MEDIAN_RADIUS = 1;
    const uint32_t frameNum = (uint32_t)(m_FrucFrameCount++);

    auto bufBarrier = [&](VkBuffer b,
                          VkPipelineStageFlags srcStage,
                          VkPipelineStageFlags dstStage,
                          VkAccessFlags srcAcc, VkAccessFlags dstAcc) {
        VkBufferMemoryBarrier bmb = {};
        bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bmb.srcAccessMask = srcAcc;
        bmb.dstAccessMask = dstAcc;
        bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.buffer = b;
        bmb.offset = 0;
        bmb.size = VK_WHOLE_SIZE;
        pfnCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 1, &bmb, 0, nullptr);
    };
    auto computeBufBarrier = [&](VkBuffer b) {
        bufBarrier(b,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    };

    // §J.3.e.2.i.6 / §J.3.g v2 — write chain_start timestamp (ts[0])
    // BEFORE first dispatch.  Intermediate timestamps follow each stage's
    // bufBarrier, the chain end timestamp goes after the curr→prev copy
    // barrier (see end of function).
    if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
        pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             m_FrucTimerPool, timerBase + 0);
    }

    // ---- Stage 0 (i.4.1): NV12 → planar fp32 RGB ----
    // Reads NV12 source → writes m_FrucCurrRgbBuf.
    //
    // §J.3.e.2.i.8 Phase 2.5 (FIXES the v1.3.275 KNOWN LIMITATION):
    //   When useNativeSrc=true, binding 0 of this pipeline points at
    //   m_SwFrucNv12Buf (gpu-only NV12 mirror of m_SwUploadImage, populated
    //   by graphics-queue vkCmdCopyImageToBuffer at the start of
    //   renderFrameSw's cmd buf, after a TRANSFER-stage timeline-sem wait
    //   on decode-queue completion).  When useNativeSrc=false, binding 0
    //   stays on m_SwStagingBuffer (FFmpeg's host-coherent memcpy buffer).
    //   Both descriptor sets share m_FrucNv12RgbDsl; only binding 0 differs.
    //   This keeps FRUC's interpolation source identical to the real-frame
    //   sample source, eliminating the dual-present source asymmetry that
    //   produced 3-4 Hz blur/sharp flicker.
    // §REVIEW-1203（VKFIX 驗證）：WAR／WAW——上一幀（可能還在同一個 queue 上執行、不同 slot）
    // 的真實幀 compute 放大（dispatchFastUpscale 讀 m_FrucCurrRgbBuf）、fragment 取樣與
    // curr→prev copy 都要先結束，Stage 0 才能覆寫。與 recordNv12ToCurrRgbOnly 的 pre barrier 相同。
    {
        VkBufferMemoryBarrier preCurr = {};
        preCurr.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        preCurr.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                              | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        preCurr.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        preCurr.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCurr.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCurr.buffer = m_FrucCurrRgbBuf;
        preCurr.offset = 0;
        preCurr.size = VK_WHOLE_SIZE;
        // compute queue（recordFrucChainOnCompute）不支援 FRAGMENT stage；那裡和 graphics 之間
        // 本來就靠 timeline semaphore 排序，只需要 compute queue 內部的 WAR。
        const VkPipelineStageFlags preSrc = m_FrucChainRecordingOnCompute
            ? (VkPipelineStageFlags)(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
            : (VkPipelineStageFlags)(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                     | VK_PIPELINE_STAGE_TRANSFER_BIT);
        pfnCmdPipelineBarrier(cmd, preSrc, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 1, &preCurr, 0, nullptr);
    }
    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNv12RgbPipeline);
    VkDescriptorSet nv12RgbDescSet = useNativeSrc ? m_FrucNv12RgbDescSetNative
                                                  : m_FrucNv12RgbDescSet;
    pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNv12RgbPipeLay,
                       0, 1, &nv12RgbDescSet, 0, nullptr);
    {
        struct { int w, h, uvByteOffset, _pad; } pcN = {
            (int)width, (int)height, (int)(width * height), 0
        };
        pfnCmdPushConst(cmd, m_FrucNv12RgbPipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcN), &pcN);
    }
    pfnCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
    computeBufBarrier(m_FrucCurrRgbBuf);
    // §J.3.g v2 ts[1] — after NV12→RGB barrier
    if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
        pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             m_FrucTimerPool, timerBase + 1);
    }

    // §FLAT-FRUC-SRV（2026-12-01）：server 協力補幀——跳過 ME / Median / RIFE / NVOF，
    // 直接以 server 送來的動態向量做位移＋混合。
    bool srvHandled = false;
    if (m_SrvAssistActive && m_SrvWarpPipeline != VK_NULL_HANDLE &&
        slotIdx < kFrucFramesInFlight && m_SrvWarpDescSet[slotIdx] != VK_NULL_HANDLE) {
        if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
            pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 m_FrucTimerPool, timerBase + 2);
            pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 m_FrucTimerPool, timerBase + 3);
        }
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_SrvWarpPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_SrvWarpPipeLay,
                           0, 1, &m_SrvWarpDescSet[slotIdx], 0, nullptr);
        const bool firstInterpDirect = (frameNum == 0 && !m_SrvExtrap);
        // §REVIEW-1203 #4：與 shader 的 push constant 同順序（t、sigma 在前，vec2 gridCell 在 offset 24）
        struct {
            uint32_t width, height, gridW, gridH;
            float    t, sigma;
            float    gridCell[2];
            uint32_t mode;
        } pcSrv = {
            (uint32_t)width, (uint32_t)height,
            (uint32_t)m_SrvCurGridW, (uint32_t)m_SrvCurGridH,
            firstInterpDirect ? 0.0f : 0.5f,
            0.05f,
            { m_SrvCurCellPx, m_SrvCurCellPxY },
            m_SrvRepeat ? (uint32_t)m_SrvRepeat
                        : ((m_SrvExtrap || firstInterpDirect) ? SrvWarp::kModeExtrap : SrvWarp::kModeInterp)
        };
        static_assert(sizeof(pcSrv) == 36, "SrvAssistWarp push constant size must match buildPipeline");
        pfnCmdPushConst(cmd, m_SrvWarpPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                        0, sizeof(pcSrv), &pcSrv);
        pfnCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
        computeBufBarrier(m_FrucInterpRgbBuf);
        if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
            pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 m_FrucTimerPool, timerBase + 4);
        }
        srvHandled = true;
    }

    if (!srvHandled) {
    // §J.3.e.X Path β.2 — RIFE inference replaces ME→median→warp.  Runs in
    // place of stages 1+2+3 when m_RifeNativeReady; failure falls through
    // to the existing block-match path (so RIFE init issues never crater
    // the chain).  Stage 4 (curr→prev copy) still runs at the bottom of
    // this function.
    bool rifeHandled = false;
    if (m_RifeNativeReady) {
        if (runRifeNativeStage(cmd, width, height, slotIdx)) {
            rifeHandled = true;
            // β.4 timing — runRifeNativeStage writes ts[2..4] internally
            // at meaningful points (down / RIFE / up).  [VIPLE-VKFRUC-GPU-PROF]
            // labels are nv12rgb / me / median / warp / copy: when β path
            // is active interpret as nv12rgb / DOWN / RIFE / UP / copy.
            static std::atomic<bool> s_rifeChainLogged{false};
            bool exp = false;
            if (s_rifeChainLogged.compare_exchange_strong(exp, true)) {
                auto lt = m_RifeNative->lastTiming();
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-RIFE-β] chain swap active — RIFE replaces "
                    "ME/median/warp (last: seed=%.1fms record=%.1fms gpuWait=%.1fms "
                    "readback=%.1fms; β.2 GPU-resident path = no readback)",
                    lt.seedMs, lt.recordMs, lt.gpuWaitMs, lt.readbackMs);
            }
        } else {
            // First-frame failure (e.g. model shape mismatch at this dim)
            // → permanently disable RIFE for this session to stop log spam
            // and avoid wasted dispatch attempts.  Block-match takes over
            // for subsequent frames.
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-RIFE-β] runRifeNativeStage failed at frame#%llu "
                "— DISABLING Path β for this session, ME/median/warp takes "
                "over (likely model shape mismatch; try smaller "
                "VIPLE_VKFRUC_RIFE_INFER_DIM)",
                (unsigned long long)m_FrucFrameCount);
            m_RifeNativeReady = false;
            m_RifeNativeFailed = true;  // §REVIEW-1104：讓 tier 同步不要再打開
        }
    }

    if (!rifeHandled) {
    // §B-NVOF Phase 4d 2026-05-06 — when NV optical flow chain is ready and
    // we have at least 1 prior OF execute (m_NvOfTimeline.everHandedOff()), replace
    // block-matching Stage 1+2 with HW OF result consumption:
    //   1) vkCmdCopyImageToBuffer m_NvOfFlowImage → m_NvOfFlowStaging
    //   2) format converter compute (SFIXED5 → Q1 + 2×2 average) writes
    //      Q1 int2 to m_FrucMvFilteredBuf — same buffer Stage 2 (median)
    //      writes, so Stage 3 warp consumes unchanged.
    // Note: the flow data is from the PREVIOUS frame's OF execute (1-frame
    // async lag, kicked off after main submit).  CPU vkWaitSemaphores at
    // end of last frame ensures m_NvOfFlowImage is stable before this read.
    const bool useNvOf = m_NvOfReady
        && m_FrucNvOfConvertPipeline != VK_NULL_HANDLE
        && m_FrucNvOfConvertDescSet  != VK_NULL_HANDLE
        && m_NvOfTimeline.everHandedOff();

    if (useNvOf) {
        const uint32_t flowW = width  / m_NvOfGridSize;
        const uint32_t flowH = height / m_NvOfGridSize;

        // §J.3.e.2.i.48 (v1.4.112) — ping-pong: chain 讀 m_NvOfFlowImagePrev
        // (上一幀 NVOF 寫的, 已 done), 本幀 NVOF 寫 m_NvOfFlowImage (不同 image,
        // v1.4.113 early-kickoff 啟用後 不會跟 chain READ 競爭).
        // Image layout: SDK leaves m_NvOfFlowImagePrev in GENERAL after exec
        // (most NV drivers); transition GENERAL → TRANSFER_SRC for the copy.
        VkImageMemoryBarrier flowToSrc = {};
        flowToSrc.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        flowToSrc.srcAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;  // OF write
        flowToSrc.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        flowToSrc.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
        flowToSrc.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        flowToSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        flowToSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        flowToSrc.image               = m_NvOfFlowImagePrev;
        flowToSrc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        flowToSrc.subresourceRange.levelCount = 1;
        flowToSrc.subresourceRange.layerCount = 1;
        pfnCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &flowToSrc);

        // Copy flow image → staging buffer (4 bytes per pixel = R16G16).
        // §PERF-R3（2026-11-26）：NVOF 開著時每幀走這裡，改用 createLogicalDevice 查好的指標
        auto pfnCmdCopyImageToBuffer = m_FrameFns.CmdCopyImageToBuffer;
        if (pfnCmdCopyImageToBuffer) {
            VkBufferImageCopy reg = {};
            reg.bufferOffset      = 0;
            reg.bufferRowLength   = flowW;
            reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            reg.imageSubresource.layerCount = 1;
            reg.imageExtent       = { flowW, flowH, 1 };
            pfnCmdCopyImageToBuffer(cmd, m_NvOfFlowImagePrev,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                m_NvOfFlowStaging, 1, &reg);
        }

        // Image back to GENERAL for next OF execute write.
        VkImageMemoryBarrier flowToGeneral = flowToSrc;
        flowToGeneral.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        flowToGeneral.dstAccessMask = 0;
        flowToGeneral.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        flowToGeneral.newLayout     = VK_IMAGE_LAYOUT_GENERAL;
        pfnCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, nullptr, 0, nullptr, 1, &flowToGeneral);

        // Staging buffer TRANSFER_WRITE → SHADER_READ for converter.
        VkBufferMemoryBarrier stagingBar = {};
        stagingBar.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        stagingBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        stagingBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        stagingBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        stagingBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        stagingBar.buffer = m_NvOfFlowStaging;
        stagingBar.size   = VK_WHOLE_SIZE;
        pfnCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 1, &stagingBar, 0, nullptr);

        // Dispatch converter compute: read staging, write Q1 to mv_filtered.
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNvOfConvertPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNvOfConvertPipeLay,
                           0, 1, &m_FrucNvOfConvertDescSet, 0, nullptr);
        {
            struct { uint32_t flowW, flowH, mvW, mvH; } pcConv = {
                flowW, flowH, mvW, mvH
            };
            pfnCmdPushConst(cmd, m_FrucNvOfConvertPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(pcConv), &pcConv);
        }
        pfnCmdDispatch(cmd, (mvW + 7) / 8, (mvH + 7) / 8, 1);
        computeBufBarrier(m_FrucMvFilteredBuf);

        // Both ts[2] and ts[3] still need to be written so per-stage timing
        // in [VIPLE-VKFRUC-GPU-PROF] remains valid (stage 1 & 2 deltas will
        // be 0 / converter time, but at least timestamps stay coherent).
        if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
            pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 m_FrucTimerPool, timerBase + 2);
            pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 m_FrucTimerPool, timerBase + 3);
        }
        static std::atomic<bool> s_nvofChainLogged{false};
        bool exp = false;
        if (s_nvofChainLogged.compare_exchange_strong(exp, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] chain consumes HW OF flow this frame "
                        "(flowDims=%ux%u → mv=%ux%u via %ux%u avg + SFIXED5→Q1)",
                        flowW, flowH, mvW, mvH, flowW / mvW, flowH / mvH);
        }
    } else {
    // ---- Stage 0b: Pyramid ½ downscale + ½ res ME (§J.3.e.2.i.23, v1.4.85) ----
    // §J.3.e.2.i.43 (v1.4.107) — Pyramid 改 gate 在「有 ME 工作」(level>=1),
    // 不再只綁 levelHasFine4x4. 原 v1.4.83 假設「低 level chain 也輕」在
    // PixArk 等開放世界 game content 證偽 — 沒 pyramid 時 ME 做 1× res
    // full search (9×9 → 33×33 candidates/block) chain 30-50ms; 加 pyramid
    // 後降回 ~3-5ms. v1.4.106 autotier cool-down 把 chain stick 在 level 1
    // 30s+ 暴露此 bug → 大量 networkDropped. Pyramid 對 forward ME 的
    // chain-saving 在所有有 ME 的 level 都有效.
    // env VIPLE_VKFRUC_PYRAMID=0 完全關閉 pyramid (debug).
    static const int s_PyramidEnabled =
        qEnvironmentVariableIsSet("VIPLE_VKFRUC_PYRAMID")
            ? qEnvironmentVariableIntValue("VIPLE_VKFRUC_PYRAMID") : 1;
    const bool usePyramid = (s_PyramidEnabled != 0) && (currentChainLevel >= 1);
    if (usePyramid) {
        // §J.3.e.2.i.23 Stage 0b.1: downscale prev RGB → halfPrev
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucDownscaleHalfPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucDownscaleHalfPipeLay,
                           0, 1, &m_FrucDownscaleHalfPrevDescSet, 0, nullptr);
        {
            struct {
                uint32_t inWidth, inHeight, outWidth, outHeight;
            } pcDs = { (uint32_t)width, (uint32_t)height, (uint32_t)(width / 2), (uint32_t)(height / 2) };
            pfnCmdPushConst(cmd, m_FrucDownscaleHalfPipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcDs), &pcDs);
        }
        pfnCmdDispatch(cmd, (width / 2 + 7) / 8, (height / 2 + 7) / 8, 1);
        computeBufBarrier(m_FrucPrevRgbHalfBuf);

        // §J.3.e.2.i.23 Stage 0b.2: downscale curr RGB → halfCurr (reuse same pipeline)
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucDownscaleHalfPipeLay,
                           0, 1, &m_FrucDownscaleHalfCurrDescSet, 0, nullptr);
        {
            struct {
                uint32_t inWidth, inHeight, outWidth, outHeight;
            } pcDs = { (uint32_t)width, (uint32_t)height, (uint32_t)(width / 2), (uint32_t)(height / 2) };
            pfnCmdPushConst(cmd, m_FrucDownscaleHalfPipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcDs), &pcDs);
        }
        pfnCmdDispatch(cmd, (width / 2 + 7) / 8, (height / 2 + 7) / 8, 1);
        computeBufBarrier(m_FrucCurrRgbHalfBuf);

        // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid Stage 0b.3: ½→¼ downscale prev/curr
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucDownscaleHalfPipeLay,
                           0, 1, &m_FrucDownscaleHalfPrevQuarterDescSet, 0, nullptr);
        {
            struct {
                uint32_t inWidth, inHeight, outWidth, outHeight;
            } pcDs = { (uint32_t)(width / 2), (uint32_t)(height / 2),
                       (uint32_t)(width / 4), (uint32_t)(height / 4) };
            pfnCmdPushConst(cmd, m_FrucDownscaleHalfPipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcDs), &pcDs);
        }
        pfnCmdDispatch(cmd, (width / 4 + 7) / 8, (height / 4 + 7) / 8, 1);
        computeBufBarrier(m_FrucPrevRgbQuarterBuf);

        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucDownscaleHalfPipeLay,
                           0, 1, &m_FrucDownscaleHalfCurrQuarterDescSet, 0, nullptr);
        {
            struct {
                uint32_t inWidth, inHeight, outWidth, outHeight;
            } pcDs = { (uint32_t)(width / 2), (uint32_t)(height / 2),
                       (uint32_t)(width / 4), (uint32_t)(height / 4) };
            pfnCmdPushConst(cmd, m_FrucDownscaleHalfPipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcDs), &pcDs);
        }
        pfnCmdDispatch(cmd, (width / 4 + 7) / 8, (height / 4 + 7) / 8, 1);
        computeBufBarrier(m_FrucCurrRgbQuarterBuf);

        // §J.3.e.2.i.24 Stage 0b.4: ¼ res forward ME → mvQuarter
        // (reuse MEHalf pipeline; hasCoarserMvPredictor=0 全範圍 [16,8,4,2,1])
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMeHalfPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMeHalfPipeLay,
                           0, 1, &m_FrucMeQuarterDescSet, 0, nullptr);
        {
            struct {
                uint32_t halfFrameWidth, halfFrameHeight, blockSize, halfMvWidth, halfMvHeight, hasCoarserMvPredictor;
            } pcMeQ = {
                (uint32_t)(width / 4), (uint32_t)(height / 4), (uint32_t)BLOCK_SIZE,
                (uint32_t)(mvW / 4), (uint32_t)(mvH / 4), 0u  // ¼ res 沒有 coarser predictor
            };
            pfnCmdPushConst(cmd, m_FrucMeHalfPipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcMeQ), &pcMeQ);
        }
        pfnCmdDispatch(cmd, (mvW / 4 + 7) / 8, (mvH / 4 + 7) / 8, 1);
        computeBufBarrier(m_FrucMvQuarterBuf);

        // §J.3.e.2.i.23 Stage 0b.5: ½ res forward ME → mvHalf (用 ¼ MV 當 predictor)
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMeHalfPipeLay,
                           0, 1, &m_FrucMeHalfDescSet, 0, nullptr);
        {
            struct {
                uint32_t halfFrameWidth, halfFrameHeight, blockSize, halfMvWidth, halfMvHeight, hasCoarserMvPredictor;
            } pcMeHalf = {
                (uint32_t)(width / 2), (uint32_t)(height / 2), (uint32_t)BLOCK_SIZE,
                (uint32_t)(mvW / 2), (uint32_t)(mvH / 2), 1u  // ½ res 用 ¼ MV 當 predictor
            };
            pfnCmdPushConst(cmd, m_FrucMeHalfPipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcMeHalf), &pcMeHalf);
        }
        pfnCmdDispatch(cmd, (mvW / 2 + 7) / 8, (mvH / 2 + 7) / 8, 1);
        computeBufBarrier(m_FrucMvHalfBuf);
    }

    // ---- Stage 1: motion estimation ----
    // Push constant layout MUST match shader's struct order exactly:
    //   ME shader (plvk.cpp:1275-1282): frameWidth, frameHeight, blockSize,
    //   mvWidth, mvHeight, hasHalfMvPredictor  — 28 bytes total
    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMePipeline);
    pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMePipeLay,
                       0, 1, &m_FrucMeDescSet, 0, nullptr);
    {
        struct {
            uint32_t frameWidth, frameHeight, blockSize, mvWidth, mvHeight, hasHalfMvPredictor;
        } pcME = {
            (uint32_t)width, (uint32_t)height, (uint32_t)BLOCK_SIZE,
            (uint32_t)mvW, (uint32_t)mvH, (uint32_t)(usePyramid ? 1u : 0u)
        };
        pfnCmdPushConst(cmd, m_FrucMePipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcME), &pcME);
    }
    pfnCmdDispatch(cmd, (mvW + 7) / 8, (mvH + 7) / 8, 1);
    computeBufBarrier(m_FrucMvBuf);
    // §J.3.g v2 ts[2] — after ME barrier
    if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
        pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             m_FrucTimerPool, timerBase + 2);
    }

    // ---- Stage 1b: Backward motion estimation (§J.3.e.2.i.17, v1.4.82) ----
    // 用 raw forward MV (m_FrucMvBuf) 當 predictor 跑 curr→prev backward ME.
    // §J.3.e.2.i.21 (v1.4.83) — 受 levelHasBackward 控制; level <= 1 跳過.
    if (levelHasBackward) {
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMeBackwardPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMeBackwardPipeLay,
                           0, 1, &m_FrucMeBackwardDescSet, 0, nullptr);
        {
            struct {
                uint32_t frameWidth, frameHeight, blockSize, mvWidth, mvHeight, _pad0;
            } pcMeBwd = {
                (uint32_t)width, (uint32_t)height, (uint32_t)BLOCK_SIZE,
                (uint32_t)mvW, (uint32_t)mvH, 0
            };
            pfnCmdPushConst(cmd, m_FrucMeBackwardPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(pcMeBwd), &pcMeBwd);
        }
        pfnCmdDispatch(cmd, (mvW + 7) / 8, (mvH + 7) / 8, 1);
        computeBufBarrier(m_FrucMvBackwardBuf);
    }

    // ---- Stage 2: MV median filter ----
    // §J.3.e.2.i.7 R5 had this as a noop cmdCopyBuffer experiment,
    // §B-quality (a) 2026-05-06 — re-enabled real 3×3 median dispatch.
    // baseline_b1b_video showed OF 30Hz alternation = 5.95% (threshold
    // 3% = "strong"), SSIM 30Hz = 5.40%; main suspect is ME's outlier
    // MVs (block matching produces noisy MVs at low-texture / occluded
    // regions).  Median smoothes those out before warp consumes them,
    // making interp frame visually closer to the real frame in motion
    // pattern.  GPU cost ≈ 0.2-0.3 ms (negligible vs 1.0 ms total
    // chain).  See plvk.cpp:1482 kFrucMvMedianShaderGlsl for shader
    // (3×3 9-element sorting network, local_size 8×8, edge-clamp
    // sampling, fast-path for uniform / near-uniform neighbourhoods).
    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMedianPipeline);
    pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMedianPipeLay,
                       0, 1, &m_FrucMedianDescSet, 0, nullptr);
    {
        struct {
            uint32_t mvWidth, mvHeight, _pad0, _pad1;
        } pcMed = { mvW, mvH, 0, 0 };
        pfnCmdPushConst(cmd, m_FrucMedianPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                        0, sizeof(pcMed), &pcMed);
    }
    pfnCmdDispatch(cmd, (mvW + 7) / 8, (mvH + 7) / 8, 1);
    computeBufBarrier(m_FrucMvFilteredBuf);

    // ---- Stage 2b: Backward MV median (§J.3.e.2.i.17, v1.4.82) ----
    // §J.3.e.2.i.21 (v1.4.83) — 受 levelHasBackward 控制 (跟 bwdME 配對).
    if (levelHasBackward) {
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMedianPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucMedianPipeLay,
                           0, 1, &m_FrucMedianBackwardDescSet, 0, nullptr);
        {
            struct {
                uint32_t mvWidth, mvHeight, _pad0, _pad1;
            } pcMedBwd = { mvW, mvH, 0, 0 };
            pfnCmdPushConst(cmd, m_FrucMedianPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(pcMedBwd), &pcMedBwd);
        }
        pfnCmdDispatch(cmd, (mvW + 7) / 8, (mvH + 7) / 8, 1);
        computeBufBarrier(m_FrucMvBackwardFilteredBuf);
    }

    // ---- Stage 2c+d: Phase B flag pre-pass + 4×4 fine ME (§J.3.e.2.i.19) ----
    // §J.3.e.2.i.21 (v1.4.83) — 兩個都受 levelHasFine4x4 控制; level <= 2 跳過.
    // 需要 bwdMV 才能算 flag (consistency error) — 兩個 stage 同 gate.
    if (levelHasFine4x4 && levelHasBackward) {
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucFlagPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucFlagPipeLay,
                           0, 1, &m_FrucFlagDescSet, 0, nullptr);
        {
            struct {
                uint32_t mvWidth, mvHeight, _pad0, _pad1;
            } pcFlag = { mvW, mvH, 0, 0 };
            pfnCmdPushConst(cmd, m_FrucFlagPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(pcFlag), &pcFlag);
        }
        pfnCmdDispatch(cmd, (mvW + 7) / 8, (mvH + 7) / 8, 1);
        computeBufBarrier(m_FrucRefineFlagBuf);

        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucFine4x4Pipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucFine4x4PipeLay,
                           0, 1, &m_FrucFine4x4DescSet, 0, nullptr);
        {
            struct {
                uint32_t frameWidth, frameHeight, coarseBlockSize, coarseMvWidth, coarseMvHeight, _pad0;
            } pcFine = {
                (uint32_t)width, (uint32_t)height, (uint32_t)BLOCK_SIZE,
                (uint32_t)mvW, (uint32_t)mvH, 0
            };
            pfnCmdPushConst(cmd, m_FrucFine4x4PipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(pcFine), &pcFine);
        }
        pfnCmdDispatch(cmd, (mvW * 2 + 7) / 8, (mvH * 2 + 7) / 8, 1);
        computeBufBarrier(m_FrucMvFineBuf);
    }

    // §J.3.g v2 ts[3] — after all Stage-2 work (median fwd + median bwd + flag + fine4x4)
    if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
        pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             m_FrucTimerPool, timerBase + 3);
    }
    }  // end if (useNvOf) ... else block-match path

    // ---- Stage 3: warp ----
    // Push constant layout MUST match shader's struct order exactly:
    //   Warp shader (plvk.cpp:1574-1593): frameWidth, frameHeight,
    //   mvBlockSize, mvWidth, mvHeight, blendFactor, tFraction, _pcPad0
    //   — 32 bytes total.
    //   tFraction=0.5 = DUAL midpoint, 1/3 + 2/3 = TRIPLE 兩張 interp.
    //
    // §B-quality 2026-05-06 — blendFactor 分支：
    //   > 1.5   → c2 no-MV cross-fade
    //   < -1.5  → c1 Quality adaptive
    //   < 0     → Balanced cheap-adaptive (default)
    //   >= 0    → c0 fixed blend (用該值當 mix weight)
    // Env var: NO_MV > QUALITY > PURE50 > default.
    // §SLIM 2026-05-23 — 給 struct 命名 (WarpModeT)。原本兩個 anonymous
    // struct (lambda 內 local `r` vs outer `s_WarpMode`) 在 MSVC 14.44+ 嚴格
    // 規則下被視為不同 type，無法 return r 給 outer s_WarpMode (C2440)。
    struct WarpModeT { float factor; const char* name; };
    static const WarpModeT s_WarpMode = []() -> WarpModeT {
        if (qEnvironmentVariableIntValue("VIPLE_VKFRUC_WARP_NO_MV") != 0) {
            return { 2.0f, "c2 no-MV (DIAG)" };
        } else if (qEnvironmentVariableIntValue("VIPLE_VKFRUC_WARP_QUALITY") != 0) {
            return { -2.0f, "c1 Quality adaptive" };
        } else if (qEnvironmentVariableIntValue("VIPLE_VKFRUC_WARP_PURE50") != 0) {
            return { 0.5f, "c0 fixed 50/50" };
        } else {
            return { -1.0f, "Balanced cheap-adaptive" };
        }
    }();
    float blendFactor = s_WarpMode.factor;
    const char* modeName = s_WarpMode.name;
    static std::atomic<bool> s_warpModeLogged{false};
    bool warpExpected = false;
    if (s_warpModeLogged.compare_exchange_strong(warpExpected, true)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-WARP-MODE] blendFactor=%.1f mode='%s' triple=%d",
                    blendFactor, modeName, m_TripleMode ? 1 : 0);
    }

    auto dispatchWarp = [&](VkDescriptorSet descSet, VkBuffer outputBuf, float tFrac) {
        pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucWarpPipeline);
        pfnCmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucWarpPipeLay,
                           0, 1, &descSet, 0, nullptr);
        // §J.3.e.2.i.21 (v1.4.83) — push const flags 跟著 s_FrucLevel 走.
        // level 0: all 0u (純 v1.4.74 spatial gradient fade)
        // level 1: temporal=1, backward=0, fine=0
        // level 2: temporal=1, backward=1, fine=0
        // level 3+: 全 1 (預設)
        // §REVIEW-1215 R067：不修——（效能）每次 warp dispatch 都呼叫 StreamingPreferences::get()；prepareSrvAssistField 每幀
        // 也會把向量的 std::vector 搬出來再釋放。都是每幀一兩次的小成本，快取設定值會讓設定頁改了之後串流中不生效，
        // 重用緩衝要改 FlatMv 的介面（不在這個檔）。沒有量到是瓶頸。
        // §β.11.b — 從 StreamingPreferences 讀 edge-aware MV 閾值（Settings UI 控制）。
        const float edgeMvThreshold = [&]() -> float {
            auto* p = StreamingPreferences::get();
            return (p && p->vkfrucEdgeMvThreshold > 0.0f) ? p->vkfrucEdgeMvThreshold : 8.0f;
        }();
        struct {
            uint32_t frameWidth, frameHeight, mvBlockSize, mvWidth, mvHeight;
            float    blendFactor;
            float    tFraction;
            uint32_t hasTemporalMv;
            uint32_t hasBackwardMv;
            uint32_t hasFineMv;
            float    edgeMvThreshold;
        } pcWarp = {
            (uint32_t)width, (uint32_t)height, (uint32_t)BLOCK_SIZE,
            (uint32_t)mvW, (uint32_t)mvH, blendFactor, tFrac,
            (uint32_t)(levelHasTemporal ? 1u : 0u),
            (uint32_t)(levelHasBackward ? 1u : 0u),
            (uint32_t)(levelHasFine4x4  ? 1u : 0u),
            edgeMvThreshold
        };
        pfnCmdPushConst(cmd, m_FrucWarpPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                        0, sizeof(pcWarp), &pcWarp);
        // Warp shader local_size = 8x8, one thread per pixel.
        pfnCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
        computeBufBarrier(outputBuf);
    };

    // §J.3.e.2.i.22 (v1.4.84) — effective TRIPLE 受動態降階旁路.
    // 若 m_DynamicDualDowngrade=true (chain 過重觸發)，這幀降回 DUAL 模式:
    // 只 dispatch 1 個 warp (中點 t=0.5)，省 1 個 warp time + 1 個 swapchain
    // image acquire/present cycle (present logic 那邊也判同 flag).
    const bool effectiveTriple = m_TripleMode && !m_DynamicDualDowngrade.load();
    if (effectiveTriple) {
        // §B2 — TRIPLE 兩個 interp 點: 1/3 → InterpRgbBuf, 2/3 → InterpRgbBuf2.
        dispatchWarp(m_FrucWarpDescSet,  m_FrucInterpRgbBuf,  1.0f / 3.0f);
        dispatchWarp(m_FrucWarpDescSet2, m_FrucInterpRgbBuf2, 2.0f / 3.0f);
    } else {
        // DUAL midpoint.
        dispatchWarp(m_FrucWarpDescSet,  m_FrucInterpRgbBuf,  0.5f);
    }
    // §J.3.g v2 ts[4] — after Warp barrier (TRIPLE 是兩次 dispatch 後的 barrier).
    if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
        pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             m_FrucTimerPool, timerBase + 4);
    }
    }  // end if (!rifeHandled) — Path β.2 chain branch
    }  // end if (!srvHandled) — §FLAT-FRUC-SRV branch

    // ---- Stage 4 (i.4.1): currRGB → prevRGB for next frame's ME ----
    // ME shader reads (prevRGB, currRGB) — we want prevRGB to be the
    // PREVIOUS frame's RGB on next call.  Copy curr→prev at end of chain.
    // (Alternative: ping-pong descriptors, but cmdCopyBuffer is simpler.)
    bufBarrier(m_FrucCurrRgbBuf,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    bufBarrier(m_FrucPrevRgbBuf,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferCopy cpyRegion = {};
    cpyRegion.srcOffset = 0;
    cpyRegion.dstOffset = 0;
    cpyRegion.size      = (VkDeviceSize)width * height * 3 * sizeof(float);
    // §REVIEW-1215 R067：不修——（效能）每幀整張 fp32 RGB（與下面的 MV）實體複製，1080p 約 25 MB、4K 約 100 MB。
    // 改成兩個 buffer 輪替要重綁補幀鏈所有 descriptor 並改每幀的讀寫順序，屬於補幀推論路徑的結構改動，要整輪量測與畫面驗證。
    pfnCmdCopyBuffer(cmd, m_FrucCurrRgbBuf, m_FrucPrevRgbBuf, 1, &cpyRegion);
    // Make prev visible to next frame's compute reads (via implicit chain
    // — next frame's NV12→RGB writes currRGB, ME reads both).
    bufBarrier(m_FrucPrevRgbBuf,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    // §J.3.e.2.i.15 (v1.4.80) — mvFiltered → prevMv for next frame's
    // temporal-coherence fade in warp shader (binding 4).  Also wakes up the
    // forward ME shader's temporal predictor which already reads prevMv.
    // Cost ~5-10us (256KB transfer at sizeMV=240*135*2*4=259KB).
    if (!m_SrvAssistActive) {
        bufBarrier(m_FrucMvFilteredBuf,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        bufBarrier(m_FrucPrevMvBuf,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferCopy mvCpyRegion = {};
        mvCpyRegion.srcOffset = 0;
        mvCpyRegion.dstOffset = 0;
        mvCpyRegion.size      = (VkDeviceSize)mvW * mvH * 2 * sizeof(int);
        pfnCmdCopyBuffer(cmd, m_FrucMvFilteredBuf, m_FrucPrevMvBuf, 1, &mvCpyRegion);
        bufBarrier(m_FrucPrevMvBuf,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    // §J.3.e.2.i.6 / §J.3.g v2 ts[5] — chain_end timestamp AFTER curr→prev
    // copy barrier.  This + ts[0] is the chain total; per-stage deltas are
    // ts[i+1] - ts[i].
    if (m_FrucTimerPool && pfnCmdWriteTimestamp) {
        pfnCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             m_FrucTimerPool, timerBase + 5);
        m_FrucTimerArmed[timerSlot] = true;
    }

    // §B-DUMP 2026-05-07 — diagnostic frame dump (after warmup elapsed).
    // Records cmdCopyBuffer ops into THIS cmd buffer; staging fills happen
    // GPU-side without blocking render thread.  Memcpy + queue push happen
    // at next reuse of slot S (existing fence wait — zero extra sync).
    //
    // m_FrucCurrRgbBuf is already in TRANSFER_READ state (line 5770 barrier
    // for the curr→prev copy).  Interp bufs are in COMPUTE_SHADER_WRITE,
    // need a TRANSFER_READ barrier before we copy.  Both reads independent
    // of downstream FRAGMENT_SHADER_READ in renderFrame's interp barrier
    // (no write hazard — both are reads of same write).
    //
    // §J.3.e.X Path β: dump path runs unchanged under Path β too — empirically
    // verified at v3 (256×128) and v4 (512×256) that capturing 20 frames
    // works fine and produces real RIFE midpoint output.  The barriers below
    // (COMPUTE_SHADER_BIT/SHADER_WRITE → TRANSFER_BIT/TRANSFER_READ on interp
    // buffers) overlap with Path β's actual SHADER_READ state but NV driver
    // tolerates the access-mask mismatch on read-after-write transitions.
    // The earlier "Path β + dump-skip → device lost after 8s" turned out to
    // be CAUSED by skipping the dump (probably the dump's barriers were
    // serving as additional COMPUTE→FRAGMENT sync that the SW path's render
    // pass subpass dep relies on); with dump active, all stable.
    if (m_DumpEnabled
        && slotIdx < kFrucFramesInFlight
        && m_DumpFramesQueued < m_DumpFramesTotal) {
        using namespace std::chrono;
        int64_t nowMs = duration_cast<milliseconds>(
            steady_clock::now().time_since_epoch()).count();
        if (nowMs - m_DumpSessionStartMs >= m_DumpDelayMs) {
            // Barrier interp bufs from compute_write → transfer_read.
            bufBarrier(m_FrucInterpRgbBuf,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT);
            if (m_TripleMode) {
                bufBarrier(m_FrucInterpRgbBuf2,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
            }
            // Copy to per-slot staging.  Size matches m_FrucCurrRgbBuf alloc
            // = width*height*3*fp32 = m_DumpStagingSize.
            VkBufferCopy dumpRegion = {};
            dumpRegion.size = m_DumpStagingSize;
            pfnCmdCopyBuffer(cmd, m_FrucCurrRgbBuf,
                             m_DumpStagingReal[slotIdx],    1, &dumpRegion);
            pfnCmdCopyBuffer(cmd, m_FrucInterpRgbBuf,
                             m_DumpStagingInterp1[slotIdx], 1, &dumpRegion);
            if (m_TripleMode) {
                pfnCmdCopyBuffer(cmd, m_FrucInterpRgbBuf2,
                                 m_DumpStagingInterp2[slotIdx], 1, &dumpRegion);
            }
            // §B-DUMP MV — also copy m_FrucMvFilteredBuf for diagnostic.
            // It's in COMPUTE_SHADER_READ state from warp; we need TRANSFER_READ.
            bufBarrier(m_FrucMvFilteredBuf,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferCopy mvRegion = {};
            mvRegion.size = m_DumpStagingMvSize;
            pfnCmdCopyBuffer(cmd, m_FrucMvFilteredBuf,
                             m_DumpStagingMv[slotIdx], 1, &mvRegion);
            // Record what's pending in this slot for memcpy at next reuse.
            m_DumpSlotRec[slotIdx] = {
                (int)m_DumpFramesQueued, m_TripleMode
            };
            ++m_DumpFramesQueued;
            if (!m_DumpStarted) {
                m_DumpStarted = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-DUMP] capture started — slot=%u "
                    "(elapsed %lldms ≥ delay %lldms)",
                    slotIdx, (long long)(nowMs - m_DumpSessionStartMs),
                    (long long)m_DumpDelayMs);
            }
            if (m_DumpFramesQueued == m_DumpFramesTotal) {
                // Drain ring (flush slots that still have pending records).
                m_DumpCleanupExtra = (int)kFrucFramesInFlight;
            }
        }
    }

    return true;
}

// §J.3.e.2.i.3.e — full renderFrame impl.
//
// Per-frame steps (single-present; dual-present added in i.5):
//   1. Slot rotation + vkWaitForFences (drain prior frame in this slot)
//   2. Destroy slot's pending image view (from the prior frame in this slot)
//   3. vkAcquireNextImageKHR with slot's acquireSem[0]
//   4. Lock AVVkFrame, build VkImageView with VkSamplerYcbcrConversionInfo
//   5. Update slot's descriptor set with the new view
//   6. Record cmd buffer:
//        a. QFOT acquire + layout transition for AVVkFrame.img[0]
//        b. vkCmdBeginRenderPass on framebuffer[imgIdx]
//        c. Bind pipeline + descriptor set
//        d. vkCmdDraw(3, 1, 0, 0)
//        e. vkCmdEndRenderPass
//   7. vkQueueSubmit:
//        - waitSems = [acquireSem[0], AVVkFrame.sem[0]@sem_value[0]]
//        - signalSems = [renderDoneSem[0], AVVkFrame.sem[0]@sem_value[0]+1]
//        - fence = inFlightFence (CPU drains here next iteration)
//   8. Update AVVkFrame.layout/access/queue_family/sem_value
//   9. Unlock AVVkFrame
//  10. vkQueuePresentKHR waiting on renderDoneSem[0]
void VkFrucRenderer::renderFrame(AVFrame* frame)
{
    // §B Phase B 重啟 — composite path dispatch.  B7 stage runs export
    // + import + fence sync only (no blit / present) so we can verify
    // AMD driver doesn't device-lost on imported VkImage operations
    // before we wire FRUC chain on top (B9).
    if (m_CompositeMode == CompositeMode::D3D11_HEVC) {
        renderFrameD3D11Import(frame);
        return;
    }
#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)
    // §K.linux — VAAPI composite path dispatch.
    if (m_CompositeMode == CompositeMode::VAAPI_VK) {
        renderFrameVAAPIImport(frame);
        return;
    }
#endif
    // §J.3.e.2.i.3.e-SW dispatch: software upload path validates i.3
    // graphics pipeline in isolation from FFmpeg-Vulkan hwcontext.
    if (m_SwMode) {
        renderFrameSw(frame);
        return;
    }

    // §REVIEW-1215 H5：補幀緩衝區是開場依協商尺寸一次配好的（createFrucComputeResources），這條路徑卻直接拿解碼幀的寬高
    // 去複製與跑 compute。主機中途送出較大的畫面時會寫超出緩衝區，所以比配置時大的幀一律不畫（軟體路徑本來就有檢查）。
    if (frame && m_FrucSrcWidth != 0 &&
        (frame->width > (int)m_FrucSrcWidth || frame->height > (int)m_FrucSrcHeight)) {
        static std::atomic<uint64_t> s_Oversize{0};
        const uint64_t on = s_Oversize.fetch_add(1, std::memory_order_relaxed);
        if (on < 3 || on % 600 == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SIZE] %s frame %dx%d larger than allocated %ux%u, dropped (#%llu)",
                        "hw", frame->width, frame->height, m_FrucSrcWidth, m_FrucSrcHeight,
                        (unsigned long long)(on + 1));
        }
        return;
    }

    // v1.4.156 §R2-ζ-1: 每 frame call autotier (本來只在 chain timer 量測 block 內 call,
    // 對 chain 不持續量的情境 (e.g., 780M no NvOF + idle scene) autotier 永遠不 fire).
    if (m_FrucMode && m_StreamFps.load(std::memory_order_relaxed) > 0) {
        runAutotierTransition();
    }

    // §J.3.e.2.i.57 (v1.4.122) — latency-aware adaptive frame drop throttle.
    // 在所有渲染工作之前先決定本 frame 要不要 drop. drop = 不 acquire swapchain
    // image, 不 chain, 不 present → display 自然 hold 上一 frame. decoder 那邊
    // 仍當作這 frame 被 consume 了 (Pacer 不堵). 觸發條件: max(decodeMeanMs,
    // chain_mean) > 40ms 開始; 5 階梯 + 5s recovery hold (見 computeLatencyThrottleDrop).
    if (computeLatencyThrottleDrop()) {
        if (m_SrvAssistActive) {
            prepareSrvAssistField(frame, 0, 0, 0, false);
        }
        return;
    }

    static std::atomic<uint64_t> s_FrameCount{0};
    uint64_t fnum = s_FrameCount.fetch_add(1, std::memory_order_relaxed);
    bool firstFrame = (fnum < 3);   // log first 3 frames for bisect coverage
    if (firstFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.3.e renderFrame#%llu ENTRY frame=%p data[0]=%p "
                    "hw_frames_ctx=%p", (unsigned long long)fnum, (void*)frame,
                    frame ? frame->data[0] : nullptr,
                    frame ? (void*)frame->hw_frames_ctx : nullptr);
    }

    // §J.3.e.2.i.3.e DIAGNOSTIC: VIPLE_VKFRUC_DIAG_EMPTY=1 returns
    // immediately — pure ABI smoke test for IFFmpegRenderer interface.
    static const int s_DiagEmpty = qEnvironmentVariableIntValue("VIPLE_VKFRUC_DIAG_EMPTY");
    if (s_DiagEmpty != 0) {
        if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                     "[VIPLE-VKFRUC] frame#%llu DIAG_EMPTY: empty return",
                                     (unsigned long long)fnum);
        return;
    }

    // §J.3.e.2.i.3.e DIAGNOSTIC: when VIPLE_VKFRUC_DIAG_NOAVVKFRAME=1, skip
    // ALL AVVkFrame interaction (no lock_frame, no image view, no descriptor
    // update, no sem wait/signal, no state mutation) and just clear-and-present
    // the swapchain.  Isolates whether the v1.3.123-130 crash-after-frame#0 is
    // in the AVVkFrame interaction or in the cmd record/submit/present cycle
    // itself.
    static const int s_DiagNoAvVkFrame = qEnvironmentVariableIntValue("VIPLE_VKFRUC_DIAG_NOAVVKFRAME");
    if (s_DiagNoAvVkFrame != 0) {
        if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                     "[VIPLE-VKFRUC] frame#%llu DIAG_NOAVVKFRAME: clear-only path",
                                     (unsigned long long)fnum);
        // §J.3.e.2.i.9 — at kFrucFramesInFlight=4 this single-present path
        // can re-trigger VUID-vkQueueSubmit-pSignalSemaphores-00067 because
        // it still uses per-slot m_SlotRenderDoneSem (signal/wait pair below),
        // not the per-image m_SwapchainRenderDoneSem the production DUAL path
        // moved to in Phase 1.5c-final.  Production never sets this env var;
        // if you need DIAG with the bumped ring count, port the per-image
        // sem pattern down here first.
        static_assert(kFrucFramesInFlight <= 4,
                      "DIAG_NOAVVKFRAME path uses per-slot renderDone sem; "
                      "see vkfruc.h kFrucFramesInFlight comment.");

        uint32_t slot = m_CurrentSlot;
        m_CurrentSlot = (m_CurrentSlot + 1) % kFrucFramesInFlight;
        m_RtPfn.WaitForFences(m_Device, 1, &m_SlotInFlightFence[slot], VK_TRUE, UINT64_MAX);
        // §REVIEW-1104：fence 改在真正送出前才 reset——之前在函式開頭 reset，中途 acquire／建 view 失敗就 return，fence 永遠不會 signal，下一次輪到這個 slot 的 WaitForFences(UINT64_MAX) 會卡死（視窗縮放時 acquire 常回 OUT_OF_DATE）

        uint32_t imgIdx = 0;
        if (swapchainUnusable()) return;  // §REVIEW-1213 H20：等 SDL_RENDER_DEVICE_RESET 重建，不再碰 acquire semaphore
        VkResult vrA = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][0],
                                                    VK_NULL_HANDLE, &imgIdx);
        if (vrA != VK_SUCCESS && vrA != VK_SUBOPTIMAL_KHR) return;

        VkCommandBuffer cmd = m_SlotCmdBuf[slot];
        m_RtPfn.ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo cbbi = {};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        m_RtPfn.BeginCommandBuffer(cmd, &cbbi);

        VkClearValue clearVal = {};
        clearVal.color.float32[0] = 0.5f;  // mid-grey so we can see it's working
        clearVal.color.float32[1] = 0.0f;
        clearVal.color.float32[2] = 0.5f;
        clearVal.color.float32[3] = 1.0f;
        VkRenderPassBeginInfo rpbi = {};
        rpbi.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass           = m_RenderPass;
        rpbi.framebuffer          = m_Framebuffers[imgIdx];
        rpbi.renderArea.offset    = { 0, 0 };
        rpbi.renderArea.extent    = m_SwapchainExtent;
        rpbi.clearValueCount      = 1;
        rpbi.pClearValues         = &clearVal;
        m_RtPfn.CmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        // No bind/draw — clear-only.
        m_RtPfn.CmdEndRenderPass(cmd);
        m_RtPfn.EndCommandBuffer(cmd);

        VkPipelineStageFlags waitMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si = {};
        si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount   = 1;
        si.pWaitSemaphores      = &m_SlotAcquireSem[slot][0];
        si.pWaitDstStageMask    = &waitMask;
        si.commandBufferCount   = 1;
        si.pCommandBuffers      = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores    = &m_SlotRenderDoneSem[slot][0];
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
            m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
        }

        VkPresentInfoKHR pi = {};
        pi.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores    = &m_SlotRenderDoneSem[slot][0];
        pi.swapchainCount     = 1;
        pi.pSwapchains        = &m_Swapchain;
        pi.pImageIndices      = &imgIdx;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &pi);
        }
        if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                     "[VIPLE-VKFRUC] frame#%llu DIAG_NOAVVKFRAME OK",
                                     (unsigned long long)fnum);
        return;  // bypass real path
    }

    if (frame == nullptr || frame->data[0] == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] renderFrame: null frame/data");
        return;
    }
    if (frame->hw_frames_ctx == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] renderFrame: null hw_frames_ctx — non-hwaccel frame");
        return;
    }

    AVVkFrame* vkf = (AVVkFrame*)frame->data[0];
    AVHWFramesContext* fc = (AVHWFramesContext*)frame->hw_frames_ctx->data;
    AVVulkanFramesContext* vkfc = (AVVulkanFramesContext*)fc->hwctx;
    if (firstFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] frame#0 vkf=%p img[0]=%p img[1]=%p layout[0]=%d "
                    "queue_family[0]=%u sem[0]=%p sem_value[0]=%llu fc=%p vkfc=%p "
                    "lock_frame=%p", (void*)vkf,
                    vkf ? (void*)vkf->img[0] : nullptr,
                    vkf ? (void*)vkf->img[1] : nullptr,
                    vkf ? (int)vkf->layout[0] : -1,
                    vkf ? (unsigned)vkf->queue_family[0] : 0,
                    vkf ? (void*)vkf->sem[0] : nullptr,
                    vkf ? (unsigned long long)vkf->sem_value[0] : 0,
                    (void*)fc, (void*)vkfc,
                    vkfc ? (void*)vkfc->lock_frame : nullptr);
    }

    // ---- 1. Slot rotation + fence wait ----
    uint32_t slot = m_CurrentSlot;
    m_CurrentSlot = (m_CurrentSlot + 1) % kFrucFramesInFlight;

    // §REVIEW-1215 R067：不修——硬體路徑這個 WaitForFences，以及之後多處 ResetCommandBuffer／BeginCommandBuffer／
    // EndCommandBuffer 的回傳值都沒檢查（軟體與 VAAPI 路徑的 WaitForFences 有檢查）。這些只在 device lost 或記憶體不足時失敗，
    // 之後的 submit 也會失敗並記錄。逐一補檢查等於在每幀路徑上新增十多個提前返回點，每一個都要處理 frame lock、
    // 已取得的 swapchain image 與 fence 狀態（見 abandonSwapchainAfterPartialAcquire 上方的說明），沒辦法注入這些失敗來驗。
    m_RtPfn.WaitForFences(m_Device, 1, &m_SlotInFlightFence[slot],
                          VK_TRUE, UINT64_MAX);
    // §REVIEW-1104：fence 改在真正送出前才 reset——之前在函式開頭 reset，中途 acquire／建 view 失敗就 return，fence 永遠不會 signal，下一次輪到這個 slot 的 WaitForFences(UINT64_MAX) 會卡死（視窗縮放時 acquire 常回 OUT_OF_DATE）

    // §UPSCALE-AUTO：slot 的 fence 已 signaled，先讀上一個用到這個 slot 的
    // 放大 draw 成本，再依 Selector 決定這一幀要用哪一檔。
    pollUpscaleTimer(slot);
    {
        const int usSrcW = frame->width > 0 ? frame->width : (int)m_FrucSrcWidth;
        const int usSrcH = frame->height > 0 ? frame->height : (int)m_FrucSrcHeight;
        const int usDstW = (int)m_SwapchainExtent.width;
        const int usDstH = (int)m_SwapchainExtent.height;
        const bool upscaling = usSrcW > 0 && usSrcH > 0 && usDstW > 0 && usDstH > 0 &&
                               (usSrcW < usDstW || usSrcH < usDstH);
        m_UpscaleActive.store(upscaling, std::memory_order_relaxed);
        if (upscaling) {
            m_AutoUpscale.notifyGeometry(usSrcW, usSrcH, usDstW, usDstH);
        }
        const int tier = m_AutoUpscale.currentTier();
        m_UpscaleMode = !upscaling ? 0 :
            (tier == UpscaleAuto::TIER_CATMULL_ROM_CAS ? 2 :
             tier == UpscaleAuto::TIER_CATMULL_ROM ? 1 : 0);
        m_UpsTimerSlot = slot;
        m_UpsTimerIndex = 0;
        m_UpsTimerCount[slot] = 0;
        m_UpsTimerResetThisFrame = false;
        m_UpsTimerActiveSlot[slot] = false;  // writeUpscaleTimestamp() 真的寫了才設 true
        m_UpsTimerTier[slot] = tier;
        if (upscaling && !m_LoggedAutoUpscaler) {
            m_LoggedAutoUpscaler = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] Vulkan FRUC present: auto tier=%s "
                        "(only when stream < swapchain)",
                        UpscaleAuto::tierName(tier));
        }
    }

    // §B-DUMP — fence signaled = GPU finished writing m_DumpStaging*[slot]
    // for the prior use of this slot.  Convert + push to writer thread now,
    // before next cmdbuf record may overwrite staging.  Cheap when no
    // dump pending or m_DumpEnabled == false.
    flushDumpSlotIfPending(slot);

    // ---- 2. Destroy slot's pending image view from prior frame ----
    if (m_SlotPendingView[slot] != VK_NULL_HANDLE) {
        m_RtPfn.DestroyImageView(m_Device, m_SlotPendingView[slot], nullptr);
        m_SlotPendingView[slot] = VK_NULL_HANDLE;
    }

    // ---- 3. Acquire next swapchain image(s) ----
    // §B1b 2026-05-06 — dualPresentThisFrame controls whether we acquire
    // 1 or 2 swapchain images.  Mirrors renderFrameSw line ~5511-5540.
    // §B2 2026-05-06 — triplePresentThisFrame extends to 3 images for
    // 60→180 補幀×3.  Strictly subset of dualPresentThisFrame.
    //   imgIdxA = interp_1 slot (1/3 點 in TRIPLE, midpoint in DUAL)
    //   imgIdxB = real frame slot (always)
    //   imgIdxC = interp_2 slot (only in TRIPLE, 2/3 點)
    // §J.3.e.2.i.60 (v1.4.127) — dualPresent 加 tier != DISABLED 條件.
    // T-1 tier 整個 skip FRUC interp + dual-present, render fallback 走 single-cmd.
    //
    // v1.4.151 §R2-α-3: always-on dual present.
    // v1.4.153 §R2-γ-4: m_EffectiveRatio runtime gate (passive mode 用).
    //   ACTIVE: m_EffectiveRatio 固定 (ctor 算好), 等同 always-on dual/triple.
    //   PASSIVE: m_EffectiveRatio 由 ffmpeg.cpp 1s tick 動態 update (1/2/3).
    const int effRatioThisFrame = m_EffectiveRatio.load(std::memory_order_acquire);
    const bool dualPresentThisFrame =
        (effRatioThisFrame >= 2 && m_DualMode && m_FrucMode && m_FrucReady
         && !isFrucEffectivelyDisabled());
    const bool triplePresentThisFrame =
        (effRatioThisFrame == 3 && dualPresentThisFrame && m_TripleMode
         && !m_DynamicDualDowngrade.load());
    // §J.3.e.2.i.10f Path D — early AVFrame release.  Decide if we'll split
    // renderFrame into two graphics-queue submits (1: image→buffer copy +
    // signal vkf->sem early so FFmpeg pool can reuse pool image after just
    // copy; 2: chain + presents with no vkf->img[0] access).  Only safe when
    // the real-frame display path uses our m_FrucCurrRgbBuf via the
    // m_RealCurrRgbDescSet (VIPLE_VKFRUC_REAL_USE_CRGB default ON in
    // DUAL+FRUC mode).  Single-present + ycbcr-sampler path needs vkf
    // alive whole cmd buffer for the fragment shader.
    static const bool s_RcrgbOn = []() {
        QByteArray v = qgetenv("VIPLE_VKFRUC_REAL_USE_CRGB");
        return v.isEmpty() ? true : (v.toInt() != 0);
    }();
    const bool rcrgbOn = s_RcrgbOn;
    const bool useCrgbForReal = dualPresentThisFrame && m_FrucReady && rcrgbOn;
    const bool pathDActive = useCrgbForReal
                          && m_FrucMode && frame && frame->width > 0 && frame->height > 0
                          && m_SlotCopyCmdBuf[slot] != VK_NULL_HANDLE
                          && m_CopyDoneSem != VK_NULL_HANDLE;
    // §J.3.e.2.i.10 Phase 2B step 5-6 (v1.4.56) — opt-in 3-cmd-buf split
    // path.  Conditions (ALL must hold; any false → fallback to v1.4.55
    // single-cmd path bit-identical):
    //   • VIPLE_RIFE_VK_ASYNC_COMPUTE=1 (m_AsyncComputeRequested)
    //   • Phase 2A async-compute infra fully READY (m_AsyncComputeAvailable)
    //   • Path D copy submit active (pathDActive — needed because preCmd
    //     skips image→buffer copy, copy submit owns it)
    //   • DUAL present mode WITHOUT triple (TRIPLE adds a 2nd inference at
    //     t=2/3 the cmpCmd split currently doesn't record; gate-excluded
    //     in v1.4.56, may relax in v1.4.57+)
    //   • RIFE native β.5.1 path is the inference engine (m_Beta5Enabled
    //     + m_RifeNativeReady + warp pipeline/descset ready) — β.4
    //     bilinear-up fallback isn't split in this version
    //   • Per-slot pre/post + ComputeCmdBuf + timeline sem all allocated
    const bool phase2BActive = !m_SrvAssistActive
                             && m_AsyncComputeRequested
                             && m_AsyncComputeAvailable
                             && pathDActive
                             && dualPresentThisFrame
                             && !triplePresentThisFrame
                             && m_Beta5Enabled
                             && m_RifeNativeReady
                             && m_RifeNativeWarpPipeline != VK_NULL_HANDLE
                             && m_RifeNativeWarpDs       != VK_NULL_HANDLE
                             && m_SlotPreCmdBuf[slot]    != VK_NULL_HANDLE
                             && m_SlotPostCmdBuf[slot]   != VK_NULL_HANDLE
                             && m_ComputeCmdBuf[slot]    != VK_NULL_HANDLE
                             && m_ComputeTimelineSem     != VK_NULL_HANDLE;
    uint64_t pathDCopyDoneVal = 0;

    // §J.3.e.2.i.29 (v1.4.91) — FRUC chain async compute gate (HW path).
    // §J.3.e.2.i.30 (v1.4.92) — relax pathDActive 互斥, partA 在 pathDActive
    //                            條件下 skip NV12 copy + wait m_CopyDoneSem.
    // §J.3.e.2.i.31 (v1.4.93) — relax triplePresentThisFrame 互斥, partC 加
    //                            interp_2 render pass + partC submit 加 4th
    //                            acquire wait + renderDone[imgIdxC] signal +
    //                            Present 加 piC.
    // §J.3.e.2.i.32 (v1.4.94) — relax m_NvOfReady 互斥, partA 加 if
    //                            (!pathDActive && m_NvOfReady) image-to-image
    //                            copy vkf->img[0] → m_NvOfInputCurr + init
    //                            barrier; partC submit 之後 fire NvOf marker
    //                            submit + nvOFExecuteVk + swap handles (mirror
    //                            phase2BActive line 10007-10068).
    //
    // Mirror v1.4.90 SW path frucChainAsyncActive but for HW path (renderFrame).
    // 走 partA (graphics) → cmpCmd (compute, recordFrucChainOnCompute) → partC
    // (graphics, acquire ownership + (interp_2 if TRIPLE) + dual interp +
    // real-frame render pass) 三 submit 串 m_ComputeTimelineSem.
    //
    // partA 兩種 mode:
    //   pathDActive=true:  skip NV12 copy / acquireBar / bufBar (path D 已做),
    //                       partA 只 release m_SwFrucNv12Buf ownership; submit
    //                       wait m_CopyDoneSem (path D copy submit 已 signal)
    //                       + signal m_ComputeTimelineSem@V_pre 不 signal
    //                       vkf->sem (path D 已 signal V+1).
    //                       AVVkFrame state update + unlock 已在 path D 完成.
    //   pathDActive=false: 完整 partA (acquireBar + NV12 copy + bufBar +
    //                       release ownership); submit wait vkf->sem@V,
    //                       signal computeTimelineSem@V_pre + vkf->sem@V+1;
    //                       AVVkFrame state update + unlock 在 partA submit
    //                       成功後執行.
    //
    // partC dual / triple:
    //   dualPresentThisFrame:    interp_1 (imgIdxA) + real (imgIdx).
    //   triplePresentThisFrame:  interp_1 (imgIdxA) + interp_2 (imgIdxC) +
    //                             real (imgIdx).
    //
    // 互斥 (尚未 relax):
    //   * !phase2BActive: phase2B 已用 cmpCmd 跑 RIFE inference, 衝突.
    //   * vkf 可用 + m_FrucMode + m_FrucReady + 非 paused.
    // §J.3.e.2.i.60 (v1.4.127) — frucChainAsyncActiveHw 加 tier-aware ASYNC gate.
    // tierConfig(currentTier).useAsync=false (T0 / DISABLED) 強制 fall back 到
    // single-cmd path; useAsync=true 才走 3-cmd chain. 跟既有 TempDisabled 同
    // 等效 (TempDisabled 之後會被 tier=T0 取代但暫時兩者共存以利 incremental migration).
    const auto _tierCfgHw = tierConfig((VkFrucTier)m_CurrentTier.load(std::memory_order_relaxed));
    const bool frucChainAsyncActiveHw = !m_SrvAssistActive
                                     && m_FrucChainAsyncRequested
                                     && m_FrucChainAsyncAvailable
                                     && !m_FrucChainAsyncTempDisabled.load(std::memory_order_relaxed)  // v1.4.109
                                     && _tierCfgHw.useAsync                                            // v1.4.127
                                     && !phase2BActive
                                     && m_FrucMode && m_FrucReady && !isFrucEffectivelyDisabled()     // v1.4.127
                                     && vkf != nullptr
                                     && (frame ? (frame->width > 0 && frame->height > 0) : false)
                                     && m_ComputeTimelineSem != VK_NULL_HANDLE
                                     && m_ComputeQueue       != VK_NULL_HANDLE
                                     && m_ComputeQueueFamily != UINT32_MAX
                                     && m_ComputeQueueFamily != m_QueueFamily
                                     && m_SlotPreCmdBuf[slot]  != VK_NULL_HANDLE
                                     && m_SlotPostCmdBuf[slot] != VK_NULL_HANDLE
                                     && m_ComputeCmdBuf[slot]  != VK_NULL_HANDLE;
    // §J.3.e.2.i.29 (v1.4.91) — log gate breakdown 一次方便 user debug 為何
    // active 沒 trigger (常見原因: m_NvOfReady / pathDActive / triplePresent
    // 都 active 導致互斥條件 fail).
    if (m_FrucChainAsyncRequested) {
        static std::atomic<bool> s_frucChainAsyncHwBreakdownLogged{false};
        bool expFCB = false;
        if (s_frucChainAsyncHwBreakdownLogged.compare_exchange_strong(expFCB, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] HW gate breakdown (first frame): "
                "requested=%d available=%d phase2BActive=%d pathDActive=%d "
                "triplePresent=%d nvOfReady=%d frucMode=%d frucReady=%d "
                "paused=%d vkf=%d frame=%d computeTimeline=%d computeQueue=%d "
                "computeQF=%u qf=%u preCmdBuf=%d postCmdBuf=%d computeCmdBuf=%d "
                "→ frucChainAsyncActiveHw=%d",
                (int)m_FrucChainAsyncRequested, (int)m_FrucChainAsyncAvailable,
                (int)phase2BActive, (int)pathDActive,
                (int)triplePresentThisFrame, (int)m_NvOfReady.load(),
                (int)m_FrucMode, (int)m_FrucReady,
                (int)m_FRUCPaused.load(),
                (int)(vkf != nullptr),
                (int)(frame && frame->width > 0 && frame->height > 0),
                (int)(m_ComputeTimelineSem != VK_NULL_HANDLE),
                (int)(m_ComputeQueue != VK_NULL_HANDLE),
                (unsigned)m_ComputeQueueFamily, (unsigned)m_QueueFamily,
                (int)(m_SlotPreCmdBuf[slot] != VK_NULL_HANDLE),
                (int)(m_SlotPostCmdBuf[slot] != VK_NULL_HANDLE),
                (int)(m_ComputeCmdBuf[slot] != VK_NULL_HANDLE),
                (int)frucChainAsyncActiveHw);
        }
    }
    uint32_t imgIdxA = 0;
    uint32_t imgIdxB = 0;
    uint32_t imgIdxC = 0;
    VkResult vr;
    // §REVIEW-1213 H20：前一幀部分 acquire 失敗、已推 SDL_RENDER_DEVICE_RESET，重建前不再 acquire。
    if (swapchainUnusable()) {
        m_RtPfn.ResetCommandBuffer(m_SlotCmdBuf[slot], 0);
        return;
    }
    if (dualPresentThisFrame) {
        VkResult vrA = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][0],
                                                    VK_NULL_HANDLE, &imgIdxA);
        if (vrA != VK_SUCCESS && vrA != VK_SUBOPTIMAL_KHR) {
            noteAcquireFailure("HW dual imgA", vrA);
            m_RtPfn.ResetCommandBuffer(m_SlotCmdBuf[slot], 0);
            return;
        }
        VkResult vrB = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][1],
                                                    VK_NULL_HANDLE, &imgIdxB);
        if (vrB != VK_SUCCESS && vrB != VK_SUBOPTIMAL_KHR) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] dual: acquire real imgB failed (%d)", (int)vrB);
            m_RtPfn.ResetCommandBuffer(m_SlotCmdBuf[slot], 0);
            abandonSwapchainAfterPartialAcquire("HW dual imgB", (int)vrB);  // §REVIEW-1213 H20：imgA 已取得
            return;
        }
        if (triplePresentThisFrame) {
            VkResult vrC = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                        m_SlotAcquireSem[slot][2],
                                                        VK_NULL_HANDLE, &imgIdxC);
            if (vrC != VK_SUCCESS && vrC != VK_SUBOPTIMAL_KHR) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-VKFRUC] triple: acquire interp2 imgC failed (%d)", (int)vrC);
                m_RtPfn.ResetCommandBuffer(m_SlotCmdBuf[slot], 0);
                abandonSwapchainAfterPartialAcquire("HW triple imgC", (int)vrC);  // §REVIEW-1213 H20：imgA／imgB 已取得
                return;
            }
        }
    } else {
        vr = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                          m_SlotAcquireSem[slot][0],
                                          VK_NULL_HANDLE, &imgIdxB);
        if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
            noteAcquireFailure("HW single", vr);
            m_RtPfn.ResetCommandBuffer(m_SlotCmdBuf[slot], 0);
            return;
        }
    }
    uint32_t imgIdx = imgIdxB;  // legacy alias for the real-frame render pass

    // ---- 4. Lock AVVkFrame, build image view ----
    // §J.3.e.2.i.3.e: lock_frame is documented as required when mutating
    // AVVkFrame metadata; in practice FFmpeg-vulkan always sets it via its
    // default mutex helper but defensive null-check is cheap insurance.
    if (vkfc->lock_frame) vkfc->lock_frame(fc, vkf);
    if (firstFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] frame#0 after lock_frame OK — building image view");
    }

    VkSamplerYcbcrConversionInfo convInfo = {};
    convInfo.sType      = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    convInfo.conversion = m_YcbcrConversion;

    VkImageViewCreateInfo viewCi = {};
    viewCi.sType      = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewCi.pNext      = &convInfo;
    viewCi.image      = vkf->img[0];
    viewCi.viewType   = VK_IMAGE_VIEW_TYPE_2D;
    viewCi.format     = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    viewCi.components = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                          VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
    viewCi.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    viewCi.subresourceRange.baseMipLevel   = 0;
    viewCi.subresourceRange.levelCount     = 1;
    viewCi.subresourceRange.baseArrayLayer = 0;
    viewCi.subresourceRange.layerCount     = 1;

    VkImageView frameView = VK_NULL_HANDLE;
    VkResult viewVr = m_RtPfn.CreateImageView(m_Device, &viewCi, nullptr, &frameView);
    if (viewVr != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VKFRUC] vkCreateImageView for AVVkFrame failed (%d)", (int)viewVr);
        if (vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
        return;
    }
    m_SlotPendingView[slot] = frameView;
    if (firstFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] frame#0 image view created OK (%p)", (void*)frameView);
    }

    // ---- 5. Update slot's descriptor set with the new view ----
    // §B1a 2026-05-06 — imageLayout changed SHADER_READ_ONLY_OPTIMAL →
    // GENERAL so vkf->img[0] can stay in GENERAL throughout the frame
    // (acquireBar transitions directly to GENERAL, image-to-buffer copy
    // reads from GENERAL, fragment shader samples from GENERAL, release
    // barrier no-op stays in GENERAL).  Avoids the double-transition
    // SHADER_READ_ONLY → TRANSFER_SRC → SHADER_READ_ONLY that hangs NV's
    // video-decode image tracker (frame 0/1/2 record but no further
    // decoded frames — see commit history).
    VkDescriptorImageInfo dii = {};
    dii.sampler     = VK_NULL_HANDLE;  // immutable, baked into layout
    dii.imageView   = frameView;
    dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet wds = {};
    wds.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds.dstSet          = m_SlotDescSet[slot];
    wds.dstBinding      = 0;
    wds.descriptorCount = 1;
    wds.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo      = &dii;
    m_RtPfn.UpdateDescriptorSets(m_Device, 1, &wds, 0, nullptr);

    // §J.3.e.2.i.10f Path D — when active, FIRST record + submit a small
    // copy cmd buffer that owns vkf->img[0] access (acquireBar + image
    // copies + releaseBar) and signals vkf->sem[0]@V+1 immediately.
    // FFmpeg pool can recycle the image after this ~100us submit instead
    // of waiting for the full ~20ms chain.  The main cmd buffer below
    // skips those ops + cross-syncs via m_CopyDoneSem timeline value.
    if (pathDActive) {
        pathDCopyDoneVal = m_CopyDoneNext.fetch_add(1, std::memory_order_acq_rel);
        VkCommandBuffer copyCmd = m_SlotCopyCmdBuf[slot];
        m_RtPfn.ResetCommandBuffer(copyCmd, 0);

        VkCommandBufferBeginInfo cbbiC = {};
        cbbiC.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbiC.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        m_RtPfn.BeginCommandBuffer(copyCmd, &cbbiC);

        // (a) acquire barrier: vkf->img[0] from decoder layout → GENERAL
        VkImageMemoryBarrier acqBarC = {};
        acqBarC.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acqBarC.srcAccessMask       = 0;
        acqBarC.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;  // copies only
        acqBarC.oldLayout           = vkf->layout[0];
        acqBarC.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
        acqBarC.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        acqBarC.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        acqBarC.image               = vkf->img[0];
        acqBarC.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        acqBarC.subresourceRange.baseMipLevel   = 0;
        acqBarC.subresourceRange.levelCount     = 1;
        acqBarC.subresourceRange.baseArrayLayer = 0;
        acqBarC.subresourceRange.layerCount     = 1;
        m_RtPfn.CmdPipelineBarrier(copyCmd,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &acqBarC);

        // (b) drain prior frame's FRUC compute SHADER_READ on m_SwFrucNv12Buf
        // before this frame's TRANSFER_WRITE.
        VkBufferMemoryBarrier preCopyBarC = {};
        preCopyBarC.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        preCopyBarC.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        preCopyBarC.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        preCopyBarC.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBarC.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBarC.buffer = m_SwFrucNv12Buf;
        preCopyBarC.offset = 0;
        preCopyBarC.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(copyCmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &preCopyBarC, 0, nullptr);

        // (c) cmdCopyImageToBuffer: vkf->img[0] (NV12 multi-plane) →
        // m_SwFrucNv12Buf (PLANE_0 @ offset 0, PLANE_1 @ offset W*H).
        const uint32_t hwWc = (uint32_t)frame->width;
        const uint32_t hwHc = (uint32_t)frame->height;
        VkBufferImageCopy regsC[2] = {};
        regsC[0].bufferOffset      = 0;
        regsC[0].bufferRowLength   = hwWc;
        regsC[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        regsC[0].imageSubresource.layerCount = 1;
        regsC[0].imageExtent       = { hwWc, hwHc, 1 };
        regsC[1].bufferOffset      = (VkDeviceSize)hwWc * hwHc;
        regsC[1].bufferRowLength   = hwWc / 2;
        regsC[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        regsC[1].imageSubresource.layerCount = 1;
        regsC[1].imageExtent       = { hwWc / 2, hwHc / 2, 1 };
        m_RtPfn.CmdCopyImageToBuffer(copyCmd, vkf->img[0],
            VK_IMAGE_LAYOUT_GENERAL,
            m_SwFrucNv12Buf, 2, regsC);

        // (d) optional NvOf cmdCopyImage (mirror of original lines ~8004-8086).
        // §J.3.e.2.i.54 (v1.4.119) — 設定本幀 m_NvOfActiveThisFrame (path D path).
        // §J.3.e.2.i.55 (v1.4.120) — helper 整合 Option E throttle (default N=2).
        // 後續 Phase 2B 或 HW chain dispatch site 用此 flag 判斷要不要 marker+push.
        m_NvOfActiveThisFrame = computeNvOfActiveThisFrame();
        if (m_NvOfActiveThisFrame) {
            VkImageMemoryBarrier ofImgBars[2] = {};
            int ofBarCount = 0;
            for (VkImage img : {m_NvOfInputCurr, m_NvOfInputPrev}) {
                if (!m_NvOfTimeline.everHandedOff()) {
                    auto& b = ofImgBars[ofBarCount++];
                    b.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                    b.srcAccessMask       = 0;
                    b.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT
                                          | VK_ACCESS_TRANSFER_READ_BIT
                                          | VK_ACCESS_SHADER_READ_BIT;
                    b.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
                    b.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
                    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.image               = img;
                    b.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
                    b.subresourceRange.baseMipLevel   = 0;
                    b.subresourceRange.levelCount     = 1;
                    b.subresourceRange.baseArrayLayer = 0;
                    b.subresourceRange.layerCount     = 1;
                }
            }
            if (ofBarCount > 0) {
                m_RtPfn.CmdPipelineBarrier(copyCmd,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT
                        | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    0, 0, nullptr, 0, nullptr,
                    (uint32_t)ofBarCount, ofImgBars);
            }
            VkImageCopy ofRegs[2] = {};
            ofRegs[0].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
            ofRegs[0].srcSubresource.layerCount = 1;
            ofRegs[0].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
            ofRegs[0].dstSubresource.layerCount = 1;
            ofRegs[0].extent = { hwWc, hwHc, 1 };
            ofRegs[1].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
            ofRegs[1].srcSubresource.layerCount = 1;
            ofRegs[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
            ofRegs[1].dstSubresource.layerCount = 1;
            ofRegs[1].extent = { hwWc / 2, hwHc / 2, 1 };
            auto pfnCmdCopyImage_pd = (PFN_vkCmdCopyImage)((PFN_vkGetDeviceProcAddr)
                m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr"))(
                m_Device, "vkCmdCopyImage");
            if (pfnCmdCopyImage_pd) {
                pfnCmdCopyImage_pd(copyCmd, vkf->img[0], VK_IMAGE_LAYOUT_GENERAL,
                                   m_NvOfInputCurr, VK_IMAGE_LAYOUT_GENERAL,
                                   2, ofRegs);
            }
        }

        // (e) m_SwFrucNv12Buf TRANSFER_WRITE → SHADER_READ for next submit's
        // nv12rgb compute.  Cross-submit timeline sem provides ordering, but
        // explicit barrier inside copy cmd buffer makes cache flush deterministic.
        VkBufferMemoryBarrier postCopyBarC = {};
        postCopyBarC.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        postCopyBarC.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        postCopyBarC.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        postCopyBarC.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postCopyBarC.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postCopyBarC.buffer = m_SwFrucNv12Buf;
        postCopyBarC.offset = 0;
        postCopyBarC.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(copyCmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 1, &postCopyBarC, 0, nullptr);

        // (f) release barrier on vkf->img[0] (GENERAL → GENERAL, cache flush).
        VkImageMemoryBarrier relBarC = {};
        relBarC.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        relBarC.srcAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        relBarC.dstAccessMask       = 0;
        relBarC.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
        relBarC.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
        relBarC.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        relBarC.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        relBarC.image               = vkf->img[0];
        relBarC.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        relBarC.subresourceRange.baseMipLevel   = 0;
        relBarC.subresourceRange.levelCount     = 1;
        relBarC.subresourceRange.baseArrayLayer = 0;
        relBarC.subresourceRange.layerCount     = 1;
        m_RtPfn.CmdPipelineBarrier(copyCmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, nullptr, 0, nullptr, 1, &relBarC);

        VkResult endCopyVr = m_RtPfn.EndCommandBuffer(copyCmd);
        if (endCopyVr != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-PATH-D] vkEndCommandBuffer (copy) failed (%d)", (int)endCopyVr);
            if (vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }

        // Submit copy cmd buffer: wait vkf->sem[0]@V (decode-done from FFmpeg),
        // signal vkf->sem[0]@V+1 (release-to-pool) + m_CopyDoneSem@N (chain
        // to main submit).  No fence — main submit's slot fence covers the
        // whole frame's GPU work for next slot's reuse purposes.
        VkSemaphore     copyWaitSems[1]   = { vkf->sem[0] };
        VkPipelineStageFlags copyWaitMasks[1] = { VK_PIPELINE_STAGE_TRANSFER_BIT };
        uint64_t        copyWaitVals[1]   = { vkf->sem_value[0] };
        VkSemaphore     copySigSems[2]    = { vkf->sem[0], m_CopyDoneSem };
        uint64_t        copySigVals[2]    = { vkf->sem_value[0] + 1, pathDCopyDoneVal };
        VkTimelineSemaphoreSubmitInfo copyTssi = {};
        copyTssi.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        copyTssi.waitSemaphoreValueCount   = 1;
        copyTssi.pWaitSemaphoreValues      = copyWaitVals;
        copyTssi.signalSemaphoreValueCount = 2;
        copyTssi.pSignalSemaphoreValues    = copySigVals;
        VkSubmitInfo copySi = {};
        copySi.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        copySi.pNext                = &copyTssi;
        copySi.waitSemaphoreCount   = 1;
        copySi.pWaitSemaphores      = copyWaitSems;
        copySi.pWaitDstStageMask    = copyWaitMasks;
        copySi.commandBufferCount   = 1;
        copySi.pCommandBuffers      = &copyCmd;
        copySi.signalSemaphoreCount = 2;
        copySi.pSignalSemaphores    = copySigSems;
        VkResult vrCopy;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            vrCopy = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &copySi, VK_NULL_HANDLE);
        }
        if (vrCopy != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-PATH-D] copy QueueSubmit failed (%d)", (int)vrCopy);
            if (vrCopy == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);  // §REVIEW-1215 R067：補記 device lost（同單一 cmd 路徑）
            if (vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }

        // Mirror existing post-submit AVVkFrame state update (was at line ~8540).
        // sem signal value bump must happen WHILE locked so subsequent FFmpeg
        // pool readers see the new value.  After this, FFmpeg can reuse the
        // pool image as soon as GPU reaches sem_value[0]+1 (a few hundred us).
        vkf->access[0]     = (VkAccessFlagBits)0;
        vkf->layout[0]     = VK_IMAGE_LAYOUT_GENERAL;
        vkf->sem_value[0] += 1;

        // Unlock AVFrame — submit 1 is the only thing that touches vkf
        // metadata.  Submit 2 doesn't reference vkf at all.
        if (vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);

        static std::atomic<bool> s_pathDLogged{false};
        bool exp = false;
        if (s_pathDLogged.compare_exchange_strong(exp, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-PATH-D] active: image copy + sem signal in copy "
                "cmd buffer; main cmd buffer skips vkf->img[0] access. "
                "AVFrame pool can recycle pool image after ~100us copy GPU work.");
        }
    }

    // ===========================================================
    // §J.3.e.2.i.10 Phase 2B step 5-6 (v1.4.56) — 3-cmd-buf split path
    // ===========================================================
    //
    // phase2BActive gate (computed above) guarantees:
    //   • DUAL present + Path D copy submit just ran (vkf released)
    //   • RIFE β.5.1 path (1× inference @ t=0.5)
    //   • pre/cmp/post cmd buffers + m_ComputeTimelineSem alloc'd
    //
    // Submit chain (v1.4.56 — ALL submits on graphics queue;
    //               v1.4.57 will retarget cmpCmd to m_ComputeQueue):
    //   1. (already submitted) Path D copy → vkf sem + m_CopyDoneSem@N
    //   2. preCmd  : wait copy + acquire[A,B],   signal compute@V_pre
    //   3. cmpCmd  : wait compute@V_pre,         signal compute@V_post
    //   4. postCmd : wait compute@V_post,        signal renderDone[A,B] + fence
    //
    // Single-cmd path (env=0 / phase2BActive=false) untouched below.
    if (phase2BActive) {
        const uint64_t computeV_pre  = m_AsyncComputeNext.fetch_add(2, std::memory_order_acq_rel);
        const uint64_t computeV_post = computeV_pre + 1;

        VkCommandBuffer preCmd  = m_SlotPreCmdBuf[slot];
        VkCommandBuffer cmpCmd  = m_ComputeCmdBuf[slot];
        VkCommandBuffer postCmd = m_SlotPostCmdBuf[slot];

        m_RtPfn.ResetCommandBuffer(preCmd, 0);
        m_RtPfn.ResetCommandBuffer(cmpCmd, 0);
        m_RtPfn.ResetCommandBuffer(postCmd, 0);

        VkCommandBufferBeginInfo cbbi2B = {};
        cbbi2B.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi2B.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        m_RtPfn.BeginCommandBuffer(preCmd,  &cbbi2B);
        m_RtPfn.BeginCommandBuffer(cmpCmd,  &cbbi2B);
        m_RtPfn.BeginCommandBuffer(postCmd, &cbbi2B);

        auto getDevPaP2B = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdBindPipeline_p2b    = (PFN_vkCmdBindPipeline)getDevPaP2B(m_Device, "vkCmdBindPipeline");
        auto pfnCmdBindDescSets_p2b    = (PFN_vkCmdBindDescriptorSets)getDevPaP2B(m_Device, "vkCmdBindDescriptorSets");
        auto pfnCmdPushConst_p2b       = (PFN_vkCmdPushConstants)getDevPaP2B(m_Device, "vkCmdPushConstants");
        auto pfnCmdDispatch_p2b        = (PFN_vkCmdDispatch)getDevPaP2B(m_Device, "vkCmdDispatch");
        auto pfnCmdPipelineBarrier_p2b = (PFN_vkCmdPipelineBarrier)getDevPaP2B(m_Device, "vkCmdPipelineBarrier");
        auto pfnCmdCopyBuffer_p2b      = (PFN_vkCmdCopyBuffer)getDevPaP2B(m_Device, "vkCmdCopyBuffer");
        auto pfnCmdResetQueryPool_p2b  = (PFN_vkCmdResetQueryPool)getDevPaP2B(m_Device, "vkCmdResetQueryPool");
        auto pfnCmdWriteTimestamp_p2b  = (PFN_vkCmdWriteTimestamp)getDevPaP2B(m_Device, "vkCmdWriteTimestamp");
        auto pfnGetQueryPoolResults_p2b = (PFN_vkGetQueryPoolResults)getDevPaP2B(m_Device, "vkGetQueryPoolResults");

        // §J.3.e.2.i.10 Phase 2B (v1.4.59) GPU profiling — read previous
        // pass's 6 timestamps for THIS p2b timer slot (slot fence already
        // wait above guarantees the GPU finished the prior phase2BActive
        // chain that wrote them).  Then accumulate + log every 60 samples.
        const uint32_t p2bTimerSlot = m_Phase2BTimerSlot;
        const uint32_t p2bTimerBase = p2bTimerSlot * 6;
        if (m_Phase2BTimerPool && pfnGetQueryPoolResults_p2b
            && m_Phase2BTimerArmed[p2bTimerSlot]) {
            uint64_t ts[6] = {};
            VkResult qrP2B = pfnGetQueryPoolResults_p2b(m_Device, m_Phase2BTimerPool,
                p2bTimerBase, 6, sizeof(ts), ts, sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT);
            if (qrP2B == VK_SUCCESS && ts[5] >= ts[0]) {
                const double ns2us = m_FrucTimerNsPerTick / 1000.0;
                const double thisFrameChainUs = (double)(ts[5] - ts[0]) * ns2us;
                m_Phase2BGpuPreUsAccum   += (double)(ts[1] - ts[0]) * ns2us;
                m_Phase2BGpuCmpUsAccum   += (double)(ts[3] - ts[2]) * ns2us;
                m_Phase2BGpuPostUsAccum  += (double)(ts[5] - ts[4]) * ns2us;
                m_Phase2BGpuTotalUsAccum += thisFrameChainUs;
                m_Phase2BGpuCount++;
                // §RIFE-TIER-BLIND：把非同步運算的耗時餵給自動檔位與效能資訊；
                // 不在這裡呼叫 runAutotierTransition()（renderFrame 開頭每幀已叫過一次）。
                // 只算補幀本身用掉的 GPU 時間（preCmd＋cmpCmd）：ts[5]-ts[0] 會把 postCmd 等 swapchain（垂直同步）與
                // 跨佇列交接的等待也算進去，快的卡也會被判成太慢。postCmd 也不算：它除了 warp 與 curr→prev 複製（約 0.6 ms），
                // 還有 overlay、兩個 render pass 與放大，那些不是 RIFE 的成本；「太慢」的門檻（RifeTierPolicy 的 0.90）
                // 是照另一條路徑不含 render pass 的五段時間訂的，把它們算進來會讓剛好放得下的卡被關掉 RIFE。
                // 跨佇列的時間戳可能倒退，夾成 0。推論那一段量出來是 0（運算佇列的時間戳無效）時量不到推論本身，
                // 退回整段時間（寧可高估）
                const auto p2bDur = [](uint64_t a, uint64_t b) -> uint64_t { return (b >= a) ? (b - a) : 0; };
                const uint64_t p2bCmpTicks = p2bDur(ts[2], ts[3]);
                const double p2bBusyMs = (p2bCmpTicks > 0)
                    ? (double)(p2bDur(ts[0], ts[1]) + p2bCmpTicks) * ns2us / 1000.0
                    : thisFrameChainUs / 1000.0;
                recordChainSampleMs(p2bBusyMs, true);
                if (m_Phase2BGpuCount >= 60) {
                    const double n = (double)m_Phase2BGpuCount;
                    const double avgPre   = m_Phase2BGpuPreUsAccum   / n;
                    const double avgCmp   = m_Phase2BGpuCmpUsAccum   / n;
                    const double avgPost  = m_Phase2BGpuPostUsAccum  / n;
                    const double avgTot   = m_Phase2BGpuTotalUsAccum / n;
                    const double serial   = avgPre + avgCmp + avgPost;
                    const double saving   = serial - avgTot;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-PHASE2B-PROF] preCmd=%.0fus cmpCmd=%.0fus "
                        "postCmd=%.0fus chain=%.0fus serial_sum=%.0fus "
                        "parallel_saving=%.0fus (n=%d, mean over last 60 frames)",
                        avgPre, avgCmp, avgPost, avgTot, serial, saving,
                        m_Phase2BGpuCount);
                    m_Phase2BGpuPreUsAccum   = 0.0;
                    m_Phase2BGpuCmpUsAccum   = 0.0;
                    m_Phase2BGpuPostUsAccum  = 0.0;
                    m_Phase2BGpuTotalUsAccum = 0.0;
                    m_Phase2BGpuCount        = 0;
                }
            }
        }
        m_Phase2BTimerSlot = (m_Phase2BTimerSlot + 1) % kFrucFramesInFlight;

        // §J.3.e.2.i.10 Phase 2B (v1.4.59) GPU profiling — reset 6 query
        // slots in preCmd; each cmd buf writes its start timestamp at
        // TOP_OF_PIPE.  Cross-queue write ordering is guaranteed by the
        // timeline-sem chain (preCmd reset/write → cmpCmd wait+write →
        // postCmd wait+write); per spec, reset+write must observe in-cmd
        // execution order but may live in different queues.
        if (m_Phase2BTimerPool && pfnCmdResetQueryPool_p2b && pfnCmdWriteTimestamp_p2b) {
            pfnCmdResetQueryPool_p2b(preCmd, m_Phase2BTimerPool, p2bTimerBase, 6);
            pfnCmdWriteTimestamp_p2b(preCmd,  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      m_Phase2BTimerPool, p2bTimerBase + 0);
            pfnCmdWriteTimestamp_p2b(cmpCmd,  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      m_Phase2BTimerPool, p2bTimerBase + 2);
            pfnCmdWriteTimestamp_p2b(postCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      m_Phase2BTimerPool, p2bTimerBase + 4);
        }

        const uint32_t hwW = (uint32_t)frame->width;
        const uint32_t hwH = (uint32_t)frame->height;

        // ---- preCmd: Stage 0 (nv12rgb compute) + RIFE bilinear DOWN ----
        // (image→buffer copy already done in Path D copy submit; preCmd
        // skips image-related barriers.  m_SwFrucNv12Buf left in
        // SHADER_READ by Path D postCopyBarC.)
        pfnCmdBindPipeline_p2b(preCmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNv12RgbPipeline);
        pfnCmdBindDescSets_p2b(preCmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_FrucNv12RgbPipeLay,
                               0, 1, &m_FrucNv12RgbDescSetNative, 0, nullptr);
        struct { int w, h, uvByteOffset, _pad; } pcN_p2b = {
            (int)hwW, (int)hwH, (int)(hwW * hwH), 0
        };
        pfnCmdPushConst_p2b(preCmd, m_FrucNv12RgbPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(pcN_p2b), &pcN_p2b);
        pfnCmdDispatch_p2b(preCmd, (hwW + 7) / 8, (hwH + 7) / 8, 1);
        {
            VkBufferMemoryBarrier b = {};
            b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.buffer = m_FrucCurrRgbBuf;
            b.size = VK_WHOLE_SIZE;
            pfnCmdPipelineBarrier_p2b(preCmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                0, 0, nullptr, 1, &b, 0, nullptr);
        }
        if (!recordRifeDown(preCmd, hwW, hwH, slot)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B recordRifeDown FAILED — "
                "permanently falling back to single-cmd path");
            m_RtPfn.EndCommandBuffer(preCmd);
            m_RtPfn.EndCommandBuffer(cmpCmd);
            m_RtPfn.EndCommandBuffer(postCmd);
            // Demote the gate for this session so we don't keep half-recording.
            m_AsyncComputeAvailable = false;
            // Fall through to single-cmd path below by re-acquiring frame
            // state — but we've already done the path D copy submit which
            // unlocked vkf, so it's safer to just bail this frame.
            return;
        }
        if (m_Phase2BTimerPool && pfnCmdWriteTimestamp_p2b) {
            pfnCmdWriteTimestamp_p2b(preCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      m_Phase2BTimerPool, p2bTimerBase + 1);
        }
        m_RtPfn.EndCommandBuffer(preCmd);

        // ---- cmpCmd: RIFE inference (graphics queue in v1.4.56) ----
        if (!recordRifeInferOnCompute(cmpCmd, hwW, hwH, slot)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B recordRifeInferOnCompute "
                "FAILED — disabling Phase 2B for this session");
            m_RtPfn.EndCommandBuffer(cmpCmd);
            m_RtPfn.EndCommandBuffer(postCmd);
            m_AsyncComputeAvailable = false;
            return;
        }
        if (m_Phase2BTimerPool && pfnCmdWriteTimestamp_p2b) {
            pfnCmdWriteTimestamp_p2b(cmpCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      m_Phase2BTimerPool, p2bTimerBase + 3);
        }
        m_RtPfn.EndCommandBuffer(cmpCmd);

        // ---- postCmd: warp + Stage 4 + render passes ----
        if (!recordRifeWarp(postCmd, hwW, hwH, slot)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B recordRifeWarp FAILED");
            m_RtPfn.EndCommandBuffer(postCmd);
            m_AsyncComputeAvailable = false;
            return;
        }

        // Stage 4: curr→prev copy (mirror runFrucComputeChain end-block).
        {
            VkBufferMemoryBarrier b1 = {};
            b1.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            b1.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.buffer = m_FrucCurrRgbBuf;
            b1.size = VK_WHOLE_SIZE;
            pfnCmdPipelineBarrier_p2b(postCmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, nullptr, 1, &b1, 0, nullptr);
            VkBufferMemoryBarrier b2 = b1;
            b2.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b2.buffer = m_FrucPrevRgbBuf;
            pfnCmdPipelineBarrier_p2b(postCmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, nullptr, 1, &b2, 0, nullptr);
        }
        {
            VkBufferCopy cpy = {};
            cpy.size = (VkDeviceSize)hwW * hwH * 3 * sizeof(float);
            pfnCmdCopyBuffer_p2b(postCmd, m_FrucCurrRgbBuf, m_FrucPrevRgbBuf, 1, &cpy);
        }
        {
            // m_FrucPrevRgbBuf TRANSFER_WRITE → SHADER_READ for next frame's
            // RIFE DOWN read.
            VkBufferMemoryBarrier b = {};
            b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.buffer = m_FrucPrevRgbBuf;
            b.size = VK_WHOLE_SIZE;
            pfnCmdPipelineBarrier_p2b(postCmd,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                0, 0, nullptr, 1, &b, 0, nullptr);
        }

        // Overlay drain + upload (cmdCopyBufferToImage must be outside render pass).
        drainOverlayStash();
        uploadPendingOverlay(postCmd);

        // SHADER_WRITE → FRAGMENT_SHADER_READ for interp/curr (real path uses
        // m_FrucCurrRgbBuf via m_RealCurrRgbDescSet — useCrgbForReal=true
        // is guaranteed by phase2BActive gate).
        {
            VkBufferMemoryBarrier rgbBars[2] = {};
            rgbBars[0].sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            rgbBars[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            rgbBars[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            rgbBars[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            rgbBars[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            rgbBars[0].buffer = m_FrucInterpRgbBuf;
            rgbBars[0].size   = VK_WHOLE_SIZE;
            rgbBars[1] = rgbBars[0];
            // m_FrucCurrRgbBuf already in TRANSFER_READ from Stage 4 barrier
            // above; the fragment shader needs SHADER_READ.  Use a separate
            // transition for it.
            rgbBars[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            rgbBars[1].buffer = m_FrucCurrRgbBuf;
            pfnCmdPipelineBarrier_p2b(postCmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0, 0, nullptr, 2, rgbBars, 0, nullptr);
        }

        VkClearValue clearVal_p2b = {};
        clearVal_p2b.color.float32[3] = 1.0f;
        // §VKFIX：Path D 兩張都讀 RGB buffer，同一個週期共用一個放大決定。
        const bool fastCycleD = fastUpscaleUsable((int)hwW, (int)hwH);
        bool pathInterpFastD = false;

        // Interp render pass on imgIdxA (DUAL midpoint).
        {
            VkRenderPassBeginInfo rpbiA = {};
            rpbiA.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpbiA.renderPass           = m_RenderPass;
            rpbiA.framebuffer          = m_Framebuffers[imgIdxA];
            rpbiA.renderArea.extent    = m_SwapchainExtent;
            rpbiA.clearValueCount      = 1;
            rpbiA.pClearValues         = &clearVal_p2b;
            // §REVIEW-1203 #40：Path D（phase2B）之前完全沒寫放大 timestamp，選檔器量不到成本、
            // 永遠停在試探的第一檔。補幀幀＋真實幀都量，加總和其他路徑同一個定義。
            writeUpscaleTimestamp(postCmd, true);
            const bool fastInterp = fastCycleD && dispatchFastUpscale(postCmd, 0, (int)hwW, (int)hwH);
            pathInterpFastD = fastInterp;
            m_RtPfn.CmdBeginRenderPass(postCmd, &rpbiA, VK_SUBPASS_CONTENTS_INLINE);
            if (fastInterp) {
                drawFastUpscaleBlit(postCmd);
            } else {
                m_RtPfn.CmdBindPipeline(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
                m_RtPfn.CmdBindDescriptorSets(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                              m_InterpPipelineLayout, 0,
                                              1, &m_InterpDescSet, 0, nullptr);
                struct { int srcW, srcH, upscaleMode, _pad; } pcInterp = {
                    (int)hwW, (int)hwH, m_UpscaleMode, 0
                };
                pfnCmdPushConst_p2b(postCmd, m_InterpPipelineLayout,
                                    VK_SHADER_STAGE_FRAGMENT_BIT,
                                    0, sizeof(pcInterp), &pcInterp);
                m_RtPfn.CmdDraw(postCmd, 3, 1, 0, 0);
            }
            writeUpscaleTimestamp(postCmd, false);  // 只量放大，不含 overlay
            drawOverlayInRenderPass(postCmd);
            m_RtPfn.CmdEndRenderPass(postCmd);
        }

        // Real-frame render pass on imgIdxB — useCrgbForReal route (m_InterpPipeline
        // + m_RealCurrRgbDescSet reads m_FrucCurrRgbBuf).
        {
            VkRenderPassBeginInfo rpbiB = {};
            rpbiB.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpbiB.renderPass           = m_RenderPass;
            rpbiB.framebuffer          = m_Framebuffers[imgIdxB];
            rpbiB.renderArea.extent    = m_SwapchainExtent;
            rpbiB.clearValueCount      = 1;
            rpbiB.pClearValues         = &clearVal_p2b;
            writeUpscaleTimestamp(postCmd, true);
            const bool fastReal = fastCycleD && dispatchFastUpscale(postCmd, 2, (int)hwW, (int)hwH);
            noteUpscalePaths(pathInterpFastD ? 1 : 0, pathInterpFastD ? 0 : 1, fastReal);
            m_RtPfn.CmdBeginRenderPass(postCmd, &rpbiB, VK_SUBPASS_CONTENTS_INLINE);
            if (fastReal) {
                drawFastUpscaleBlit(postCmd);
            } else {
                m_RtPfn.CmdBindPipeline(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
                m_RtPfn.CmdBindDescriptorSets(postCmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                              m_InterpPipelineLayout, 0,
                                              1, &m_RealCurrRgbDescSet, 0, nullptr);
                struct { int srcW, srcH, upscaleMode, _pad; } pcReal = {
                    (int)hwW, (int)hwH, m_UpscaleMode, 0
                };
                pfnCmdPushConst_p2b(postCmd, m_InterpPipelineLayout,
                                    VK_SHADER_STAGE_FRAGMENT_BIT,
                                    0, sizeof(pcReal), &pcReal);
                m_RtPfn.CmdDraw(postCmd, 3, 1, 0, 0);
            }
            writeUpscaleTimestamp(postCmd, false);  // 只量放大，不含 overlay
            drawOverlayInRenderPass(postCmd);
            m_RtPfn.CmdEndRenderPass(postCmd);
        }

        // releaseBar on vkf->img[0] already done in Path D copy submit; skip.
        if (m_Phase2BTimerPool && pfnCmdWriteTimestamp_p2b) {
            pfnCmdWriteTimestamp_p2b(postCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      m_Phase2BTimerPool, p2bTimerBase + 5);
        }
        m_RtPfn.EndCommandBuffer(postCmd);

        // ---- Submit 4-chain (path D copy submit already done above) ----
        // §J.3.e.2.i.10 Phase 2B step 5-6 — v1.4.56 routes ALL three submits
        // through m_GraphicsQueue (s_VkFrucQueueLock).  v1.4.57 will switch
        // the cmpCmd submit to m_ComputeQueue (s_VkFrucComputeLock).
        //
        // preCmd submit: wait CopyDoneSem@N, signal compute@V_pre.
        //                acquireSems wait moved to postCmd (only the render
        //                pass cares about swapchain image availability).
        {
            VkSemaphore     waitS[1] = { m_CopyDoneSem };
            VkPipelineStageFlags waitM[1] = { VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT };
            uint64_t        waitV[1] = { pathDCopyDoneVal };
            VkSemaphore     sigS[1]  = { m_ComputeTimelineSem };
            uint64_t        sigV[1]  = { computeV_pre };
            VkTimelineSemaphoreSubmitInfo tssi = {};
            tssi.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssi.waitSemaphoreValueCount   = 1;
            tssi.pWaitSemaphoreValues      = waitV;
            tssi.signalSemaphoreValueCount = 1;
            tssi.pSignalSemaphoreValues    = sigV;
            VkSubmitInfo si = {};
            si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.pNext                = &tssi;
            si.waitSemaphoreCount   = 1;
            si.pWaitSemaphores      = waitS;
            si.pWaitDstStageMask    = waitM;
            si.commandBufferCount   = 1;
            si.pCommandBuffers      = &preCmd;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores    = sigS;
            VkResult vrPre;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrPre = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, VK_NULL_HANDLE);
            }
            if (vrPre != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B preCmd submit failed (%d)", (int)vrPre);
                if (vrPre == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);  // §REVIEW-1215 R067：補記 device lost
                return;
            }
        }
        // cmpCmd submit: wait compute@V_pre, signal compute@V_post.
        //   runInferenceGpuFlow's first op is vkCmdCopyBuffer (TRANSFER) so
        //   the wait stage mask is TRANSFER.  v1.4.57: now routed to
        //   m_ComputeQueue under s_VkFrucComputeLock — async compute path
        //   actually parallelises with graphics submits.  Cross-queue sync
        //   relies on:
        //     • m_ComputeTimelineSem (timeline binary across QFs, Phase 2A)
        //     • CONCURRENT sharing on cross-queue buffers (Phase 2B v1.4.55):
        //       m_RifeDownPrev/Curr/Interp, m_RifeFlow/MaskOutBuf
        //     • VulkanCtx::computeQueue/Family set to m_Compute* when
        //       asyncCtxActive (Phase 2B v1.4.55)
        {
            VkPipelineStageFlags waitM[1] = { VK_PIPELINE_STAGE_TRANSFER_BIT };
            VkSemaphore     waitS[1] = { m_ComputeTimelineSem };
            uint64_t        waitV[1] = { computeV_pre };
            VkSemaphore     sigS[1]  = { m_ComputeTimelineSem };
            uint64_t        sigV[1]  = { computeV_post };
            VkTimelineSemaphoreSubmitInfo tssi = {};
            tssi.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssi.waitSemaphoreValueCount   = 1;
            tssi.pWaitSemaphoreValues      = waitV;
            tssi.signalSemaphoreValueCount = 1;
            tssi.pSignalSemaphoreValues    = sigV;
            VkSubmitInfo si = {};
            si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.pNext                = &tssi;
            si.waitSemaphoreCount   = 1;
            si.pWaitSemaphores      = waitS;
            si.pWaitDstStageMask    = waitM;
            si.commandBufferCount   = 1;
            si.pCommandBuffers      = &cmpCmd;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores    = sigS;
            VkResult vrCmp;
            {
                // §J.3.e.2.i.10 Phase 2B step 5-6 (v1.4.57) — independent
                // lock from s_VkFrucQueueLock so the compute QF submit
                // doesn't serialise behind concurrent ffmpeg / graphics
                // submits — that would defeat the parallelism we want.
                std::lock_guard<std::mutex> lk(s_VkFrucComputeLock);
                vrCmp = m_RtPfn.QueueSubmit(m_ComputeQueue, 1, &si, VK_NULL_HANDLE);
            }
            if (vrCmp != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B cmpCmd submit failed (%d)", (int)vrCmp);
                if (vrCmp == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);  // §REVIEW-1215 R067：補記 device lost
                return;
            }
        }
        // postCmd submit: wait compute@V_post + acquireSem[A,B], signal
        //                  renderDone[A,B] + fence.
        //   recordRifeWarp's first op is COMPUTE_SHADER (warp dispatch); the
        //   downstream render pass is FRAGMENT_SHADER; Stage 4 + curr→prev
        //   copy is TRANSFER; cover all three in the compute@V_post wait mask.
        //   acquireSems block only the COLOR_ATTACHMENT_OUTPUT stage (render
        //   pass writes), per swapchain image semantics.
        {
            VkPipelineStageFlags waitM[3] = {
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                    | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                    | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
            };
            VkSemaphore     waitS[3] = { m_ComputeTimelineSem,
                                          m_SlotAcquireSem[slot][0],
                                          m_SlotAcquireSem[slot][1] };
            uint64_t        waitV[3] = { computeV_post, 0, 0 };
            VkSemaphore     sigS[2]  = { m_SwapchainRenderDoneSem[imgIdxA],
                                          m_SwapchainRenderDoneSem[imgIdxB] };
            uint64_t        sigV[2]  = { 0, 0 };
            VkTimelineSemaphoreSubmitInfo tssi = {};
            tssi.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssi.waitSemaphoreValueCount   = 3;
            tssi.pWaitSemaphoreValues      = waitV;
            tssi.signalSemaphoreValueCount = 2;
            tssi.pSignalSemaphoreValues    = sigV;
            VkSubmitInfo si = {};
            si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.pNext                = &tssi;
            si.waitSemaphoreCount   = 3;
            si.pWaitSemaphores      = waitS;
            si.pWaitDstStageMask    = waitM;
            si.commandBufferCount   = 1;
            si.pCommandBuffers      = &postCmd;
            si.signalSemaphoreCount = 2;
            si.pSignalSemaphores    = sigS;
            VkResult vrPost;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
                vrPost = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
            }
            if (vrPost != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B postCmd submit failed (%d)", (int)vrPost);
                if (vrPost == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);  // §REVIEW-1215 R067：補記 device lost
                return;
            }
        }

        static std::atomic<bool> s_phase2BLogged{false};
        bool expP2B = false;
        if (s_phase2BLogged.compare_exchange_strong(expP2B, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B wiring active: 3-cmd-buf "
                "chain (gfx-pre → CMP(QF=%u) → gfx-post), timeline V_pre=%llu "
                "V_post=%llu — async-compute parallel with graphics (v1.4.57)",
                (unsigned)m_ComputeQueueFamily,
                (unsigned long long)computeV_pre,
                (unsigned long long)computeV_post);
        }

        // ---- NV-OF marker + execute (mirror of single-cmd path at ~8865) ----
        // Path D copy submit already populated m_NvOfInputCurr; here we
        // fire the OF queue execute and swap input handles, identical to
        // single-cmd path so NV-OF state stays in sync across env toggles.
        // §J.3.e.2.i.54 (v1.4.119) — m_NvOfActiveThisFrame 在 path D copy 處設定.
        // 若 worker 還在跑上一筆 → path D 已 skip NvOf copy → 這邊 marker+push
        // 也要 skip (不然 worker 拿 stale data). Frame-0 swap 不受影響 (in-flight
        // 此時=0). Frame N 內 m_NvOfActiveThisFrame 同 path D copy 一致.
        if (m_NvOfActiveThisFrame && m_NvOfFuncList) {
            static thread_local uint32_t s_NvOfFrameCountP2B = 0;
            const uint32_t frameNumP2B = s_NvOfFrameCountP2B++;
            if (frameNumP2B == 0) {
                std::swap(m_NvOfInputCurr,    m_NvOfInputPrev);
                std::swap(m_NvOfInputCurrMem, m_NvOfInputPrevMem);
                std::swap(m_NvOfHandleCurr,   m_NvOfHandlePrev);
            }
            if (frameNumP2B > 0) {
                const NvOfTimeline::Ticket ticket = m_NvOfTimeline.next();
                VkTimelineSemaphoreSubmitInfo tsMark = {};
                tsMark.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
                tsMark.signalSemaphoreValueCount = 1;
                tsMark.pSignalSemaphoreValues    = &ticket.in;
                VkSubmitInfo siMark = {};
                siMark.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                siMark.pNext                = &tsMark;
                siMark.commandBufferCount   = 0;
                siMark.signalSemaphoreCount = 1;
                siMark.pSignalSemaphores    = &m_NvOfTimelineSem;
                VkResult vrMark;
                {
                    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                    vrMark = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &siMark, VK_NULL_HANDLE);
                }
                if (vrMark == VK_SUCCESS) {
                    m_NvOfTimeline.markerSubmitted(ticket);
                    // §J.3.e.2.i.53 (v1.4.118) — Phase 2B path: dispatch to worker
                    // thread (off render thread to消 1-15ms SDK CPU latency).
                    if (nvOfWorkerSubmit(ticket,
                                         m_NvOfHandleCurr, m_NvOfHandlePrev, m_NvOfHandleFlow)) {
                        m_NvOfTimeline.handedOff(ticket);
                        std::swap(m_NvOfInputCurr,    m_NvOfInputPrev);
                        std::swap(m_NvOfInputCurrMem, m_NvOfInputPrevMem);
                        std::swap(m_NvOfHandleCurr,   m_NvOfHandlePrev);
                        // §J.3.e.2.i.48 (v1.4.112) — flow ping-pong swap
                        std::swap(m_NvOfFlowImage,    m_NvOfFlowImagePrev);
                        std::swap(m_NvOfFlowImageMem, m_NvOfFlowImagePrevMem);
                        std::swap(m_NvOfHandleFlow,   m_NvOfHandleFlowPrev);
                    }
                } else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC-NVOF] §J.3.e.2.i.10 Phase 2B marker "
                                "QueueSubmit failed vr=%d", (int)vrMark);
                }
            }
        }

        // ---- Present (DUAL only — TRIPLE excluded by gate) ----
        {
            VkPresentInfoKHR piA = {};
            piA.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            piA.waitSemaphoreCount = 1;
            piA.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxA];
            piA.swapchainCount     = 1;
            piA.pSwapchains        = &m_Swapchain;
            piA.pImageIndices      = &imgIdxA;
            VkResult vrPA;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrPA = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
            }
            if (vrPA != VK_SUCCESS && vrPA != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B present(interp) returned %d", (int)vrPA);
            }
            VkPresentInfoKHR piB = {};
            piB.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            piB.waitSemaphoreCount = 1;
            piB.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxB];
            piB.swapchainCount     = 1;
            piB.pSwapchains        = &m_Swapchain;
            piB.pImageIndices      = &imgIdxB;
            VkResult vrPB;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrPB = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
            }
            if (vrPB != VK_SUCCESS && vrPB != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] §J.3.e.2.i.10 Phase 2B present(real) returned %d", (int)vrPB);
            }
            notePresentResult("HW phase2B present", vrPB);
        }

        // AVFrame state already updated + unlocked in Path D copy submit
        // (mandatory pathDActive prereq).  Nothing else to do.

        // §J.3.e.2.i.10 Phase 2B (v1.4.59) — mark this p2b timer slot armed
        // so next time the same slot rotates around we read its 6 timestamps.
        // Submit succeeded → GPU will write them.
        if (m_Phase2BTimerPool) {
            m_Phase2BTimerArmed[p2bTimerSlot] = true;
        }
        return;
    }

    // §J.3.e.2.i.29 (v1.4.91) — FRUC chain async compute wiring (HW path).
    //
    // Mirror v1.4.90 SW path (renderFrameSw §J.3.e.2.i.28) into renderFrame
    // (HW path).  Differences vs SW path:
    //   * NV12 source: vkf->img[0] (DPB image, GENERAL layout) instead of
    //     m_SwUploadImage (SW upload, SHADER_READ_ONLY).
    //   * partA acquireBar 對 vkf->img[0] (TOP_OF_PIPE → SHADER_READ +
    //     TRANSFER_READ, GENERAL layout — see HW path B1a comment for
    //     NV-driver layout-tracker workaround).
    //   * partA submit 額外 signal vkf->sem[0]@V+1 給 ffmpeg pool 重用 vkf.
    //   * partC 結尾 releaseBar (vkf->img[0] GENERAL→GENERAL cache flush)
    //     給 ffmpeg next decode.
    //   * AVVkFrame state update (vkf->layout/access/sem_value) + unlock_frame
    //     在 partA submit 成功後執行.
    //
    // 任何 record / submit 失敗 → demote m_FrucChainAsyncAvailable=false +
    // unlock vkf (如果尚未 unlock) + return.
    if (frucChainAsyncActiveHw) {
        VkCommandBuffer preCmd  = m_SlotPreCmdBuf[slot];
        VkCommandBuffer cmpCmd  = m_ComputeCmdBuf[slot];
        VkCommandBuffer postCmd = m_SlotPostCmdBuf[slot];

        m_RtPfn.ResetCommandBuffer(preCmd, 0);
        m_RtPfn.ResetCommandBuffer(postCmd, 0);
        // (cmpCmd reset+begin+end 全在 recordFrucChainOnCompute 內.)

        VkCommandBufferBeginInfo cbbi2D = {};
        cbbi2D.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi2D.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        const uint32_t hwW = (uint32_t)frame->width;
        const uint32_t hwH = (uint32_t)frame->height;

        // §J.3.e.2.i.33 (v1.4.95) — frucChainAsyncActiveHw GPU benchmark.
        // Resolve query pool PFNs + read previous pass's 4 timestamps for
        // THIS slot (slot fence wait at 11000+ guarantees GPU finished prior
        // chain that wrote them).  Accumulate + log every 60 samples.
        auto getDevPaFCA = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdResetQueryPool_fca  = (PFN_vkCmdResetQueryPool)getDevPaFCA(m_Device, "vkCmdResetQueryPool");
        auto pfnCmdWriteTimestamp_fca  = (PFN_vkCmdWriteTimestamp)getDevPaFCA(m_Device, "vkCmdWriteTimestamp");
        auto pfnGetQueryPoolResults_fca = (PFN_vkGetQueryPoolResults)getDevPaFCA(m_Device, "vkGetQueryPoolResults");

        const uint32_t fcaTimerSlot = m_FrucChainAsyncTimerSlot;
        const uint32_t fcaTimerBase = fcaTimerSlot * 6;
        if (m_FrucChainAsyncTimerPool && pfnGetQueryPoolResults_fca
            && m_FrucChainAsyncTimerArmed[fcaTimerSlot]) {
            uint64_t ts[6] = {};
            VkResult qrFCA = pfnGetQueryPoolResults_fca(m_Device, m_FrucChainAsyncTimerPool,
                fcaTimerBase, 6, sizeof(ts), ts, sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT);
            if (qrFCA == VK_SUCCESS && ts[5] >= ts[0]) {
                const double ns2us = m_FrucTimerNsPerTick / 1000.0;
                // ts[2]/ts[3] cross-QF (compute), 跟 ts[1]/ts[4] 比較依賴
                // driver clock sync.  保險 clamp 為 0 if cross-QF 顯示負差
                // (driver clock skew between QFs).
                auto safeDur = [](uint64_t a, uint64_t b) -> uint64_t {
                    return (b >= a) ? (b - a) : 0;
                };
                m_FrucChainAsyncGpuPartAUsAccum   += (double)safeDur(ts[0], ts[1]) * ns2us;
                m_FrucChainAsyncGpuCmpDurUsAccum  += (double)safeDur(ts[2], ts[3]) * ns2us;
                m_FrucChainAsyncGpuCmpWaitUsAccum += (double)safeDur(ts[1], ts[4]) * ns2us;
                m_FrucChainAsyncGpuPartCUsAccum   += (double)safeDur(ts[4], ts[5]) * ns2us;
                m_FrucChainAsyncGpuTotalUsAccum   += (double)safeDur(ts[0], ts[5]) * ns2us;
                m_FrucChainAsyncGpuCount++;

                // §J.3.e.2.i.45 (v1.4.109) — handoff-aware sync fallback (DEPRECATED metric).
                // §J.3.e.2.i.56 (v1.4.121) — REDESIGNED: 用 chainBusy 取代 handoff.
                // 舊 handoff = cmpWait - cmpDur 在 fast-chain + 60Hz vsync 下度量到的
                // 主要是 swapchain acquire wait (partC TOP_OF_PIPE 等 vsync), 不是
                // cross-QF semaphore 延遲. 結果 autotier 在 fast chain 環境下誤判,
                // 不停 ASYNC↔SYNC 抖, 每 30s 一輪 cool-down.
                // 新 chainBusy = partA_dur + cmpDur + partC_dur (pure GPU active, 排除
                // 任何 wait/cross-QF/vsync). 跟 frame budget (1000/m_StreamFps) 比,
                // 超過 72% 視為 chain 太重 → SYNC fallback (拿掉 cross-QF overhead,
                // 雖然單 cmd buf 也要做同樣 GPU 工作, 但少了跨 QF 排程 + 雙 timeline
                // sem signal/wait). 通用 GPU + TRIPLE (partC 自然較大) + 三 path 一致.
                const uint64_t partAUsRaw  = safeDur(ts[0], ts[1]);
                const uint64_t cmpDurUsRaw = safeDur(ts[2], ts[3]);
                const uint64_t partCUsRaw  = safeDur(ts[4], ts[5]);
                const double thisFrameChainBusyMs =
                    ((double)partAUsRaw + (double)cmpDurUsRaw + (double)partCUsRaw)
                    * ns2us / 1000.0;
                m_HandoffMsRing[m_HandoffMsRingIdx] = thisFrameChainBusyMs;
                m_HandoffMsRingIdx = (m_HandoffMsRingIdx + 1) % kChainRingSize;
                if (m_HandoffMsRingFilled < kChainRingSize) m_HandoffMsRingFilled++;
                if (m_HandoffMsRingFilled >= kChainRingSize) {
                    double sumH = 0.0;
                    for (int i = 0; i < kChainRingSize; ++i) sumH += m_HandoffMsRing[i];
                    const double chainBusyMeanMs = sumH / kChainRingSize;
                    // §R2-κ (v1.5.6) publish for ffmpeg.cpp PASSIVE controller.
                    g_VkFrucChainMs.store(chainBusyMeanMs, std::memory_order_relaxed);
                    // §J.3.e.2.i.56 — server fps 動態 threshold. budget = 1000/fps,
                    // 72% headroom (Andrew Glassner-ish ratio, 留 28% 給其他 GPU work
                    // + driver overhead). 60fps→12ms, 30fps→24ms, 90fps→8ms, 120fps→6ms.
                    const double frameBudgetMs = 1000.0 / (double)m_StreamFps.load(std::memory_order_relaxed);
                    const double chainBusyThreshMs = frameBudgetMs * 0.72;
                    if (chainBusyMeanMs > chainBusyThreshMs) {
                        if (++m_FramesAboveHandoffThresh >= 30) {
                            m_FrucChainAsyncTempDisabled.store(true, std::memory_order_relaxed);
                            m_LastDowngradeTime = std::chrono::steady_clock::now();
                            m_FramesAboveHandoffThresh = 0;
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC-AUTOTIER] frucChainAsync → SYNC "
                                "(chainBusy mean=%.2fms > %.2fms threshold (%.0f%% of "
                                "%.2fms %dfps budget) 連 30 幀, chain GPU 太重; "
                                "30s cool-down 過後試 re-enable; HW chain)",
                                chainBusyMeanMs, chainBusyThreshMs,
                                100.0 * chainBusyThreshMs / frameBudgetMs,
                                frameBudgetMs, m_StreamFps.load(std::memory_order_relaxed));
                        }
                    } else {
                        m_FramesAboveHandoffThresh = 0;
                    }
                }
                if (m_FrucChainAsyncGpuCount >= 60) {
                    const double n = (double)m_FrucChainAsyncGpuCount;
                    const double avgA    = m_FrucChainAsyncGpuPartAUsAccum   / n;
                    const double avgCmp  = m_FrucChainAsyncGpuCmpDurUsAccum  / n;
                    const double avgWait = m_FrucChainAsyncGpuCmpWaitUsAccum / n;
                    const double avgC    = m_FrucChainAsyncGpuPartCUsAccum   / n;
                    const double avgTot  = m_FrucChainAsyncGpuTotalUsAccum   / n;
                    const double avgHandoff = avgWait - avgCmp;  // = handoff_in + handoff_out
                    // §J.3.e.2.i.56 (v1.4.121) — chainBusy = partA + cmpDur + partC.
                    // 等同 autotier 用的 metric (sync fallback 判定依據).
                    const double avgChainBusy = avgA + avgCmp + avgC;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-FRUC-ASYNC-PROF] partA=%.0fus cmpDur=%.0fus "
                        "cmpWait=%.0fus handoff=%.0fus partC=%.0fus chainBusy=%.0fus "
                        "total=%.0fus (n=%d, mean/60f; chainBusy=partA+cmpDur+partC "
                        "= autotier metric v1.4.121)",
                        avgA, avgCmp, avgWait, avgHandoff, avgC, avgChainBusy, avgTot,
                        m_FrucChainAsyncGpuCount);
                    m_FrucChainAsyncGpuPartAUsAccum   = 0.0;
                    m_FrucChainAsyncGpuCmpDurUsAccum  = 0.0;
                    m_FrucChainAsyncGpuCmpWaitUsAccum = 0.0;
                    m_FrucChainAsyncGpuPartCUsAccum   = 0.0;
                    m_FrucChainAsyncGpuTotalUsAccum   = 0.0;
                    m_FrucChainAsyncGpuCount          = 0;
                }
            }
        }
        m_FrucChainAsyncTimerSlot = (m_FrucChainAsyncTimerSlot + 1) % kFrucFramesInFlight;

        // ===== partA: acquireBar + NV12 image→buffer copy + ownership release =====
        // §J.3.e.2.i.30 (v1.4.92) — pathDActive 條件下 path D copy submit 已
        // 處理 vkf->img[0] acquireBar / NV12 copy / m_SwFrucNv12Buf bufBar +
        // signal vkf->sem@V+1 + unlock_frame; partA 只 release ownership.
        if (m_RtPfn.BeginCommandBuffer(preCmd, &cbbi2D) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] HW partA Begin failed — demote async");
            m_FrucChainAsyncAvailable = false;
            // pathDActive 已 unlock; 非 pathDActive 才需要 unlock.
            if (!pathDActive && vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }

        // §J.3.e.2.i.33 (v1.4.95) — reset 6 queries for this slot + write
        // ts[0] = partA TOP_OF_PIPE start.
        // §J.3.e.2.i.34 (v1.4.96) — 4 → 6 queries (cmpCmd ts[2]/ts[3] 加在
        // recordFrucChainOnCompute helper 內).
        if (m_FrucChainAsyncTimerPool && pfnCmdResetQueryPool_fca && pfnCmdWriteTimestamp_fca) {
            pfnCmdResetQueryPool_fca(preCmd, m_FrucChainAsyncTimerPool, fcaTimerBase, 6);
            pfnCmdWriteTimestamp_fca(preCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBase + 0);
        }

        if (!pathDActive) {
        // acquireBar: vkf->img[0] oldLayout → GENERAL (mirror line 10143-10164).
        VkImageMemoryBarrier acquireBarA = {};
        acquireBarA.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acquireBarA.srcAccessMask       = 0;
        acquireBarA.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT
                                        | VK_ACCESS_TRANSFER_READ_BIT;
        acquireBarA.oldLayout           = vkf->layout[0];
        acquireBarA.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
        acquireBarA.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        acquireBarA.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        acquireBarA.image               = vkf->img[0];
        acquireBarA.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        acquireBarA.subresourceRange.baseMipLevel   = 0;
        acquireBarA.subresourceRange.levelCount     = 1;
        acquireBarA.subresourceRange.baseArrayLayer = 0;
        acquireBarA.subresourceRange.layerCount     = 1;
        m_RtPfn.CmdPipelineBarrier(preCmd,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &acquireBarA);

        // preCopyBar: m_SwFrucNv12Buf SHADER_READ → TRANSFER_WRITE (drain prior
        // frame's compute SHADER_READ, mirror line 10220-10232).
        VkBufferMemoryBarrier preCopyBarHW = {};
        preCopyBarHW.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        preCopyBarHW.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        preCopyBarHW.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        preCopyBarHW.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBarHW.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBarHW.buffer = m_SwFrucNv12Buf;
        preCopyBarHW.offset = 0;
        preCopyBarHW.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(preCmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &preCopyBarHW, 0, nullptr);

        // CmdCopyImageToBuffer vkf->img[0] (GENERAL) → m_SwFrucNv12Buf
        // (mirror line 10236-10249).
        VkBufferImageCopy regsHW[2] = {};
        regsHW[0].bufferOffset      = 0;
        regsHW[0].bufferRowLength   = hwW;
        regsHW[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        regsHW[0].imageSubresource.layerCount = 1;
        regsHW[0].imageExtent       = { hwW, hwH, 1 };
        regsHW[1].bufferOffset      = (VkDeviceSize)hwW * hwH;
        regsHW[1].bufferRowLength   = hwW / 2;
        regsHW[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        regsHW[1].imageSubresource.layerCount = 1;
        regsHW[1].imageExtent       = { hwW / 2, hwH / 2, 1 };
        m_RtPfn.CmdCopyImageToBuffer(preCmd, vkf->img[0],
            VK_IMAGE_LAYOUT_GENERAL,
            m_SwFrucNv12Buf, 2, regsHW);

        // §J.3.e.2.i.54 (v1.4.119) — frame-level capture into m_NvOfActiveThisFrame.
        // §J.3.e.2.i.55 (v1.4.120) — helper 整合 race guard + Option E throttle.
        // 同 frame 內 partA copy / marker / push 三 site 都讀同一 flag 保持一致.
        m_NvOfActiveThisFrame = computeNvOfActiveThisFrame();
        // §J.3.e.2.i.32 (v1.4.94) — NvOf image-to-image copy vkf->img[0] →
        // m_NvOfInputCurr (mirror single-cmd path line 10908-10972).  獨立於
        // m_SwFrucNv12Buf buffer copy (兩 source-read parallel).  pathDActive
        // 條件下 NvOf copy 也由 path D 處理 (跟 single-cmd 一致).
        if (m_NvOfActiveThisFrame) {
            // First-frame init barrier: UNDEFINED → GENERAL on m_NvOfInputCurr/Prev.
            VkImageMemoryBarrier ofImgBarsHW[2] = {};
            int ofBarCountHW = 0;
            for (VkImage img : {m_NvOfInputCurr, m_NvOfInputPrev}) {
                if (!m_NvOfTimeline.everHandedOff()) {
                    auto& b = ofImgBarsHW[ofBarCountHW++];
                    b.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                    b.srcAccessMask       = 0;
                    b.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT
                                          | VK_ACCESS_TRANSFER_READ_BIT
                                          | VK_ACCESS_SHADER_READ_BIT;
                    b.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
                    b.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
                    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.image               = img;
                    b.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
                    b.subresourceRange.baseMipLevel   = 0;
                    b.subresourceRange.levelCount     = 1;
                    b.subresourceRange.baseArrayLayer = 0;
                    b.subresourceRange.layerCount     = 1;
                }
            }
            if (ofBarCountHW > 0) {
                m_RtPfn.CmdPipelineBarrier(preCmd,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT
                        | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    0, 0, nullptr, 0, nullptr,
                    (uint32_t)ofBarCountHW, ofImgBarsHW);
            }
            // PLANE_0 (Y) + PLANE_1 (UV) image→image copy. dst layout GENERAL.
            VkImageCopy ofRegsHW[2] = {};
            ofRegsHW[0].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
            ofRegsHW[0].srcSubresource.layerCount = 1;
            ofRegsHW[0].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
            ofRegsHW[0].dstSubresource.layerCount = 1;
            ofRegsHW[0].extent = { hwW, hwH, 1 };
            ofRegsHW[1].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
            ofRegsHW[1].srcSubresource.layerCount = 1;
            ofRegsHW[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
            ofRegsHW[1].dstSubresource.layerCount = 1;
            ofRegsHW[1].extent = { hwW / 2, hwH / 2, 1 };
            auto pfnCmdCopyImageHW = (PFN_vkCmdCopyImage)((PFN_vkGetDeviceProcAddr)
                m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr"))(
                m_Device, "vkCmdCopyImage");
            if (pfnCmdCopyImageHW) {
                pfnCmdCopyImageHW(preCmd, vkf->img[0], VK_IMAGE_LAYOUT_GENERAL,
                                   m_NvOfInputCurr, VK_IMAGE_LAYOUT_GENERAL,
                                   2, ofRegsHW);
            }
        }

        // bufBar: m_SwFrucNv12Buf TRANSFER_WRITE → COMPUTE_SHADER_READ
        // (mirror line 10321-10333).  本身已涵蓋 access transition; 後面 release
        // ownership 才是跨 QF 的 transfer.
        VkBufferMemoryBarrier bufBarHW = {};
        bufBarHW.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bufBarHW.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bufBarHW.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bufBarHW.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bufBarHW.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bufBarHW.buffer = m_SwFrucNv12Buf;
        bufBarHW.offset = 0;
        bufBarHW.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(preCmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 1, &bufBarHW, 0, nullptr);
        }  // end if (!pathDActive) — pathDActive 跳過 acquireBar/NV12 copy/bufBar

        // Release m_SwFrucNv12Buf ownership graphics → compute.  always run
        // (兩 mode 都需要 transfer ownership; cmpCmd 內 recordFrucChainOnCompute
        // 對應 acquire).  非 pathDActive: srcAccess=TRANSFER_WRITE (剛 NV12
        // copy + bufBar 轉 SHADER_READ).  pathDActive: m_SwFrucNv12Buf 在 path
        // D 結尾已 SHADER_READ; release srcStage 改 COMPUTE_SHADER 對齊 path
        // D 結尾 stage.
        releaseBufferOwnership(preCmd, m_SwFrucNv12Buf,
            m_QueueFamily, m_ComputeQueueFamily,
            pathDActive ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
            pathDActive ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                        : VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        // §J.3.e.2.i.33 (v1.4.95) — ts[1] = partA BOTTOM_OF_PIPE end.
        if (m_FrucChainAsyncTimerPool && pfnCmdWriteTimestamp_fca) {
            pfnCmdWriteTimestamp_fca(preCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBase + 1);
        }

        if (m_RtPfn.EndCommandBuffer(preCmd) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] HW partA End failed — demote async");
            m_FrucChainAsyncAvailable = false;
            if (!pathDActive && vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }

        // ===== cmpCmd: recordFrucChainOnCompute =====
        // §J.3.e.2.i.34 (v1.4.96) — 傳 timer pool + base + 2 給 helper, helper
        // 內部寫 ts[base+2] = cmpCmd start (TOP) + ts[base+3] = cmpCmd end
        // (BOTTOM).  Cross-QF (compute → graphics) timestamp 比較依賴 driver
        // clock sync.
        m_RtPfn.ResetCommandBuffer(cmpCmd, 0);
        if (!recordFrucChainOnCompute(cmpCmd, hwW, hwH, slot,
                                       m_FrucChainAsyncTimerPool,
                                       fcaTimerBase + 2)) {
            // helper 已 demote m_FrucChainAsyncAvailable.
            // pathDActive 已 unlock; 非 pathDActive 才需要 unlock.
            if (!pathDActive && vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }

        // ===== partC: acquire ownership + render passes =====
        if (m_RtPfn.BeginCommandBuffer(postCmd, &cbbi2D) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] HW partC Begin failed — demote async");
            m_FrucChainAsyncAvailable = false;
            if (!pathDActive && vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }

        // §J.3.e.2.i.33 (v1.4.95) — ts[4] = partC TOP_OF_PIPE start (= cmpCmd
        // 完成 + acquire 開始).  §J.3.e.2.i.34 (v1.4.96) — index 2 → 4 (cmpCmd
        // ts[2]/[3] 在 helper 內).
        if (m_FrucChainAsyncTimerPool && pfnCmdWriteTimestamp_fca) {
            pfnCmdWriteTimestamp_fca(postCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBase + 4);
        }

        // §J.3.e.2.i.37 (v1.4.99) — refactored: 抽 3 個 partC helper.
        recordFrucPartC_AcquireOutputs(postCmd);

        // Overlay drain + upload (CPU + transfer cmd; safe in partC because
        // overlay sample 在 dual / real render pass — partC 內 ordering OK).
        drainOverlayStash();
        uploadPendingOverlay(postCmd);

        // §VKFIX：這個週期的補幀幀與真實幀用同一個放大決定。HW 真實幀只有
        // useCrgbForReal 時才有 m_FrucCurrRgbBuf 可放大，否則兩張都走 fragment。
        const bool fastCycleHwA = useCrgbForReal && fastUpscaleUsable((int)hwW, (int)hwH);
        int pathInterpFastA = 0, pathInterpFragA = 0;
        // dual interp render pass on imgIdxA (m_InterpDescSet sample
        // m_FrucInterpRgbBuf).
        if (dualPresentThisFrame) {
            if (recordFrucPartC_InterpRenderPass(postCmd, imgIdxA, m_InterpDescSet,
                                                  (int)hwW, (int)hwH, fastCycleHwA)) pathInterpFastA++;
            else pathInterpFragA++;
        }
        // §J.3.e.2.i.31 (v1.4.93) — TRIPLE 第 2 張 interp render pass on
        // imgIdxC (m_InterpDescSet2 sample m_FrucInterpRgbBuf2).
        if (triplePresentThisFrame) {
            if (recordFrucPartC_InterpRenderPass(postCmd, imgIdxC, m_InterpDescSet2,
                                                  (int)hwW, (int)hwH, fastCycleHwA)) pathInterpFastA++;
            else pathInterpFragA++;
        }
        // real-frame render pass (useCrgbForReal 分支由 helper handle).
        const bool pathRealFastA = recordFrucPartC_RealFrameRenderPass(postCmd, imgIdx,
                                              (int)hwW, (int)hwH,
                                              useCrgbForReal, slot, fastCycleHwA);
        noteUpscalePaths(pathInterpFastA, pathInterpFragA, pathRealFastA);

        // releaseBar (vkf->img[0] GENERAL→GENERAL cache flush, mirror line
        // 10564-10581).  給 ffmpeg next decode reuse vkf 前先 cache flush.
        VkImageMemoryBarrier releaseBarD = {};
        releaseBarD.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        releaseBarD.srcAccessMask       = VK_ACCESS_SHADER_READ_BIT;
        releaseBarD.dstAccessMask       = 0;
        releaseBarD.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
        releaseBarD.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
        releaseBarD.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        releaseBarD.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        releaseBarD.image               = vkf->img[0];
        releaseBarD.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        releaseBarD.subresourceRange.baseMipLevel   = 0;
        releaseBarD.subresourceRange.levelCount     = 1;
        releaseBarD.subresourceRange.baseArrayLayer = 0;
        releaseBarD.subresourceRange.layerCount     = 1;
        m_RtPfn.CmdPipelineBarrier(postCmd,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, nullptr, 0, nullptr, 1, &releaseBarD);

        // §J.3.e.2.i.33 (v1.4.95) — ts[5] = partC BOTTOM_OF_PIPE end.
        // §J.3.e.2.i.34 (v1.4.96) — index 3 → 5.
        if (m_FrucChainAsyncTimerPool && pfnCmdWriteTimestamp_fca) {
            pfnCmdWriteTimestamp_fca(postCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBase + 5);
        }

        if (m_RtPfn.EndCommandBuffer(postCmd) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] HW partC End failed — demote async");
            m_FrucChainAsyncAvailable = false;
            if (!pathDActive && vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }

        // ===== 三 submit + sem chain =====
        const uint64_t computeV_preD  = m_AsyncComputeNext.fetch_add(2, std::memory_order_acq_rel);
        const uint64_t computeV_postD = computeV_preD + 1;

        // ---- partA submit (graphics queue) ----
        // pathDActive=true:  wait m_CopyDoneSem (path D 已 signal vkf->sem+1),
        //                     signal m_ComputeTimelineSem@V_pre only.
        // pathDActive=false: wait vkf->sem@V, signal m_ComputeTimelineSem@V_pre
        //                     + vkf->sem@V+1 (給 ffmpeg pool 重用 vkf).
        {
            VkPipelineStageFlags waitMA[1] = {
                pathDActive ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                            : (VkPipelineStageFlags)(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                     | VK_PIPELINE_STAGE_TRANSFER_BIT),
            };
            VkSemaphore     waitSA[1] = {
                pathDActive ? m_CopyDoneSem : vkf->sem[0],
            };
            uint64_t        waitVA[1] = {
                pathDActive ? pathDCopyDoneVal : vkf->sem_value[0],
            };
            // §REVIEW-1215 R067：不修——非 Path D 時 partA 就把 vkf->sem[0] 推到 V+1 並解鎖，partC 在真實幀走 ycbcr 取樣時仍會讀
            // vkf->img[0]（倍率小於 2 或 VIPLE_VKFRUC_REAL_USE_CRGB=0 才走得到）。影像屬於 FFmpeg 的 frame pool，不會被銷毀，
            // 最壞是解碼器重用同一張造成真實幀撕裂。要修得把 signal 移到 partC 的 submit，動到三段 submit 的同步鏈與每幀順序，
            // 改錯就是沒有畫面；要有這個組合的實機長測才能驗。
            VkSemaphore     sigSA[2]  = { m_ComputeTimelineSem, vkf->sem[0] };
            uint64_t        sigVA[2]  = {
                computeV_preD,
                pathDActive ? 0 : (vkf->sem_value[0] + 1),
            };
            const uint32_t nSigA = pathDActive ? 1 : 2;
            VkTimelineSemaphoreSubmitInfo tssiAH = {};
            tssiAH.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssiAH.waitSemaphoreValueCount   = 1;
            tssiAH.pWaitSemaphoreValues      = waitVA;
            tssiAH.signalSemaphoreValueCount = nSigA;
            tssiAH.pSignalSemaphoreValues    = sigVA;
            VkSubmitInfo siAH = {};
            siAH.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            siAH.pNext                = &tssiAH;
            siAH.waitSemaphoreCount   = 1;
            siAH.pWaitSemaphores      = waitSA;
            siAH.pWaitDstStageMask    = waitMA;
            siAH.commandBufferCount   = 1;
            siAH.pCommandBuffers      = &preCmd;
            siAH.signalSemaphoreCount = nSigA;
            siAH.pSignalSemaphores    = sigSA;
            VkResult vrAH;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrAH = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &siAH, VK_NULL_HANDLE);
            }
            if (vrAH != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] HW partA submit failed (%d) — demote", (int)vrAH);
                m_FrucChainAsyncAvailable = false;
                if (vrAH == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
                if (!pathDActive && vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
                return;
            }
        }

        // partA submit 成功 → 非 pathDActive 才 update AVVkFrame state + unlock
        // (pathDActive 已在 path D copy submit 結尾 line 9528-9533 完成).
        if (!pathDActive) {
            vkf->access[0]     = (VkAccessFlagBits)0;
            vkf->layout[0]     = VK_IMAGE_LAYOUT_GENERAL;
            vkf->sem_value[0] += 1;
            if (vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
        }

        // §J.3.e.2.i.51 (v1.4.116) — Block A: early marker submit (split early-
        // kickoff, Phase B). marker 從 post-partC 提前到此處. graphics QF 同
        // queue 順序保證 marker GPU fires after partA done. NVOF GPU work
        // 可在 OF QF 早起跑. SDK nvOFExecuteVk 留在 post-partC (Block B 下面)
        // 不阻塞 cmpCmd CPU submit. Frame 0 不 fire (m_NvOfInputPrev UNDEFINED).
        // §J.3.e.2.i.54 (v1.4.119) — 加 m_NvOfActiveThisFrame gate. 若 worker
        // 仍在跑上一筆 (in-flight=1), partA 已 skip NvOf copy, marker 也跟著
        // skip → Block B 的 nvOfMarkerOk_E=false → push+swap 也 skip. 三 site
        // 一致 skip = worker 讀的 NvOfInputCurr 不會被 partA 寫 = no race.
        NvOfTimeline::Ticket nvOfTicket_E;
        bool     nvOfMarkerOk_E  = false;
        if (m_NvOfActiveThisFrame && m_NvOfFuncList && m_NvOfFrameCountFCAH > 0) {
            nvOfTicket_E = m_NvOfTimeline.next();
            VkTimelineSemaphoreSubmitInfo tsMarkE = {};
            tsMarkE.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tsMarkE.signalSemaphoreValueCount = 1;
            tsMarkE.pSignalSemaphoreValues    = &nvOfTicket_E.in;
            VkSubmitInfo siMarkE = {};
            siMarkE.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            siMarkE.pNext                = &tsMarkE;
            siMarkE.commandBufferCount   = 0;
            siMarkE.signalSemaphoreCount = 1;
            siMarkE.pSignalSemaphores    = &m_NvOfTimelineSem;
            VkResult vrMarkE;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrMarkE = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &siMarkE, VK_NULL_HANDLE);
            }
            nvOfMarkerOk_E = (vrMarkE == VK_SUCCESS);
            if (nvOfMarkerOk_E) {
                // §NVOF-TIMELINE：馬上記下 V_in 已經用掉。下面 cmpCmd／partC 送出失敗會提早返回、走不到 Block B，
                // 之前下一幀會再 signal 同一個值
                m_NvOfTimeline.markerSubmitted(nvOfTicket_E);
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-NVOF] §J.3.e.2.i.51 early marker submit failed vr=%d "
                    "(本幀 skip NVOF execute, 下幀 chain 讀 stale flow)",
                    (int)vrMarkE);
            }
        }

        // ---- cmpCmd submit (compute queue, computeTimeline@V_pre → @V_post) ----
        {
            VkPipelineStageFlags waitMC[1] = { VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT };
            VkSemaphore          waitSC[1] = { m_ComputeTimelineSem };
            uint64_t             waitVC[1] = { computeV_preD };
            VkSemaphore          sigSC[1]  = { m_ComputeTimelineSem };
            uint64_t             sigVC[1]  = { computeV_postD };
            VkTimelineSemaphoreSubmitInfo tssiCH = {};
            tssiCH.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssiCH.waitSemaphoreValueCount   = 1;
            tssiCH.pWaitSemaphoreValues      = waitVC;
            tssiCH.signalSemaphoreValueCount = 1;
            tssiCH.pSignalSemaphoreValues    = sigVC;
            VkSubmitInfo siCH = {};
            siCH.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            siCH.pNext                = &tssiCH;
            siCH.waitSemaphoreCount   = 1;
            siCH.pWaitSemaphores      = waitSC;
            siCH.pWaitDstStageMask    = waitMC;
            siCH.commandBufferCount   = 1;
            siCH.pCommandBuffers      = &cmpCmd;
            siCH.signalSemaphoreCount = 1;
            siCH.pSignalSemaphores    = sigSC;
            VkResult vrCH;
            {
                std::lock_guard<std::mutex> lk(s_VkFrucComputeLock);
                vrCH = m_RtPfn.QueueSubmit(m_ComputeQueue, 1, &siCH, VK_NULL_HANDLE);
            }
            if (vrCH != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] HW cmpCmd submit failed (%d) — demote", (int)vrCH);
                m_FrucChainAsyncAvailable = false;
                if (vrCH == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
                return;  // vkf 已 unlock, 不重複 unlock
            }
        }

        // ---- partC submit (graphics queue, computeTimeline@V_post + acquire → renderDone + fence) ----
        // dual: 3 wait (computeTimeline + 2 acquire), 2 signal (renderDone[A,B]).
        // triple: 4 wait (+ acquire[2]), 3 signal (+ renderDone[imgIdxC]).
        // single: 2 wait (computeTimeline + acquire[0]), 1 signal (renderDone[imgIdx]).
        {
            VkPipelineStageFlags waitMP[4] = {
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            };
            VkSemaphore waitSP[4] = {
                m_ComputeTimelineSem,
                m_SlotAcquireSem[slot][0],
                m_SlotAcquireSem[slot][1],
                m_SlotAcquireSem[slot][2],
            };
            uint64_t waitVP[4] = { computeV_postD, 0, 0, 0 };
            const uint32_t nWaitP = triplePresentThisFrame ? 4
                                  : (dualPresentThisFrame ? 3 : 2);

            VkSemaphore sigSPtripleHW[3] = {
                m_SwapchainRenderDoneSem[imgIdxA],
                m_SwapchainRenderDoneSem[imgIdxB],
                m_SwapchainRenderDoneSem[imgIdxC],
            };
            VkSemaphore sigSPdualHW[2] = {
                m_SwapchainRenderDoneSem[imgIdxA],
                m_SwapchainRenderDoneSem[imgIdxB],
            };
            VkSemaphore sigSPsingleHW[1] = { m_SwapchainRenderDoneSem[imgIdx] };
            VkSemaphore* sigSP = triplePresentThisFrame ? sigSPtripleHW
                               : (dualPresentThisFrame ? sigSPdualHW : sigSPsingleHW);
            const uint32_t nSigP = triplePresentThisFrame ? 3
                                 : (dualPresentThisFrame ? 2 : 1);

            VkSubmitInfo siPH = {};
            siPH.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            siPH.waitSemaphoreCount   = nWaitP;
            siPH.pWaitSemaphores      = waitSP;
            siPH.pWaitDstStageMask    = waitMP;
            siPH.commandBufferCount   = 1;
            siPH.pCommandBuffers      = &postCmd;
            siPH.signalSemaphoreCount = nSigP;
            siPH.pSignalSemaphores    = sigSP;
            // partC wait 含 timeline sem (computeTimeline@V_post) — 必須加
            // VkTimelineSemaphoreSubmitInfo (signal sems 全 binary, 不 signal
            // timeline value; 但 wait 需要 value).
            uint64_t sigVP[3] = { 0, 0, 0 };
            VkTimelineSemaphoreSubmitInfo tssiPH = {};
            tssiPH.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssiPH.waitSemaphoreValueCount   = nWaitP;
            tssiPH.pWaitSemaphoreValues      = waitVP;
            tssiPH.signalSemaphoreValueCount = nSigP;
            tssiPH.pSignalSemaphoreValues    = sigVP;
            siPH.pNext = &tssiPH;
            VkResult vrPH;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
                vrPH = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &siPH, m_SlotInFlightFence[slot]);
            }
            if (vrPH != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] HW partC submit failed (%d) — demote", (int)vrPH);
                m_FrucChainAsyncAvailable = false;
                if (vrPH == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
                return;  // vkf 已 unlock
            }
        }

        // First-frame log.
        static std::atomic<bool> s_frucChainAsyncHwLogged{false};
        bool expFCH = false;
        if (s_frucChainAsyncHwLogged.compare_exchange_strong(expFCH, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] §J.3.e.2.i.29 HW wiring active: 3-cmd-buf "
                "chain (gfx-pre → CMP(QF=%u) → gfx-post), timeline V_pre=%llu "
                "V_post=%llu — async-compute parallel with graphics (HW path v1.4.91)",
                (unsigned)m_ComputeQueueFamily,
                (unsigned long long)computeV_preD,
                (unsigned long long)computeV_postD);
        }

        // §J.3.e.2.i.33 (v1.4.95) — partC submit succeeded → mark timer slot
        // armed so next pass through SAME slot reads its 4 timestamps.
        if (m_FrucChainAsyncTimerPool) {
            m_FrucChainAsyncTimerArmed[fcaTimerSlot] = true;
        }

        // §J.3.e.2.i.51 (v1.4.116) — Block B: nvOFExecuteVk + swap (split early-
        // kickoff, Phase B). Marker submit 已在 Block A (post-partA), 這裡只
        // 剩 SDK call. SDK 1-15ms 變動 CPU cost 留在 critical path 尾, 不阻塞
        // partA / cmpCmd / partC submit. Frame 0 走原 init swap; Frame 1+ 用
        // Block A 已捕獲的 nvOfTicket_E 跟 marker 配對.
        if (m_NvOfReady && m_NvOfFuncList) {
            const uint32_t frameNumFCAH = m_NvOfFrameCountFCAH++;
            if (frameNumFCAH == 0) {
                // Frame 0: m_NvOfInputPrev UNDEFINED, 只 swap input handles.
                std::swap(m_NvOfInputCurr,    m_NvOfInputPrev);
                std::swap(m_NvOfInputCurrMem, m_NvOfInputPrevMem);
                std::swap(m_NvOfHandleCurr,   m_NvOfHandlePrev);
            } else if (nvOfMarkerOk_E) {
                // §J.3.e.2.i.53 (v1.4.118) — Async dispatch to worker thread.
                // Capture handle values NOW (before optimistic swap below) →
                // push to worker → 樂觀 swap. Worker calls SDK off render thread,
                // 消除 1-15ms SDK CPU latency from render critical path.
                // SDK 失敗時 worker 自己補 signal 並 demote m_NvOfReady; chain 下幀讀 stale
                // flow (1-frame artifact) 但 timeline values 仍 monotonic.
                if (nvOfWorkerSubmit(nvOfTicket_E,
                                     m_NvOfHandleCurr, m_NvOfHandlePrev, m_NvOfHandleFlow)) {
                    m_NvOfTimeline.handedOff(nvOfTicket_E);
                    std::swap(m_NvOfInputCurr,    m_NvOfInputPrev);
                    std::swap(m_NvOfInputCurrMem, m_NvOfInputPrevMem);
                    std::swap(m_NvOfHandleCurr,   m_NvOfHandlePrev);
                    // §J.3.e.2.i.48 (v1.4.112) — flow ping-pong swap
                    std::swap(m_NvOfFlowImage,    m_NvOfFlowImagePrev);
                    std::swap(m_NvOfFlowImageMem, m_NvOfFlowImagePrevMem);
                    std::swap(m_NvOfHandleFlow,   m_NvOfHandleFlowPrev);
                }
            }
            // else: Block A marker fail → skip this frame's NVOF execute.
            // Chain 下幀讀 m_NvOfFlowImagePrev 仍是上次成功的 flow data (stale 1 frame).
        }

        // ===== Present (mirror single-cmd path line 10878+, dual + triple + single) =====
        // Order: piA (interp_1) → [piC (interp_2 if TRIPLE)] → piB (real).
        if (dualPresentThisFrame) {
            VkPresentInfoKHR piA = {};
            piA.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            piA.waitSemaphoreCount = 1;
            piA.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxA];
            piA.swapchainCount     = 1;
            piA.pSwapchains        = &m_Swapchain;
            piA.pImageIndices      = &imgIdxA;
            VkResult vrPAH;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrPAH = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
            }
            (void)vrPAH;
            // §J.3.e.2.i.31 (v1.4.93) — TRIPLE 第 2 張 interp present.
            if (triplePresentThisFrame) {
                VkPresentInfoKHR piC = {};
                piC.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                piC.waitSemaphoreCount = 1;
                piC.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxC];
                piC.swapchainCount     = 1;
                piC.pSwapchains        = &m_Swapchain;
                piC.pImageIndices      = &imgIdxC;
                VkResult vrPCH;
                {
                    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                    vrPCH = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piC);
                }
                if (vrPCH != VK_SUCCESS && vrPCH != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-FRUC-ASYNC] HW triple: present(interp 2/3) returned %d", (int)vrPCH);
                }
            }
            VkPresentInfoKHR piB = {};
            piB.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            piB.waitSemaphoreCount = 1;
            piB.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxB];
            piB.swapchainCount     = 1;
            piB.pSwapchains        = &m_Swapchain;
            piB.pImageIndices      = &imgIdxB;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                VkResult vrPBH = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
                if (vrPBH != VK_SUCCESS && vrPBH != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-FRUC-ASYNC] HW %s: present(real) returned %d",
                        triplePresentThisFrame ? "triple" : "dual", (int)vrPBH);
                }
                notePresentResult("HW async present", vrPBH);
            }
        } else {
            VkPresentInfoKHR pi = {};
            pi.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdx];
            pi.swapchainCount     = 1;
            pi.pSwapchains        = &m_Swapchain;
            pi.pImageIndices      = &imgIdx;
            VkResult vrPH;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrPH = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &pi);
            }
            if (vrPH != VK_SUCCESS && vrPH != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] HW single: present returned %d", (int)vrPH);
            }
            notePresentResult("HW async single present", vrPH);
        }

        return;  // 跳過下方 single-cmd path.
    }

    // ---- 6. Record cmd buffer ----
    VkCommandBuffer cmd = m_SlotCmdBuf[slot];
    m_RtPfn.ResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo cbbi = {};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    m_RtPfn.BeginCommandBuffer(cmd, &cbbi);

    // §J.3.e.2.i.36 (v1.4.98) — single-cmd HW path GPU 量測 (sync mode).
    // gate=ON 時走 frucChainAsyncActiveHw 三 submit (early return 上方),
    // 不走這段; gate=OFF 時走這個 single-cmd path, 量整 cmd buf GPU 時間
    // 跟 async PROF 對比量化 parallelism gain.  共用同 m_FrucTimerNsPerTick.
    auto getDevPaSct = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
        m_Instance, "vkGetDeviceProcAddr");
    auto pfnCmdResetQueryPool_sct  = (PFN_vkCmdResetQueryPool)getDevPaSct(m_Device, "vkCmdResetQueryPool");
    auto pfnCmdWriteTimestamp_sct  = (PFN_vkCmdWriteTimestamp)getDevPaSct(m_Device, "vkCmdWriteTimestamp");
    auto pfnGetQueryPoolResults_sct = (PFN_vkGetQueryPoolResults)getDevPaSct(m_Device, "vkGetQueryPoolResults");

    const uint32_t fcsTimerSlot = m_FrucChainSyncTimerSlot;
    const uint32_t fcsTimerBase = fcsTimerSlot * 2;
    if (m_FrucChainSyncTimerPool && pfnGetQueryPoolResults_sct
        && m_FrucChainSyncTimerArmed[fcsTimerSlot]) {
        uint64_t ts[2] = {};
        VkResult qrFCS = pfnGetQueryPoolResults_sct(m_Device, m_FrucChainSyncTimerPool,
            fcsTimerBase, 2, sizeof(ts), ts, sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT);
        if (qrFCS == VK_SUCCESS && ts[1] >= ts[0]) {
            const double ns2us = m_FrucTimerNsPerTick / 1000.0;
            m_FrucChainSyncGpuTotalUsAccum += (double)(ts[1] - ts[0]) * ns2us;
            m_FrucChainSyncGpuCount++;
            if (m_FrucChainSyncGpuCount >= 60) {
                const double avgTot = m_FrucChainSyncGpuTotalUsAccum
                                    / (double)m_FrucChainSyncGpuCount;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-SYNC-PROF] total=%.0fus (n=%d, mean/60f, "
                    "single-cmd; async win = sync_total - async_total)",
                    avgTot, m_FrucChainSyncGpuCount);
                m_FrucChainSyncGpuTotalUsAccum = 0.0;
                m_FrucChainSyncGpuCount        = 0;
            }
        }
    }
    m_FrucChainSyncTimerSlot = (m_FrucChainSyncTimerSlot + 1) % kFrucFramesInFlight;

    // §J.3.e.2.i.36 — reset 2 queries + ts[0] = cmd buf TOP_OF_PIPE start.
    if (m_FrucChainSyncTimerPool && pfnCmdResetQueryPool_sct && pfnCmdWriteTimestamp_sct) {
        pfnCmdResetQueryPool_sct(cmd, m_FrucChainSyncTimerPool, fcsTimerBase, 2);
        pfnCmdWriteTimestamp_sct(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                  m_FrucChainSyncTimerPool, fcsTimerBase + 0);
    }

    //  6a. Pipeline barrier — layout transition only.  Use
    //      VK_QUEUE_FAMILY_IGNORED on both sides (PlVkRenderer pattern):
    //      AVVkFrame.sem timeline semaphore wait in vkQueueSubmit below
    //      provides cross-queue-family execution + memory dependency, so
    //      explicit QFOT release/acquire is unnecessary (and would hang
    //      without a matching release-side barrier on the decoder queue,
    //      which FFmpeg-vulkan does not always issue).
    // §B1a 2026-05-06 — newLayout SHADER_READ_ONLY_OPTIMAL → GENERAL.
    // Image stays in GENERAL throughout the frame to allow image-to-buffer
    // copy + fragment shader sample to coexist without driver-hostile
    // re-transitions on NV video-decode images.  GENERAL is universally
    // sample-compatible (less optimal than SHADER_READ_ONLY but the loss
    // is negligible vs the FRUC chain win).
    // §J.3.e.2.i.10f Path D — when active, this barrier was already
    // emitted in the copy cmd buffer above; main cmd buffer skips it
    // (vkf->img[0] not accessed in this submit).
    if (!pathDActive) {
        VkImageMemoryBarrier acquireBar = {};
        acquireBar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acquireBar.srcAccessMask       = 0;
        acquireBar.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT
                                       | VK_ACCESS_TRANSFER_READ_BIT;
        acquireBar.oldLayout           = vkf->layout[0];
        acquireBar.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
        acquireBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        acquireBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        acquireBar.image               = vkf->img[0];
        acquireBar.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        acquireBar.subresourceRange.baseMipLevel   = 0;
        acquireBar.subresourceRange.levelCount     = 1;
        acquireBar.subresourceRange.baseArrayLayer = 0;
        acquireBar.subresourceRange.layerCount     = 1;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &acquireBar);
    }
    if (firstFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] frame#0 cmd record: barrier issued (oldLayout=%d) "
                    "imgIdx=%u fb=%p extent=%ux%u pipeline=%p layout=%p descSet=%p",
                    (int)vkf->layout[0], imgIdx,
                    (void*)m_Framebuffers[imgIdx],
                    m_SwapchainExtent.width, m_SwapchainExtent.height,
                    (void*)m_GraphicsPipeline, (void*)m_GraphicsPipelineLayout,
                    (void*)m_SlotDescSet[slot]);
    }

    // §B1a 2026-05-06 — HW path FRUC compute integration.
    //
    // Mirror AVVkFrame.img[0] (NV12 multi-plane VkImage) to m_SwFrucNv12Buf
    // via cmdCopyImageToBuffer so the existing FRUC NV12→RGB compute reads
    // identical buffer format as SW path.  Code mirrors renderFrameSw's
    // §J.3.e.2.i.8 Phase 2.5 v2 block, with two adjustments for HW path:
    //
    //   1. Image stays in VK_IMAGE_LAYOUT_GENERAL throughout (instead of
    //      bouncing through TRANSFER_SRC_OPTIMAL).  GENERAL accepts both
    //      transfer reads and shader sampled reads, sidestepping NV's
    //      video-decode image layout tracker which appears to deadlock on
    //      double-transition (SHADER_READ → TRANSFER_SRC → SHADER_READ in
    //      same cmd buffer caused frame 0/1/2 to record successfully but
    //      no further frames decoded — "Video decode unit queue overflow"
    //      after 1s).
    //
    //   2. acquireBar (above) was already set to transition vkf->img[0]
    //      from oldLayout → SHADER_READ_ONLY_OPTIMAL.  We re-issue our
    //      own transition SHADER_READ_ONLY → GENERAL here (cheap), then
    //      run image-to-buffer copy + compute chain.  vkf->img[0]
    //      remains in GENERAL when the fragment shader render pass
    //      samples it later (sampler descriptor's imageLayout was set
    //      to SHADER_READ_ONLY_OPTIMAL but GENERAL is also valid for
    //      sampler — see VUID-VkDescriptorImageInfo-imageLayout-00344
    //      relaxation for storage / general-compatible layouts).
    //
    // No FRUC output presented yet — B1b adds dual-present.
    if (m_SrvAssistActive && m_FRUCPaused.load()) {
        prepareSrvAssistField(frame, 0, 0, slot, false);
    }
    if (m_FrucMode && m_FrucReady && (!m_SrvAssistActive || !m_FRUCPaused.load()) && frame && frame->width > 0 && frame->height > 0) {
        const uint32_t hwW = (uint32_t)frame->width;
        const uint32_t hwH = (uint32_t)frame->height;
        if (m_SrvAssistActive) {
            // §REVIEW-1215 R067：不修——這個單一 cmd 區塊的進入條件在沒有主機協力補幀時不看 m_FRUCPaused，暫停時補幀鏈與 NVOF
            // 仍每幀執行；m_NvOfActiveThisFrame 也只在區塊內賦值，跳過區塊的那一幀可能沿用上一幀的值。改條件等於改每幀
            // 是否跑補幀鏈與 NVOF 交換（暫停／恢復時的節拍與 Curr／Prev 的輪替），要實機暫停、恢復補幀看畫面才能驗。
            prepareSrvAssistField(frame, hwW, hwH, slot, true);
        }

        // §J.3.e.2.i.10f Path D — when active, the entire image-copy
        // sequence below (preCopyBar + cmdCopyImageToBuffer + NvOf
        // copy + bufBar) was already done in the copy cmd buffer that
        // ran in submit 1.  m_SwFrucNv12Buf is filled and visible to
        // this submit via m_CopyDoneSem timeline-sem wait.  Skip down
        // straight to runFrucComputeChain.
        if (!pathDActive) {
        // acquireBar (above) put vkf->img[0] in GENERAL with TRANSFER_READ
        // already in dstAccessMask, so cmdCopyImageToBuffer can read it
        // directly without an additional image barrier.  Only need to
        // drain prior frame's FRUC compute SHADER_READ on m_SwFrucNv12Buf
        // before this frame's TRANSFER_WRITE (closes the cross-frame WAW
        // race documented at renderFrameSw line ~5489).
        VkBufferMemoryBarrier preCopyBar = {};
        preCopyBar.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        preCopyBar.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        preCopyBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        preCopyBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBar.buffer = m_SwFrucNv12Buf;
        preCopyBar.offset = 0;
        preCopyBar.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &preCopyBar, 0, nullptr);

        // Image → buffer copy: PLANE_0 (Y) → offset 0, PLANE_1 (UV
        // interleaved at half spatial) → offset W×H.
        VkBufferImageCopy regs[2] = {};
        regs[0].bufferOffset      = 0;
        regs[0].bufferRowLength   = hwW;
        regs[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        regs[0].imageSubresource.layerCount = 1;
        regs[0].imageExtent       = { hwW, hwH, 1 };
        regs[1].bufferOffset      = (VkDeviceSize)hwW * hwH;
        regs[1].bufferRowLength   = hwW / 2;
        regs[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        regs[1].imageSubresource.layerCount = 1;
        regs[1].imageExtent       = { hwW / 2, hwH / 2, 1 };
        m_RtPfn.CmdCopyImageToBuffer(cmd, vkf->img[0],
            VK_IMAGE_LAYOUT_GENERAL,
            m_SwFrucNv12Buf, 2, regs);

        // §B-NVOF Phase 4b 2026-05-06 — also copy vkf->img[0] image-to-image
        // into m_NvOfInputCurr (NV12 multi-plane).  This is independent of
        // the buffer copy above; both source-read in parallel.  After GPU
        // signals m_NvOfTimelineSem (Phase 4c submit signal list), we kick
        // off nvOFExecuteVk on the OF queue (kick-off-and-forget for now;
        // chain integration in Phase 4d).
        // §J.3.e.2.i.54 (v1.4.119) — single-cmd path: 設定本幀 m_NvOfActiveThisFrame.
        // §J.3.e.2.i.55 (v1.4.120) — helper 整合 race guard + Option E throttle.
        m_NvOfActiveThisFrame = computeNvOfActiveThisFrame();
        if (m_NvOfActiveThisFrame) {
            // §B-NVOF Phase 4b 2026-05-06 — image transitions UNDEFINED→GENERAL
            // on first use, then stays GENERAL forever.  GENERAL accepts both
            // TRANSFER_WRITE (vkCmdCopyImage dst) and shader / OF SDK reads
            // without further transitions.  Avoids TRANSFER_DST_OPTIMAL→
            // expected-OF-layout transition (NV SDK didn't document expected
            // layout; first attempt with TRANSFER_DST landed on DEVICE_LOST
            // immediately after first nvOFExecuteVk).
            VkImageMemoryBarrier ofImgBars[2] = {};
            int ofBarCount = 0;
            for (VkImage img : {m_NvOfInputCurr, m_NvOfInputPrev}) {
                if (!m_NvOfTimeline.everHandedOff()) {
                    auto& b = ofImgBars[ofBarCount++];
                    b.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                    b.srcAccessMask       = 0;
                    b.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT
                                          | VK_ACCESS_TRANSFER_READ_BIT
                                          | VK_ACCESS_SHADER_READ_BIT;
                    b.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
                    b.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
                    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.image               = img;
                    b.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
                    b.subresourceRange.baseMipLevel   = 0;
                    b.subresourceRange.levelCount     = 1;
                    b.subresourceRange.baseArrayLayer = 0;
                    b.subresourceRange.layerCount     = 1;
                }
            }
            if (ofBarCount > 0) {
                m_RtPfn.CmdPipelineBarrier(cmd,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT
                        | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    0, 0, nullptr, 0, nullptr,
                    (uint32_t)ofBarCount, ofImgBars);
            }
            // PLANE_0 (Y) + PLANE_1 (UV) image→image copy. dst layout GENERAL.
            VkImageCopy ofRegs[2] = {};
            ofRegs[0].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
            ofRegs[0].srcSubresource.layerCount = 1;
            ofRegs[0].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
            ofRegs[0].dstSubresource.layerCount = 1;
            ofRegs[0].extent = { hwW, hwH, 1 };
            ofRegs[1].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
            ofRegs[1].srcSubresource.layerCount = 1;
            ofRegs[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
            ofRegs[1].dstSubresource.layerCount = 1;
            ofRegs[1].extent = { hwW / 2, hwH / 2, 1 };
            auto pfnCmdCopyImage = (PFN_vkCmdCopyImage)((PFN_vkGetDeviceProcAddr)
                m_pfnGetInstanceProcAddr(m_Instance, "vkGetDeviceProcAddr"))(
                m_Device, "vkCmdCopyImage");
            if (pfnCmdCopyImage) {
                pfnCmdCopyImage(cmd, vkf->img[0], VK_IMAGE_LAYOUT_GENERAL,
                                m_NvOfInputCurr, VK_IMAGE_LAYOUT_GENERAL,
                                2, ofRegs);
            }
        }

        // Buffer TRANSFER_WRITE → COMPUTE_SHADER_READ for FRUC's NV12→RGB.
        // No image transition back — vkf->img[0] stays in GENERAL; sampler
        // descriptor's SHADER_READ_ONLY_OPTIMAL spec is relaxed to GENERAL
        // for storage-compatible images (which video decode output is).
        VkBufferMemoryBarrier bufBar = {};
        bufBar.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bufBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bufBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bufBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bufBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bufBar.buffer = m_SwFrucNv12Buf;
        bufBar.offset = 0;
        bufBar.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 1, &bufBar, 0, nullptr);
        }  // end if (!pathDActive) — copy ops above already done in submit 1

        runFrucComputeChain(cmd, hwW, hwH, /*useNativeSrc*/ true, slot);
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-HW] §B1a frame#0 FRUC compute chain dispatched "
                        "(image→buffer copy + chain) (%ux%u mv=%ux%u)",
                        hwW, hwH, m_FrucMvWidth, m_FrucMvHeight);
        }
    }

    // §J.3.f bug fix round 2 (2026-05-04) — overlay needs three steps,
    // first patch only added the third.  Adding the missing two before
    // BeginRenderPass:
    //   * drainOverlayStash() — pop SDL_Surface from atomic stash that
    //     notifyOverlayUpdated populated, alloc GPU image + staging if
    //     surface size changed, mark pendingUpload.
    //   * uploadPendingOverlay(cmd) — record cmdCopyBufferToImage +
    //     barrier inside the cmd buffer (must be OUTSIDE render pass —
    //     cmdCopyBufferToImage is not allowed inside).
    //   * (already done) drawOverlayInRenderPass(cmd) inside render pass
    //     before CmdEndRenderPass.
    drainOverlayStash();
    uploadPendingOverlay(cmd);

    VkClearValue clearVal = {};
    clearVal.color.float32[0] = 0.0f;
    clearVal.color.float32[1] = 0.0f;
    clearVal.color.float32[2] = 0.0f;
    clearVal.color.float32[3] = 1.0f;

    // §VKFIX：這個週期的補幀幀與真實幀共用一個放大決定。真實幀只有 useCrgbForReal
    // （讀 m_FrucCurrRgbBuf）時能走 compute；否則補幀幀也走 fragment。
    // 補幀暫停／單張 present 的真實幀走 ycbcr fragment（見 docs/TODO.md §VKFIX）。
    const bool fastCycleHw = useCrgbForReal
        && fastUpscaleUsable(frame ? frame->width : 0, frame ? frame->height : 0);
    int pathInterpFastHw = 0, pathInterpFragHw = 0;

    // §B1b 2026-05-06 — interp render pass (only in dual mode).
    //
    // FRUC compute chain above wrote m_FrucInterpRgbBuf via storage-buffer
    // shader writes (compute stage).  Interp pipeline samples it as a
    // storage buffer in fragment stage — Vulkan requires explicit cross-
    // stage barrier (COMPUTE_SHADER write → FRAGMENT_SHADER read).  SW path
    // doesn't issue this barrier explicitly because subpass external
    // dependency in the render pass + lenient NV driver let it work, but
    // we add it here for spec correctness on HW path.
    if (dualPresentThisFrame) {
        // §B-quality (d) 2026-05-06 — barrier 保護所有 fragment-read storage
        // buffers from compute write: m_FrucInterpRgbBuf (interp #1),
        // m_FrucCurrRgbBuf (real path 走 §B-quality (d) 走 compute-NV12→RGB),
        // §B2 m_FrucInterpRgbBuf2 (TRIPLE 第二張 interp).
        const int kRgbBars = triplePresentThisFrame ? 3 : 2;
        VkBufferMemoryBarrier rgbBufBars[3] = {};
        rgbBufBars[0].sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        rgbBufBars[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rgbBufBars[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        rgbBufBars[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rgbBufBars[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rgbBufBars[0].buffer = m_FrucInterpRgbBuf;
        rgbBufBars[0].offset = 0;
        rgbBufBars[0].size   = VK_WHOLE_SIZE;
        rgbBufBars[1] = rgbBufBars[0];
        rgbBufBars[1].buffer = m_FrucCurrRgbBuf;
        rgbBufBars[2] = rgbBufBars[0];
        rgbBufBars[2].buffer = m_FrucInterpRgbBuf2;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, (uint32_t)kRgbBars, rgbBufBars, 0, nullptr);

        // Resolve push-const PFN (m_RtPfn doesn't carry it).
        auto getDevPa2 = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdPushConst = (PFN_vkCmdPushConstants)getDevPa2(m_Device, "vkCmdPushConstants");

        VkRenderPassBeginInfo rpbiA = {};
        rpbiA.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbiA.renderPass           = m_RenderPass;
        rpbiA.framebuffer          = m_Framebuffers[imgIdxA];
        rpbiA.renderArea.extent    = m_SwapchainExtent;
        rpbiA.clearValueCount      = 1;
        rpbiA.pClearValues         = &clearVal;
        // §REVIEW-1203 #40：放大成本＝一個來源幀所有放大（補幀幀＋真實幀）的加總，
        // 與 SW single-cmd／partC 同一個定義（預算是來源幀間隔的比例）。不含 overlay、不含 Stage 0。
        writeUpscaleTimestamp(cmd, true);
        const bool fastInterp = fastCycleHw && dispatchFastUpscale(cmd, 0,
            frame ? frame->width : 0, frame ? frame->height : 0);
        if (fastInterp) pathInterpFastHw++; else pathInterpFragHw++;
        m_RtPfn.CmdBeginRenderPass(cmd, &rpbiA, VK_SUBPASS_CONTENTS_INLINE);
        if (fastInterp) {
            drawFastUpscaleBlit(cmd);
        } else {
            m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
            m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          m_InterpPipelineLayout, 0,
                                          1, &m_InterpDescSet, 0, nullptr);
            struct { int srcW, srcH, upscaleMode, _pad; } pcInterp = {
                frame ? frame->width : 0, frame ? frame->height : 0, m_UpscaleMode, 0
            };
            if (pfnCmdPushConst) {
                pfnCmdPushConst(cmd, m_InterpPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                                0, sizeof(pcInterp), &pcInterp);
            }
            m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
        }
        writeUpscaleTimestamp(cmd, false);  // 只量放大，不含 overlay
        drawOverlayInRenderPass(cmd);
        m_RtPfn.CmdEndRenderPass(cmd);
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-HW] §B1b frame#0 dual: interp render pass OK (imgA=%u)",
                        imgIdxA);
        }
    }

    // §B2 2026-05-06 — TRIPLE 第二張 interp render pass on imgC.  和 interp #1
    // 共用 m_InterpPipeline，但 sample m_FrucInterpRgbBuf2 (binding via
    // m_InterpDescSet2).  push constant {srcW, srcH} 跟 #1 一樣.
    if (triplePresentThisFrame) {
        auto getDevPa2t = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdPushConst2 = (PFN_vkCmdPushConstants)getDevPa2t(m_Device, "vkCmdPushConstants");

        VkRenderPassBeginInfo rpbiC = {};
        rpbiC.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbiC.renderPass           = m_RenderPass;
        rpbiC.framebuffer          = m_Framebuffers[imgIdxC];
        rpbiC.renderArea.extent    = m_SwapchainExtent;
        rpbiC.clearValueCount      = 1;
        rpbiC.pClearValues         = &clearVal;
        writeUpscaleTimestamp(cmd, true);  // §REVIEW-1203 #40：triple 的第二張也算進來源幀的放大成本
        const bool fastInterp2 = fastCycleHw && dispatchFastUpscale(cmd, 1,
            frame ? frame->width : 0, frame ? frame->height : 0);
        if (fastInterp2) pathInterpFastHw++; else pathInterpFragHw++;
        m_RtPfn.CmdBeginRenderPass(cmd, &rpbiC, VK_SUBPASS_CONTENTS_INLINE);
        if (fastInterp2) {
            drawFastUpscaleBlit(cmd);
        } else {
            m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
            m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          m_InterpPipelineLayout, 0,
                                          1, &m_InterpDescSet2, 0, nullptr);
            struct { int srcW, srcH, upscaleMode, _pad; } pcInterp2 = {
                frame ? frame->width : 0, frame ? frame->height : 0, m_UpscaleMode, 0
            };
            if (pfnCmdPushConst2) {
                pfnCmdPushConst2(cmd, m_InterpPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                                 0, sizeof(pcInterp2), &pcInterp2);
            }
            m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
        }
        writeUpscaleTimestamp(cmd, false);  // 只量放大，不含 overlay
        drawOverlayInRenderPass(cmd);
        m_RtPfn.CmdEndRenderPass(cmd);
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-HW] §B2 frame#0 triple: interp_2 render pass OK (imgC=%u)",
                        imgIdxC);
        }
    }

    //  6b. Begin real-frame render pass — clear to opaque black.
    VkRenderPassBeginInfo rpbi = {};
    rpbi.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass           = m_RenderPass;
    rpbi.framebuffer          = m_Framebuffers[imgIdx];
    rpbi.renderArea.offset    = { 0, 0 };
    rpbi.renderArea.extent    = m_SwapchainExtent;
    rpbi.clearValueCount      = 1;
    rpbi.pClearValues         = &clearVal;
    writeUpscaleTimestamp(cmd, true);
    const bool fastRealHw = fastCycleHw && dispatchFastUpscale(cmd, 2,
        frame ? frame->width : 0, frame ? frame->height : 0);
    noteUpscalePaths(pathInterpFastHw, pathInterpFragHw, fastRealHw);
    m_RtPfn.CmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC] frame#0 CmdBeginRenderPass OK");

    //  6c. Bind pipeline + descriptor set, draw 3 vertices (fullscreen tri).
    //
    // §B-quality (d) 2026-05-06 — VIPLE_VKFRUC_REAL_USE_CRGB=1 path:
    // dual-mode real frame uses m_InterpPipeline reading m_FrucCurrRgbBuf
    // (compute-NV12→RGB output) instead of m_GraphicsPipeline (ycbcr sampler
    // on vkf->img[0]).  Reason: dual-present alternates [interp, real] at
    // 30Hz and the two NV12→RGB conversions (compute shader vs hardware
    // ycbcr sampler) produce subtly different RGB on the same input —
    // causing "上下抖動" even when interp content is identical to real.
    // Routing both through compute-NV12→RGB removes the asymmetry.
    // Single-mode (no FRUC) keeps original ycbcr path; no risk of regression.
    static std::atomic<bool> s_realPathLogged{false};
    // §B-quality (d) 2026-05-06 — VIPLE_VKFRUC_REAL_USE_CRGB env reads now
    // hoisted to top of renderFrame (line ~7757) for use by Path D too.
    // Local `useCrgbForReal` const inherited from outer scope.
    if (fastRealHw) {
        drawFastUpscaleBlit(cmd);
    } else if (useCrgbForReal) {
        m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
        m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      m_InterpPipelineLayout, 0,
                                      1, &m_RealCurrRgbDescSet, 0, nullptr);
        struct { int srcW, srcH, upscaleMode, _pad; } pcReal = {
            frame ? frame->width : 0, frame ? frame->height : 0, m_UpscaleMode, 0
        };
        auto getDevPa3 = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdPushConst3 = (PFN_vkCmdPushConstants)getDevPa3(m_Device, "vkCmdPushConstants");
        if (pfnCmdPushConst3) {
            pfnCmdPushConst3(cmd, m_InterpPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, sizeof(pcReal), &pcReal);
        }
        bool expected = false;
        if (s_realPathLogged.compare_exchange_strong(expected, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-REAL-PATH] dual-mode real frame using "
                        "m_InterpPipeline + m_FrucCurrRgbBuf (compute-NV12→RGB)");
        }
    } else {
        m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_GraphicsPipeline);
        m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      m_GraphicsPipelineLayout, 0,
                                      1, &m_SlotDescSet[slot], 0, nullptr);
        if (m_FrameFns.CmdPushConstants) {
            struct { int srcW, srcH, upscaleMode, _pad; } pcReal = {
                frame ? frame->width : 0, frame ? frame->height : 0, m_UpscaleMode, 0
            };
            m_FrameFns.CmdPushConstants(cmd, m_GraphicsPipelineLayout,
                                        VK_SHADER_STAGE_FRAGMENT_BIT,
                                        0, sizeof(pcReal), &pcReal);
        }
        bool expected = false;
        if (dualPresentThisFrame &&
            s_realPathLogged.compare_exchange_strong(expected, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-REAL-PATH] dual-mode real frame using "
                        "m_GraphicsPipeline + ycbcr sampler (default)");
        }
    }
    if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC] frame#0 CmdBindPipeline OK");
    if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC] frame#0 CmdBindDescriptorSets OK");
    if (!fastRealHw) {
        m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
    }
    if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC] frame#0 CmdDraw OK");

    // §J.3.f bug fix (2026-05-04) — HW path was missing the overlay draw
    // call that exists in renderFrameSw (lines 5513, 5533).  Without this,
    // Ctrl+Alt+Shift+S to toggle the perf overlay does nothing visible
    // when running m_SwMode=0 + FRUC + HW decode (notifyOverlayUpdated
    // stashes the surface but no consumer in HW renderFrame).
    writeUpscaleTimestamp(cmd, false);  // 只量放大 draw，不含 overlay
    drawOverlayInRenderPass(cmd);

    m_RtPfn.CmdEndRenderPass(cmd);
    if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC] frame#0 CmdEndRenderPass OK");

    //  6d. Transition AVVkFrame.img[0] to VK_IMAGE_LAYOUT_GENERAL so
    //      FFmpeg's decoder can re-use it as a reference frame.  We
    //      can't transition back to VIDEO_DECODE_DPB_KHR here because
    //      that layout is restricted to queues with VK_QUEUE_VIDEO_DECODE_BIT
    //      (spec).  GENERAL is universally compatible — FFmpeg's next
    //      decode does its own barrier GENERAL → DECODE_DPB on its
    //      decode queue (valid).  We update vkf->layout[0] = GENERAL
    //      below so FFmpeg knows the image's current layout when it
    //      issues that next barrier.
    // §B1a 2026-05-06 — oldLayout SHADER_READ_ONLY_OPTIMAL → GENERAL
    // matching B1a's acquireBar change (image stays in GENERAL).  This
    // is now a same-layout barrier — no transition — but still emits
    // the cache flush + execution dep needed before FFmpeg's next decode
    // queue submission re-uses the image.
    // §J.3.e.2.i.10f Path D — when active, this main cmd buffer didn't
    // touch vkf->img[0] (copy submit handled the image; main submit
    // uses our m_FrucCurrRgbBuf for fragment shader).  The releaseBar
    // for vkf->img[0] was already emitted in the copy cmd buffer.  Skip.
    if (!pathDActive) {
        VkImageMemoryBarrier releaseBar = {};
        releaseBar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        releaseBar.srcAccessMask       = VK_ACCESS_SHADER_READ_BIT;
        releaseBar.dstAccessMask       = 0;
        releaseBar.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
        releaseBar.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
        releaseBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        releaseBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        releaseBar.image               = vkf->img[0];
        releaseBar.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        releaseBar.subresourceRange.baseMipLevel   = 0;
        releaseBar.subresourceRange.levelCount     = 1;
        releaseBar.subresourceRange.baseArrayLayer = 0;
        releaseBar.subresourceRange.layerCount     = 1;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, nullptr, 0, nullptr, 1, &releaseBar);
        if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VKFRUC] frame#0 release barrier issued (to GENERAL)");
    }

    // §J.3.e.2.i.36 (v1.4.98) — ts[1] = cmd buf BOTTOM_OF_PIPE end (含 chain
    // dispatch + render passes + releaseBar).  partC submit 成功之後 set armed.
    if (m_FrucChainSyncTimerPool && pfnCmdWriteTimestamp_sct) {
        pfnCmdWriteTimestamp_sct(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                  m_FrucChainSyncTimerPool, fcsTimerBase + 1);
    }

    VkResult endVr = m_RtPfn.EndCommandBuffer(cmd);
    if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC] frame#0 EndCommandBuffer returned %d", (int)endVr);

    // ---- 7. Submit ----
    // §B1b 2026-05-06 — dual mode adds wait on second acquire sem +
    // signal on second renderDone sem (per-image, not per-slot, to avoid
    // sem-reuse race when imgIdxA != imgIdxB and they get re-acquired in
    // a different order).  Single mode keeps original 2-sem submit.
    if (dualPresentThisFrame) {
        // §B2 2026-05-06 — TRIPLE adds 4th wait sem (interp_2 acquire) +
        // 4th signal sem (interp_2 swapchain renderDone).  DUAL stays at 3.
        // §B-NVOF Phase 7B 2026-05-06 — when m_NvOfTimeline.waitValue() > 0 (= last
        // frame's OF V_out), add wait sem on m_NvOfTimelineSem so
        // this frame's vkCmdCopyImage to (now-swapped) input image waits for
        // last frame's OF to finish reading it.  Replaces CPU vkWaitSemaphores
        // in nvOF kick-off block (saves ~3-5 ms/frame block-on-CPU).
        // §REVIEW-1215 R067：不修——NVOF 的 timeline 等待全檔只有這一處；單張 present 與 async partC 的 submit 沒有等，
        // 鏈可能讀到上一幀還沒寫完的 flow。補等待會讓那兩條路徑每幀多等 OF queue（延遲與節拍都會變），要量測後才能決定。
        // §NVOF-TIMELINE：這裡等的值一定會到——成功由 SDK signal，失敗由 worker 補。
        bool waitNvOf = m_NvOfReady && m_NvOfTimeline.everHandedOff();
        VkSemaphore          waitSems[5]   = {};
        VkPipelineStageFlags waitMasks[5]  = {};
        uint64_t             waitVals[5]   = {};
        int wIdx = 0;
        waitSems[wIdx]  = m_SlotAcquireSem[slot][0];
        waitMasks[wIdx] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        waitVals[wIdx]  = 0; wIdx++;
        waitSems[wIdx]  = m_SlotAcquireSem[slot][1];
        waitMasks[wIdx] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        waitVals[wIdx]  = 0; wIdx++;
        if (triplePresentThisFrame) {
            waitSems[wIdx]  = m_SlotAcquireSem[slot][2];
            waitMasks[wIdx] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            waitVals[wIdx]  = 0; wIdx++;
        }
        // §J.3.e.2.i.10f Path D — when active, replace vkf->sem wait
        // with m_CopyDoneSem wait (cross-submit chain to copy buffer).
        // Stage mask = COMPUTE_SHADER (nv12rgb is the first consumer of
        // m_SwFrucNv12Buf which copy buffer wrote).  vkf wait already
        // satisfied in copy submit.
        if (pathDActive) {
            waitSems[wIdx]  = m_CopyDoneSem;
            waitMasks[wIdx] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            waitVals[wIdx]  = pathDCopyDoneVal; wIdx++;
        } else {
            waitSems[wIdx]  = vkf->sem[0];
            waitMasks[wIdx] = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                            | VK_PIPELINE_STAGE_TRANSFER_BIT;
            waitVals[wIdx]  = vkf->sem_value[0]; wIdx++;
        }
        if (waitNvOf) {
            waitSems[wIdx]  = m_NvOfTimelineSem;
            waitMasks[wIdx] = VK_PIPELINE_STAGE_TRANSFER_BIT;
            waitVals[wIdx]  = m_NvOfTimeline.waitValue(); wIdx++;
        }
        const int kWaitCount = wIdx;
        // §J.3.e.2.i.10f Path D — drop vkf->sem[0] signal from signalSems
        // (copy submit already signaled V+1).  TRIPLE: 4→3 sigs.  DUAL:
        // 3→2 sigs.
        const int kSigCount  = pathDActive ? (triplePresentThisFrame ? 3 : 2)
                                           : (triplePresentThisFrame ? 4 : 3);
        VkSemaphore     signalSems[4] = {
            m_SwapchainRenderDoneSem[imgIdxA],
            m_SwapchainRenderDoneSem[imgIdxB],
            // [2]: TRIPLE → renderDoneC; DUAL non-D → vkf->sem; DUAL+D → unused
            triplePresentThisFrame ? m_SwapchainRenderDoneSem[imgIdxC]
                                   : (pathDActive ? VK_NULL_HANDLE : vkf->sem[0]),
            // [3]: TRIPLE non-D → vkf->sem; D-active → unused; DUAL → unused
            pathDActive ? VK_NULL_HANDLE : vkf->sem[0]
        };
        uint64_t        signalVals[4] = {
            0, 0,
            triplePresentThisFrame ? 0 : (pathDActive ? 0 : (vkf->sem_value[0] + 1)),
            pathDActive ? 0 : (vkf->sem_value[0] + 1)
        };

        VkTimelineSemaphoreSubmitInfo tssi = {};
        tssi.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        tssi.waitSemaphoreValueCount   = (uint32_t)kWaitCount;
        tssi.pWaitSemaphoreValues      = waitVals;
        tssi.signalSemaphoreValueCount = (uint32_t)kSigCount;
        tssi.pSignalSemaphoreValues    = signalVals;
        VkSubmitInfo si = {};
        si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext                = &tssi;
        si.waitSemaphoreCount   = (uint32_t)kWaitCount;
        si.pWaitSemaphores      = waitSems;
        si.pWaitDstStageMask    = waitMasks;
        si.commandBufferCount   = 1;
        si.pCommandBuffers      = &cmd;
        si.signalSemaphoreCount = (uint32_t)kSigCount;
        si.pSignalSemaphores    = signalSems;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
            vr = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
        }
        if (vr != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] %s: vkQueueSubmit failed (%d)",
                         triplePresentThisFrame ? "triple" : "dual", (int)vr);
            // §REVIEW-1215 R067：async 與軟體路徑的送出點失敗時會記 device lost（teardown 靠它跳過 wait idle），這裡、下面單張
            // 那一處、Path D 的 copy 與 Phase 2B 的三個 submit 原本都漏了，一併補上。NVOF marker 的 submit 失敗只記 log、
            // 不返回，緊接著的主 submit 會遇到同一個錯誤並記下，沒有另外補。
            // §REVIEW-1215 R067：不修——device lost 以外的失敗（實務上只有記憶體不足）仍不處理：fence 已 reset，之後輪到同一個
            // slot 的 WaitForFences 會等不到；要補就得在這裡重建 fence 或推裝置重設，屬於每幀路徑的行為改動，沒辦法實機重現來驗。
            if (vr == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
            // §J.3.e.2.i.10f Path D — already unlocked after copy submit; skip.
            if (!pathDActive && vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }
    } else {
        VkSemaphore     waitSems[2]   = { m_SlotAcquireSem[slot][0], vkf->sem[0] };
        VkPipelineStageFlags waitMasks[2] = {
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_TRANSFER_BIT,
        };
        uint64_t        waitVals[2]   = { 0, vkf->sem_value[0] };
        VkSemaphore     signalSems[2] = { m_SlotRenderDoneSem[slot][0], vkf->sem[0] };
        uint64_t        signalVals[2] = { 0, vkf->sem_value[0] + 1 };
        VkTimelineSemaphoreSubmitInfo tssi = {};
        tssi.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        tssi.waitSemaphoreValueCount   = 2;
        tssi.pWaitSemaphoreValues      = waitVals;
        tssi.signalSemaphoreValueCount = 2;
        tssi.pSignalSemaphoreValues    = signalVals;
        VkSubmitInfo si = {};
        si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext                = &tssi;
        si.waitSemaphoreCount   = 2;
        si.pWaitSemaphores      = waitSems;
        si.pWaitDstStageMask    = waitMasks;
        si.commandBufferCount   = 1;
        si.pCommandBuffers      = &cmd;
        si.signalSemaphoreCount = 2;
        si.pSignalSemaphores    = signalSems;
        if (firstFrame) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VKFRUC] frame#0 about to QueueSubmit (queue=%p fence=%p sem[wait]=%p+%llu sem[signal]=%p+%llu)",
                                    (void*)m_GraphicsQueue, (void*)m_SlotInFlightFence[slot],
                                    (void*)vkf->sem[0], (unsigned long long)waitVals[1],
                                    (void*)vkf->sem[0], (unsigned long long)signalVals[1]);
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
            vr = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
        }
        if (vr != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC] vkQueueSubmit failed (%d)", (int)vr);
            if (vr == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);  // §REVIEW-1215 R067：同上，補記 device lost
            if (vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
            return;
        }
    }
    if (firstFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC] frame#0 vkQueueSubmit OK — first GPU work in flight");
    }

    // §B-NVOF Phase 4b/4c 2026-05-06 — kick off nvOFExecuteVk for this
    // frame's NV12 input (vkCmdCopyImage above already populated
    // m_NvOfInputCurr inside main cmd buf).  Pattern: small "marker" submit
    // signals m_NvOfTimelineSem at V_in (queue order ensures it fires after
    // main work completes).  nvOFExecuteVk waits V_in, signals V_out.
    // CPU does NOT wait for V_out — fire-and-forget for now (Phase 4d/5
    // will integrate the result into the chain).  Swap curr↔prev handles
    // for next frame.
    // §J.3.e.2.i.54 (v1.4.119) — m_NvOfActiveThisFrame 在 partA NvOf copy 處設定,
    // 跟 partA copy 一致 skip / 一致 fire. Worker busy 時 skip 整個 NVOF flow.
    if (m_NvOfActiveThisFrame && m_NvOfFuncList) {
        // §B-NVOF Phase 4b — skip the very first frame: m_NvOfInputPrev is
        // still UNDEFINED (never written) so OF on (curr, prev) would read
        // garbage from prev → undefined HW behaviour.  Use the first frame
        // just to populate curr; on swap, that becomes prev for frame 1+.
        // §REVIEW-1215 R067：不修——(1) 這個計數器（與 P2B、async 路徑各自的那一個）是 thread_local、不隨 renderer 重建歸零，
        // 重建後的第一幀不會走「只交換」的保護；(2) 第一幀只交換、不動 m_NvOfTimeline，所以第二幀的初始化 barrier 仍以
        // oldLayout=UNDEFINED 轉換已寫過的 Prev（規格允許丟內容）。兩者都只影響 NVOF 啟動後頭一兩幀的光流品質，
        // 要改得動三條路徑每幀的 NVOF 交換與 barrier 條件，需要 NVIDIA 實機比對光流輸出才驗得了。
        static thread_local uint32_t s_NvOfFrameCount = 0;
        const uint32_t frameNum = s_NvOfFrameCount++;
        if (frameNum == 0) {
            // first frame — only swap so frame 1 sees a valid prev.
            std::swap(m_NvOfInputCurr,    m_NvOfInputPrev);
            std::swap(m_NvOfInputCurrMem, m_NvOfInputPrevMem);
            std::swap(m_NvOfHandleCurr,   m_NvOfHandlePrev);
        }
        if (frameNum > 0) {
        const NvOfTimeline::Ticket ticket = m_NvOfTimeline.next();
        // 1) graphics-queue marker submit signaling V_in.
        VkTimelineSemaphoreSubmitInfo tsMark = {};
        tsMark.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        tsMark.signalSemaphoreValueCount = 1;
        tsMark.pSignalSemaphoreValues    = &ticket.in;
        VkSubmitInfo siMark = {};
        siMark.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        siMark.pNext                = &tsMark;
        siMark.commandBufferCount   = 0;
        siMark.signalSemaphoreCount = 1;
        siMark.pSignalSemaphores    = &m_NvOfTimelineSem;
        VkResult vrMark;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            vrMark = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &siMark, VK_NULL_HANDLE);
        }
        if (vrMark == VK_SUCCESS) {
            m_NvOfTimeline.markerSubmitted(ticket);
            // §J.3.e.2.i.53 (v1.4.118) — Single-cmd (sync chain) path: dispatch
            // SDK call to worker thread (off render thread). Render thread does
            // optimistic swap below.
            if (nvOfWorkerSubmit(ticket,
                                 m_NvOfHandleCurr, m_NvOfHandlePrev, m_NvOfHandleFlow)) {
            // Periodic log: don't spam every frame; first frame + every ~5s.
            static std::atomic<int> s_ofExecLogCount{0};
            int n = s_ofExecLogCount.fetch_add(1, std::memory_order_relaxed);
            if (n == 0 || (n % 300 == 0)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-NVOF] nvOFExecuteVk dispatched #%d "
                            "(V_in=%llu V_out=%llu, single-cmd path, async to worker)",
                            n,
                            (unsigned long long)ticket.in,
                            (unsigned long long)ticket.out);
            }
            m_NvOfTimeline.handedOff(ticket);
            // §B-NVOF Phase 7B 2026-05-06 — async cross-queue. Sync via timeline
            // sem in NEXT frame's main submit wait list (= m_NvOfTimeline.waitValue()).
            // §J.3.e.2.i.53 (v1.4.118) — 樂觀 swap, SDK 失敗 worker thread 自行補 signal 並
            // demote m_NvOfReady, chain 下幀讀 stale flow (1-frame artifact).
            std::swap(m_NvOfInputCurr,    m_NvOfInputPrev);
            std::swap(m_NvOfInputCurrMem, m_NvOfInputPrevMem);
            std::swap(m_NvOfHandleCurr,   m_NvOfHandlePrev);
            // §J.3.e.2.i.48 (v1.4.112) — flow ping-pong swap
            std::swap(m_NvOfFlowImage,    m_NvOfFlowImagePrev);
            std::swap(m_NvOfFlowImageMem, m_NvOfFlowImagePrevMem);
            std::swap(m_NvOfHandleFlow,   m_NvOfHandleFlowPrev);
            }  // end if (nvOfWorkerSubmit)
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-NVOF] marker QueueSubmit failed vr=%d", (int)vrMark);
        }
        }  // end if (frameNum > 0)
    }

    // ---- 8. Update AVVkFrame state ----
    // §J.3.e.2.i.3.e: tell FFmpeg the image's new state so it can issue
    // a correct barrier (GENERAL → DECODE_DPB) on its decode queue when
    // it re-uses this image as a reference frame.
    // §J.3.e.2.i.10f Path D — when active, this state was already updated
    // after the copy submit (vkf->sem_value[0] += 1, layout = GENERAL,
    // unlock_frame called).  Skip both blocks.
    if (!pathDActive) {
        vkf->access[0]     = (VkAccessFlagBits)0;
        vkf->layout[0]     = VK_IMAGE_LAYOUT_GENERAL;
        vkf->sem_value[0] += 1;

        // ---- 9. Unlock AVVkFrame ----
        if (vkfc->unlock_frame) vkfc->unlock_frame(fc, vkf);
    }

    // §J.3.e.2.i.36 (v1.4.98) — single-cmd path submit succeeded → mark
    // sync timer slot armed.  跑到這裡 vrPost / vr 已 success (vrPost 在
    // line 10688+, vr 在 line 10729+; submit fail 已 early-return).
    if (m_FrucChainSyncTimerPool) {
        // §REVIEW-1215 R067：不修——這幾個 TimerArmed 旗標（sync、async、Phase 2B）讀完不會清，timer slot 也和 frame slot
        // 各自遞增，早退的幀可能讓下一次讀到上一筆或還沒完成的 query。讀到的是餵給自動檔位與節流的 GPU 時間，
        // 改讀取時機或加 WAIT 會改變量測口徑（WAIT 還會在每幀路徑上多一個等待），要對照 [VIPLE-VKFRUC-Stats] 才知道影響。
        m_FrucChainSyncTimerArmed[fcsTimerSlot] = true;
    }

    // ---- 10. Present ----
    // Order:
    //   DUAL:   piA (interp midpoint) → piB (real)
    //   EXTRAP: piB (real) → piA (extrapolation, §FLAT-FRUC-SRV 低延遲)
    //   TRIPLE: piA (interp 1/3) → piC (interp 2/3) → piB (real)
    if (dualPresentThisFrame) {
        VkPresentInfoKHR piA = {};
        piA.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        piA.waitSemaphoreCount = 1;
        piA.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxA];
        piA.swapchainCount     = 1;
        piA.pSwapchains        = &m_Swapchain;
        piA.pImageIndices      = &imgIdxA;
        VkPresentInfoKHR piB = {};
        piB.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        piB.waitSemaphoreCount = 1;
        piB.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxB];
        piB.swapchainCount     = 1;
        piB.pSwapchains        = &m_Swapchain;
        piB.pImageIndices      = &imgIdxB;
        const bool hwExtrapOrder = (!triplePresentThisFrame && m_SrvAssistActive && m_SrvExtrap);
        if (hwExtrapOrder) {
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
            }
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] extrap: present(real) returned %d", (int)vr);
            }
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
            }
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] extrap: present(extrap) returned %d", (int)vr);
            }
            notePresentResult("HW extrap present", vr);
        } else {
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
            }
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] %s: present(interp%s) returned %d",
                            triplePresentThisFrame ? "triple" : "dual",
                            triplePresentThisFrame ? " 1/3" : "",
                            (int)vr);
            }
            if (triplePresentThisFrame) {
                VkPresentInfoKHR piC = {};
                piC.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                piC.waitSemaphoreCount = 1;
                piC.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxC];
                piC.swapchainCount     = 1;
                piC.pSwapchains        = &m_Swapchain;
                piC.pImageIndices      = &imgIdxC;
                {
                    std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                    vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piC);
                }
                if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC] triple: present(interp 2/3) returned %d", (int)vr);
                }
            }
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
            }
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] %s: present(real) returned %d",
                            triplePresentThisFrame ? "triple" : "dual", (int)vr);
            }
            notePresentResult("HW dual present", vr);
        }
        if (firstFrame) {
            if (triplePresentThisFrame) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-HW] §B2 frame#0 TRIPLE OK — interp_1 imgA=%u + interp_2 imgC=%u + real imgB=%u presented",
                            imgIdxA, imgIdxC, imgIdxB);
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-HW] §B1b frame#0 DUAL OK — interp imgA=%u + real imgB=%u presented",
                            imgIdxA, imgIdxB);
            }
        }
    } else {
        VkPresentInfoKHR pi = {};
        pi.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores    = &m_SlotRenderDoneSem[slot][0];
        pi.swapchainCount     = 1;
        pi.pSwapchains        = &m_Swapchain;
        pi.pImageIndices      = &imgIdx;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &pi);
        }
        if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] vkQueuePresentKHR returned %d", (int)vr);
        }
        notePresentResult("HW single present", vr);
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] frame#0 vkQueuePresentKHR OK — first frame complete");
        }
    }

    // §B1a 2026-05-06 — periodic Stats / GPU-PROF emit, ported from
    // renderFrameSw §J.3.e.2.i.6 block.  Independent thread_local state
    // so SW + HW path don't cross-contaminate.  SW-PROF (memcpy/wait/
    // submit/present per-phase) is SW-specific and omitted here.
    {
        using namespace std::chrono;
        static thread_local steady_clock::time_point s_HwLastPresent{};
        static thread_local steady_clock::time_point s_HwBucketStart{};
        static thread_local std::vector<double> s_HwFrameMsRing;
        static thread_local uint64_t s_HwCumulReal = 0;
        static thread_local uint64_t s_HwCumulInterp = 0;
        auto now = steady_clock::now();
        if (s_HwLastPresent.time_since_epoch().count() != 0) {
            double dtMs = duration_cast<duration<double, std::milli>>(now - s_HwLastPresent).count();
            s_HwFrameMsRing.push_back(dtMs);
        } else {
            s_HwBucketStart = now;
        }
        s_HwLastPresent = now;
        s_HwCumulReal++;
        if (triplePresentThisFrame) {
            s_HwCumulInterp += 2;  // §B2: TRIPLE 每 server frame 推 2 張 interp
        } else if (dualPresentThisFrame) {
            s_HwCumulInterp++;
        }

        double bucketSec = duration_cast<duration<double>>(now - s_HwBucketStart).count();
        if (bucketSec >= 5.0 && !s_HwFrameMsRing.empty()) {
            std::vector<double> sorted = s_HwFrameMsRing;
            std::sort(sorted.begin(), sorted.end());
            auto pct = [&](double q) -> double {
                size_t idx = (size_t)((sorted.size() - 1) * q + 0.5);
                if (idx >= sorted.size()) idx = sorted.size() - 1;
                return sorted[idx];
            };
            double sum = 0;
            for (double v : sorted) sum += v;
            double mean = sum / sorted.size();
            double fps = sorted.size() / bucketSec;

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-Stats] %s n=%zu fps=%.2f ft_mean=%.2fms "
                        "p50=%.2f p95=%.2f p99=%.2f p99.9=%.2f (window %.1fs)",
                        m_DualMode ? "dual-present" : "single-present",
                        sorted.size(), fps, mean,
                        pct(0.50), pct(0.95), pct(0.99), pct(0.999),
                        bucketSec);
            int gpuN = m_FrucGpuUsCount;
            double gpuTotalUs = (gpuN > 0) ? (m_FrucGpuUsAccum / gpuN) : 0.0;
            double sNv12 = (gpuN > 0) ? (m_FrucGpuStageUsAccum[0] / gpuN) : 0.0;
            double sMe   = (gpuN > 0) ? (m_FrucGpuStageUsAccum[1] / gpuN) : 0.0;
            double sMed  = (gpuN > 0) ? (m_FrucGpuStageUsAccum[2] / gpuN) : 0.0;
            double sWarp = (gpuN > 0) ? (m_FrucGpuStageUsAccum[3] / gpuN) : 0.0;
            double sCopy = (gpuN > 0) ? (m_FrucGpuStageUsAccum[4] / gpuN) : 0.0;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-Stats] cumul real=%llu interp=%llu "
                        "compute_gpu_total=%.3fms (n=%d) "
                        "(swMode=%d frucMode=%d dualMode=%d)",
                        (unsigned long long)s_HwCumulReal,
                        (unsigned long long)s_HwCumulInterp,
                        gpuTotalUs / 1000.0,
                        gpuN,
                        m_SwMode ? 1 : 0, m_FrucMode ? 1 : 0, m_DualMode ? 1 : 0);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-GPU-PROF] nv12rgb=%.0fus me=%.0fus "
                        "median=%.0fus warp=%.0fus copy=%.0fus "
                        "(total=%.0fus, n=%d)",
                        sNv12, sMe, sMed, sWarp, sCopy,
                        gpuTotalUs, gpuN);
            m_FrucGpuUsAccum = 0.0;
            for (int i = 0; i < kFrucStageCount; ++i) {
                m_FrucGpuStageUsAccum[i] = 0.0;
            }
            m_FrucGpuUsCount = 0;
            s_HwFrameMsRing.clear();
            s_HwBucketStart = now;
        }
    }
}

// §J.3.e.2.i.3.e-SW — software-upload renderFrame.  Dispatched from
// renderFrame() when m_SwMode is set.  Frame is AV_PIX_FMT_NV12 in CPU
// memory: data[0]=Y plane (linesize[0] stride), data[1]=UV plane
// (linesize[1] stride).  We:
//   1. memcpy Y + UV planes into the persistent staging buffer
//   2. Acquire next swapchain image (binary acquire sem)
//   3. Wait this slot's fence, reset
//   4. Record cmd buffer:
//        a. barrier upload image → TRANSFER_DST_OPTIMAL (or UNDEFINED→DST first frame)
//        b. vkCmdCopyBufferToImage staging → image (one region per plane)
//        c. barrier upload image → SHADER_READ_ONLY_OPTIMAL
//        d. begin renderpass on framebuffer[imgIdx]
//        e. bind pipeline + descriptor (already pointing at upload image view)
//        f. cmdDraw(3,1,0,0)
//        g. end renderpass
//   5. submit (wait acquireSem, signal renderDoneSem + fence) + present
void VkFrucRenderer::renderFrameSw(AVFrame* frame)
{
    // §REVIEW-1215 SV-R067：空指標檢查要排在任何解參考 frame（開頭幾幀 log 與 prepareSrvAssistField）之前，
    // 否則傳入 nullptr 時還沒走到原本的檢查就會先當掉。
    if (frame == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VKFRUC-SW] null frame");
        return;
    }

    // v1.4.156 §R2-ζ-1: SW path 也每 frame call autotier (見 renderFrame 同樣處理).
    if (m_FrucMode && m_StreamFps.load(std::memory_order_relaxed) > 0) {
        runAutotierTransition();
    }

    // §J.3.e.2.i.57 (v1.4.122) — latency-aware adaptive frame drop (mirror HW path).
    // 同 renderFrame: 偵測 latency 達 threshold 則 skip chain (decoder pull
    // 不變, present 維持上一幀). 跟 HW path 共用 step state, 切 mode 不混亂.
    if (computeLatencyThrottleDrop()) {
        if (m_SrvAssistActive) {
            prepareSrvAssistField(frame, 0, 0, 0, false);
        }
        return;
    }

    static std::atomic<uint64_t> s_FrameCountSw{0};
    uint64_t fnum = s_FrameCountSw.fetch_add(1, std::memory_order_relaxed);
    bool firstFrame = (fnum < 3);

    // §FLAT-FRUC-SRV-AUTO：client 端體驗指標（真實出幀間隔、補幀 GPU 成本）交給共用的停用判斷
    if (FlatMv::expected()) {
        static uint64_t s_LastSrvFrameMs = 0;
        const uint64_t srvNow = SDL_GetTicks64();
        const double gapMs = s_LastSrvFrameMs ? (double)(srvNow - s_LastSrvFrameMs) : 0.0;
        s_LastSrvFrameMs = srvNow;
        const int streamFps = m_StreamFps.load(std::memory_order_relaxed);
        FlatMv::noteClientFrame(gapMs, streamFps > 0 ? 1000.0 / (double)streamFps : 16.6667,
                                m_SrvLastWarpMs, m_SrvAssistActive);
    }

    // §J.3.e.2.i.6 SW-PROF — per-phase profile timestamps for [VIPLE-VKFRUC-SW-PROF]
    // breakdown logging.  Recorded with steady_clock::now() at each phase boundary
    // so we can identify which step (memcpy / fence / submit / present) is the
    // largest contributor to p95/p99 frame time variance.
    auto _profT0 = std::chrono::steady_clock::now();
    auto _profT1 = _profT0;  // after memcpy
    auto _profT2 = _profT0;  // after WaitForFences
    auto _profT3 = _profT0;  // after QueueSubmit
    auto _profT4 = _profT0;  // after QueuePresent

    if (firstFrame) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SW] frame#%llu ENTRY format=%d w=%d h=%d "
                    "data[0]=%p data[1]=%p linesize[0]=%d linesize[1]=%d",
                    (unsigned long long)fnum, (int)frame->format,
                    frame->width, frame->height,
                    (void*)frame->data[0], (void*)frame->data[1],
                    frame->linesize[0], frame->linesize[1]);
    }

    // VipleStream: Ctrl+Alt+Shift+F runtime hotkey snapshot.  toggleFRUC()
    // 把 m_FRUCPaused 翻轉後，下一幀進這裡讀到的快照值決定本幀是否走
    // dual-present / FRUC compute / interp render pass。一律快照同一份
    // atomic 值避免本幀內 partial state（例如 acquire 走 dual 但 submit
    // 走 single → 半個 swapchain image 沒 release 卡到下一幀）.
    const bool frucPausedThisFrame = m_FRUCPaused.load();
    // v1.4.153 §R2-γ-4: m_EffectiveRatio runtime gate (SW path 同 HW).
    const int effRatioThisFrameSw = m_EffectiveRatio.load(std::memory_order_acquire);
    const bool dualPresentThisFrame =
        (effRatioThisFrameSw >= 2 && m_DualMode && m_FrucMode && m_FrucReady
         && !isFrucEffectivelyDisabled() && !frucPausedThisFrame);
    // §J.3.e.2.i.8 Phase 1.5 — gate logic:
    //   isSynthFrame   = data[0] is null (Phase 1.5 ffmpeg.cpp path)
    //   useNativeDecode = native chain has produced a sample-able m_SwUploadImage
    // Combinations:
    //   synth + native ready       → render native (Phase 1.5 default)
    //   synth + native NOT ready   → drop frame (Pacer delivers next)
    //   real ffmpeg + native ready → render native (parallel mode — prioritize native data)
    //   real ffmpeg + native NOT   → render via staging upload (Phase 0/1 SW path)
    bool isSynthFrame = (frame->data[0] == nullptr);
    bool useNativeDecodeEarly = (m_NewestDecodedSlot.load(std::memory_order_acquire) >= 0)
                              && (m_DpbSharedImage != VK_NULL_HANDLE)
                              && m_SwImageLayoutInited;

    // §J.3.e.2.i.8 Phase 1.5 attempt — earlier we tried CPU-side WaitForFences
    // on m_DecodeFence here, but Pacer-thread WaitForFences races
    // submitDecodeFrame's ResetFences → VUID-vkResetFences-pFences-01123.
    // Removed; sync to next decode is via decode submit's WaitForFences on
    // m_LastGraphicsFence (graphics queue's own per-slot fence).

    if (isSynthFrame && !useNativeDecodeEarly) {
        // Synthetic frame but native decode chain not ready yet (slot not
        // published / DPB not allocated / first decode not yet completed).
        // Drop this frame quietly — Pacer will deliver the next one.
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] synth frame dropped — native decode not ready "
                        "(newestSlot=%d dpbImg=%p layoutInited=%d)",
                        m_NewestDecodedSlot.load(),
                        (void*)m_DpbSharedImage, (int)m_SwImageLayoutInited);
        }
        return;
    }
    if (!isSynthFrame) {
        if (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_NV12) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] unexpected pixfmt %d (want YUV420P=%d or NV12=%d)",
                        frame->format, (int)AV_PIX_FMT_YUV420P, (int)AV_PIX_FMT_NV12);
            return;
        }
        if (frame->width != m_SwImageWidth || frame->height != m_SwImageHeight) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] resolution mismatch %dx%d vs allocated %dx%d",
                        frame->width, frame->height, m_SwImageWidth, m_SwImageHeight);
            return;
        }
    }
    // Synth frames: dimensions trusted from m_SwImageWidth/Height (set at
    // createSwUploadResources time using actual stream params).

    // ---- 1a. Slot rotation + fence wait BEFORE memcpy ----
    // Async upload pipelining: writing the staging buffer for this slot
    // races with the GPU read from the SAME slot's prior submission.  Wait
    // on the per-slot in-flight fence first → guarantees prior CmdCopyBuffer-
    // ToImage retired this slot's region.  CPU memcpy of slot N then runs in
    // parallel with the GPU upload of slot N±1 from the previous frame.
    uint32_t slot = m_CurrentSlot;
    m_CurrentSlot = (m_CurrentSlot + 1) % kFrucFramesInFlight;
    // §J.3.e.2.i.8 Phase 1.5c-final — early-out if previous call detected
    // device-lost.  ONLY mode at high submission rate triggers GPU TDR
    // / driver hang after 24-57 sec on NV 596.84.  Without this gate we'd
    // cascade through hundreds of VUID errors per second.
    if (m_DeviceLost.load(std::memory_order_acquire)) {
        return;
    }
    {
        VkResult wfRes = m_RtPfn.WaitForFences(m_Device, 1, &m_SlotInFlightFence[slot], VK_TRUE, UINT64_MAX);
        if (wfRes != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-SW] §J.3.e.2.i.8 1.5c — WaitForFences slot=%u rc=%d (device lost) — disabling native path",
                         slot, (int)wfRes);
            m_DeviceLost.store(true, std::memory_order_release);
            return;
        }
        // §REVIEW-1104：fence 改在真正送出前才 reset——之前在函式開頭 reset，中途 acquire／建 view 失敗就 return，fence 永遠不會 signal，下一次輪到這個 slot 的 WaitForFences(UINT64_MAX) 會卡死（視窗縮放時 acquire 常回 OUT_OF_DATE）
    }
    // §UPSCALE-AUTO：讀上一個用到這個 slot 的放大成本，再決定這一幀的檔位。
    pollUpscaleTimer(slot);
    {
        const int usSrcW = frame->width > 0 ? frame->width : m_SwImageWidth;
        const int usSrcH = frame->height > 0 ? frame->height : m_SwImageHeight;
        const int usDstW = (int)m_SwapchainExtent.width;
        const int usDstH = (int)m_SwapchainExtent.height;
        const bool upscaling = usSrcW > 0 && usSrcH > 0 && usDstW > 0 && usDstH > 0 &&
                               (usSrcW < usDstW || usSrcH < usDstH);
        m_UpscaleActive.store(upscaling, std::memory_order_relaxed);
        if (upscaling) {
            m_AutoUpscale.notifyGeometry(usSrcW, usSrcH, usDstW, usDstH);
        }
        const int tier = m_AutoUpscale.currentTier();
        m_UpscaleMode = !upscaling ? 0 :
            (tier == UpscaleAuto::TIER_CATMULL_ROM_CAS ? 2 :
             tier == UpscaleAuto::TIER_CATMULL_ROM ? 1 : 0);
        m_UpsTimerSlot = slot;
        m_UpsTimerIndex = 0;
        m_UpsTimerCount[slot] = 0;
        m_UpsTimerResetThisFrame = false;
        m_UpsTimerActiveSlot[slot] = false;  // writeUpscaleTimestamp() 真的寫了才設 true
        m_UpsTimerTier[slot] = tier;
    }
    // §B-DUMP — same fence-wait flush point as renderFrame (HW path).
    flushDumpSlotIfPending(slot);
    _profT2 = std::chrono::steady_clock::now();

    // ---- 1b. memcpy/repack Y + UV into staging (NV12 layout) ----
    // FRUC compute path's m_FrucNv12RgbDescSet has a hard-coded {Y@0, UV@W*H}
    // binding pointing into m_SwStagingBuffer (slot 0 region).  When FRUC is
    // active we always write to slot 0 so its read sees the freshest frame —
    // forfeiting the async win for that path but preserving its current
    // semantics until the FRUC desc sets are made per-slot.  When FRUC is off
    // (the SW-only benchmark / production path), each slot writes its own
    // region and the GPU reads its own region in CmdCopyBufferToImage below.
    const int W = m_SwImageWidth;
    const int H = m_SwImageHeight;
    // §REVIEW-1215 R067：不修——補幀開啟時兩個 slot 共用 staging 的 offset 0（補幀的 descriptor 固定綁 offset 0），
    // 這一幀只等自己 slot 的 fence，上一幀的 NV12→RGB 可能還在讀。要修得讓 descriptor 跟著 slot 換，或每幀多等一個 fence，
    // 都是每幀路徑的等待與綁定改動；軟體上傳不是預設路徑（§J.3.f 之後預設走硬體解碼）。
    const VkDeviceSize stagingSlotOffset =
        m_FrucMode ? 0 : (VkDeviceSize)slot * m_SwStagingPerSlot;
    auto _profT1aY = std::chrono::steady_clock::now();
    if (!useNativeDecodeEarly) {
        uint8_t* dst = (uint8_t*)m_SwStagingMapped + stagingSlotOffset;
        // Y plane: same layout for both YUV420P and NV12, just stride-fix
        // copy.  Tested manual SSE2 non-temporal stores (Round 14) and they
        // *regressed* — modern libc memcpy is already hand-tuned with
        // prefetching + NT-store cadence + alignment handling that beats a
        // naive 64-byte _mm_stream_si128 loop.  Empirical at 4K AV1: NT-store
        // raised mem_Y mean 770→920µs and dropped AV1 throughput 76→62fps.
        // Conclusion: trust the compiler's memcpy here; revisit only if a
        // future profile shows libc memcpy NOT using NT-stores on this path.
        for (int y = 0; y < H; y++) {
            memcpy(dst + y * W, frame->data[0] + y * frame->linesize[0], W);
        }
        _profT1aY = std::chrono::steady_clock::now();
        // UV plane:
        //   NV12 input → already interleaved, plain memcpy each row (W bytes, H/2 rows)
        //   YUV420P input → 3 planes (Y, U, V); interleave U+V to get NV12 UV layout
        uint8_t* uvDst = dst + W * H;
        if (frame->format == AV_PIX_FMT_NV12) {
            if (frame->data[1] == nullptr) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-SW] NV12 frame missing data[1]");
                return;
            }
            for (int y = 0; y < H / 2; y++) {
                memcpy(uvDst + y * W, frame->data[1] + y * frame->linesize[1], W);
            }
        } else {
            // YUV420P: data[1]=U plane (W/2 × H/2), data[2]=V plane (W/2 × H/2)
            if (frame->data[1] == nullptr || frame->data[2] == nullptr) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-SW] YUV420P frame missing U/V plane");
                return;
            }
            // U+V byte-by-byte interleave is the dominant memcpy cost at 4K
            // (~1.24ms vs Y plane ~760us, profiled with [VIPLE-VKFRUC-SW-PROF]
            // mem_Y / mem_UV split).  SSE2 _mm_unpacklo/hi_epi8 interleaves
            // 16 bytes of U with 16 bytes of V into 32 bytes UV in one
            // instruction pair → ~3-5× faster on the inner loop, mostly
            // memory-bandwidth limited at the 32-byte stores.  All x86
            // moonlight-qt build targets carry SSE2; arm builds (none today)
            // would need a NEON path or fall back to the scalar loop.
            const int halfW = W / 2;
            for (int y = 0; y < H / 2; y++) {
                const uint8_t* uRow = frame->data[1] + y * frame->linesize[1];
                const uint8_t* vRow = frame->data[2] + y * frame->linesize[2];
                uint8_t* dstRow = uvDst + y * W;
                int x = 0;
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
                for (; x + 16 <= halfW; x += 16) {
                    __m128i u = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uRow + x));
                    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(vRow + x));
                    __m128i lo = _mm_unpacklo_epi8(u, v);
                    __m128i hi = _mm_unpackhi_epi8(u, v);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dstRow + 2 * x),       lo);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dstRow + 2 * x + 16),  hi);
                }
#endif
                // Scalar tail (handles the final < 16 bytes per row, plus the
                // entire row when SSE2 isn't available).
                for (; x < halfW; x++) {
                    dstRow[2 * x + 0] = uRow[x];  // U
                    dstRow[2 * x + 1] = vRow[x];  // V
                }
            }
        }
    }
    // §J.3.e.2.i.8 Phase 1.5 — when useNativeDecodeEarly, the staging memcpy
    // is skipped entirely.  Decode-queue cmd buffer in submitDecodeFrame
    // already copied DPB layer → m_SwUploadImage in SHADER_READ_ONLY layout.
    _profT1 = std::chrono::steady_clock::now();
    // (Y vs UV memcpy split timing is captured below in the stats block.)
    double yMemUs  = std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(_profT1aY - _profT2).count();
    double uvMemUs = std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(_profT1 - _profT1aY).count();

    // Acquire 1 (real) image for single mode, or 2 (interp + real) for dual.
    uint32_t imgIdxA = 0;  // interp slot (only used in dual mode)
    uint32_t imgIdxB = 0;  // real frame slot (always)
    // §REVIEW-1213 H20：前一幀部分 acquire 失敗、已推 SDL_RENDER_DEVICE_RESET，重建前不再 acquire。
    if (swapchainUnusable()) {
        return;
    }
    if (dualPresentThisFrame) {
        VkResult vrA = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][0],
                                                    VK_NULL_HANDLE, &imgIdxA);
        if (vrA != VK_SUCCESS && vrA != VK_SUBOPTIMAL_KHR) {
            noteAcquireFailure("SW dual imgA", vrA);
            return;
        }
        VkResult vrB = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][1],
                                                    VK_NULL_HANDLE, &imgIdxB);
        if (vrB != VK_SUCCESS && vrB != VK_SUBOPTIMAL_KHR) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-SW] dual: acquire real imgB failed (%d)", (int)vrB);
            abandonSwapchainAfterPartialAcquire("SW dual imgB", (int)vrB);  // §REVIEW-1213 H20：imgA 已取得
            return;
        }
    } else {
        VkResult vrA = m_RtPfn.AcquireNextImageKHR(m_Device, m_Swapchain, UINT64_MAX,
                                                    m_SlotAcquireSem[slot][0],
                                                    VK_NULL_HANDLE, &imgIdxB);
        if (vrA != VK_SUCCESS && vrA != VK_SUBOPTIMAL_KHR) {
            noteAcquireFailure("SW single", vrA);
            return;
        }
    }
    uint32_t imgIdx = imgIdxB;  // legacy alias for the existing single-render code below

    // §J.3.e.2.i.28 (v1.4.90) — FRUC chain async compute wiring.
    //
    // Gate 啟用時走三 cmd buf chain (跟 single-cmd path 互斥):
    //   partA  (graphics, m_SlotPreCmdBuf[slot])  — NV12 image→buffer copy +
    //                                              barriers + drain/upload
    //                                              overlay + release
    //                                              m_SwFrucNv12Buf ownership
    //                                              (graphics → compute).
    //                                              Wait: m_TimelineSem@decode
    //                                              (TRANSFER stage).
    //                                              Signal: m_ComputeTimelineSem
    //                                              @V_pre.
    //   cmpCmd (compute,  m_ComputeCmdBuf[slot]) — recordFrucChainOnCompute
    //                                              (acquire input + chain
    //                                              dispatches + release outputs).
    //                                              Wait: m_ComputeTimelineSem
    //                                              @V_pre (COMPUTE stage).
    //                                              Signal: m_ComputeTimelineSem
    //                                              @V_post.
    //   partC  (graphics, m_SlotPostCmdBuf[slot]) — acquire interp/curr ownership
    //                                              + dual-present render pass +
    //                                              real-frame render pass.
    //                                              Wait: m_ComputeTimelineSem
    //                                              @V_post (FRAGMENT) +
    //                                              m_SlotAcquireSem (COLOR_ATT).
    //                                              Signal: renderDone[A,B] +
    //                                              m_GfxTimelineSem +
    //                                              fence m_SlotInFlightFence.
    //
    // 任何 record / submit 失敗 → demote m_FrucChainAsyncAvailable=false +
    // return (該 frame 視覺斷掉一次, 下 frame gate 走 single-cmd path).
    // §J.3.e.2.i.60 (v1.4.127) — same tier-aware ASYNC gate as HW path.
    const auto _tierCfgSw = tierConfig((VkFrucTier)m_CurrentTier.load(std::memory_order_relaxed));
    const bool frucChainAsyncActive = !m_SrvAssistActive
                                  && m_FrucChainAsyncRequested
                                  && m_FrucChainAsyncAvailable
                                  && !m_FrucChainAsyncTempDisabled.load(std::memory_order_relaxed)  // v1.4.109
                                  && _tierCfgSw.useAsync                                            // v1.4.127
                                  && useNativeDecodeEarly
                                  && m_FrucMode && m_FrucReady && !frucPausedThisFrame
                                  && m_CurrentTier.load(std::memory_order_relaxed) != (int)VkFrucTier::DISABLED
                                  && m_SwImageLayoutInited
                                  && m_ComputeTimelineSem != VK_NULL_HANDLE
                                  && m_ComputeQueue       != VK_NULL_HANDLE
                                  && m_ComputeQueueFamily != UINT32_MAX
                                  && m_ComputeQueueFamily != m_QueueFamily
                                  && m_SlotPreCmdBuf[slot]  != VK_NULL_HANDLE
                                  && m_SlotPostCmdBuf[slot] != VK_NULL_HANDLE
                                  && m_ComputeCmdBuf[slot]  != VK_NULL_HANDLE;

    if (frucChainAsyncActive) {
        VkCommandBuffer preCmd  = m_SlotPreCmdBuf[slot];
        VkCommandBuffer cmpCmd  = m_ComputeCmdBuf[slot];
        VkCommandBuffer postCmd = m_SlotPostCmdBuf[slot];

        m_RtPfn.ResetCommandBuffer(preCmd, 0);
        m_RtPfn.ResetCommandBuffer(postCmd, 0);
        // (cmpCmd reset+begin+end 全在 recordFrucChainOnCompute 內.)

        VkCommandBufferBeginInfo cbbi2C = {};
        cbbi2C.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi2C.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        // §J.3.e.2.i.35 (v1.4.97) — SW path PROF (mirror HW v1.4.95-96).
        // 共用 m_FrucChainAsyncTimerPool / Slot / Armed / metrics (SW + HW
        // 互斥, 一個 frame 只 trigger 一個).  6 ts × kFrucFramesInFlight
        // (partA TOP/BOTTOM + cmpCmd TOP/BOTTOM + partC TOP/BOTTOM).
        auto getDevPaSwT = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdResetQueryPool_swt  = (PFN_vkCmdResetQueryPool)getDevPaSwT(m_Device, "vkCmdResetQueryPool");
        auto pfnCmdWriteTimestamp_swt  = (PFN_vkCmdWriteTimestamp)getDevPaSwT(m_Device, "vkCmdWriteTimestamp");
        auto pfnGetQueryPoolResults_swt = (PFN_vkGetQueryPoolResults)getDevPaSwT(m_Device, "vkGetQueryPoolResults");

        const uint32_t fcaTimerSlotSw = m_FrucChainAsyncTimerSlot;
        const uint32_t fcaTimerBaseSw = fcaTimerSlotSw * 6;
        if (m_FrucChainAsyncTimerPool && pfnGetQueryPoolResults_swt
            && m_FrucChainAsyncTimerArmed[fcaTimerSlotSw]) {
            uint64_t ts[6] = {};
            VkResult qrSwT = pfnGetQueryPoolResults_swt(m_Device, m_FrucChainAsyncTimerPool,
                fcaTimerBaseSw, 6, sizeof(ts), ts, sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT);
            if (qrSwT == VK_SUCCESS && ts[5] >= ts[0]) {
                const double ns2us = m_FrucTimerNsPerTick / 1000.0;
                auto safeDurSw = [](uint64_t a, uint64_t b) -> uint64_t {
                    return (b >= a) ? (b - a) : 0;
                };
                m_FrucChainAsyncGpuPartAUsAccum   += (double)safeDurSw(ts[0], ts[1]) * ns2us;
                m_FrucChainAsyncGpuCmpDurUsAccum  += (double)safeDurSw(ts[2], ts[3]) * ns2us;
                m_FrucChainAsyncGpuCmpWaitUsAccum += (double)safeDurSw(ts[1], ts[4]) * ns2us;
                m_FrucChainAsyncGpuPartCUsAccum   += (double)safeDurSw(ts[4], ts[5]) * ns2us;
                m_FrucChainAsyncGpuTotalUsAccum   += (double)safeDurSw(ts[0], ts[5]) * ns2us;
                m_FrucChainAsyncGpuCount++;

                // §J.3.e.2.i.45 (v1.4.109) — SW path mirror handoff tracking + sync fallback.
                // §J.3.e.2.i.56 (v1.4.121) — REDESIGNED: 同 HW path, 用 chainBusy 取代
                // handoff. partA+cmpDur+partC pure GPU active, 跟 frame budget 比.
                // 共用 m_HandoffMsRing / counter / m_FrucChainAsyncTempDisabled /
                // m_LastDowngradeTime (SW/HW 互斥, 不會 race).
                const uint64_t partAUsRawSw  = safeDurSw(ts[0], ts[1]);
                const uint64_t cmpDurUsRawSw = safeDurSw(ts[2], ts[3]);
                const uint64_t partCUsRawSw  = safeDurSw(ts[4], ts[5]);
                const double thisFrameChainBusyMsSw =
                    ((double)partAUsRawSw + (double)cmpDurUsRawSw + (double)partCUsRawSw)
                    * ns2us / 1000.0;
                m_HandoffMsRing[m_HandoffMsRingIdx] = thisFrameChainBusyMsSw;
                m_HandoffMsRingIdx = (m_HandoffMsRingIdx + 1) % kChainRingSize;
                if (m_HandoffMsRingFilled < kChainRingSize) m_HandoffMsRingFilled++;
                if (m_HandoffMsRingFilled >= kChainRingSize) {
                    double sumHSw = 0.0;
                    for (int i = 0; i < kChainRingSize; ++i) sumHSw += m_HandoffMsRing[i];
                    const double chainBusyMeanMsSw = sumHSw / kChainRingSize;
                    // §R2-κ (v1.5.6) publish for ffmpeg.cpp PASSIVE controller.
                    g_VkFrucChainMs.store(chainBusyMeanMsSw, std::memory_order_relaxed);
                    const double frameBudgetMsSw = 1000.0 / (double)m_StreamFps.load(std::memory_order_relaxed);
                    const double chainBusyThreshMsSw = frameBudgetMsSw * 0.72;
                    if (chainBusyMeanMsSw > chainBusyThreshMsSw) {
                        if (++m_FramesAboveHandoffThresh >= 30) {
                            m_FrucChainAsyncTempDisabled.store(true, std::memory_order_relaxed);
                            m_LastDowngradeTime = std::chrono::steady_clock::now();
                            m_FramesAboveHandoffThresh = 0;
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC-AUTOTIER] frucChainAsync → SYNC "
                                "(chainBusy mean=%.2fms > %.2fms threshold (%.0f%% of "
                                "%.2fms %dfps budget) 連 30 幀, chain GPU 太重; "
                                "30s cool-down 過後試 re-enable; SW path)",
                                chainBusyMeanMsSw, chainBusyThreshMsSw,
                                100.0 * chainBusyThreshMsSw / frameBudgetMsSw,
                                frameBudgetMsSw, m_StreamFps.load(std::memory_order_relaxed));
                        }
                    } else {
                        m_FramesAboveHandoffThresh = 0;
                    }
                }
                if (m_FrucChainAsyncGpuCount >= 60) {
                    const double n = (double)m_FrucChainAsyncGpuCount;
                    const double avgA    = m_FrucChainAsyncGpuPartAUsAccum   / n;
                    const double avgCmp  = m_FrucChainAsyncGpuCmpDurUsAccum  / n;
                    const double avgWait = m_FrucChainAsyncGpuCmpWaitUsAccum / n;
                    const double avgC    = m_FrucChainAsyncGpuPartCUsAccum   / n;
                    const double avgTot  = m_FrucChainAsyncGpuTotalUsAccum   / n;
                    const double avgHandoff = avgWait - avgCmp;
                    // §J.3.e.2.i.56 (v1.4.121) — chainBusy = autotier metric.
                    const double avgChainBusy = avgA + avgCmp + avgC;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-FRUC-ASYNC-PROF-SW] partA=%.0fus cmpDur=%.0fus "
                        "cmpWait=%.0fus handoff=%.0fus partC=%.0fus chainBusy=%.0fus "
                        "total=%.0fus (n=%d, mean/60f, SW)",
                        avgA, avgCmp, avgWait, avgHandoff, avgC, avgChainBusy, avgTot,
                        m_FrucChainAsyncGpuCount);
                    m_FrucChainAsyncGpuPartAUsAccum   = 0.0;
                    m_FrucChainAsyncGpuCmpDurUsAccum  = 0.0;
                    m_FrucChainAsyncGpuCmpWaitUsAccum = 0.0;
                    m_FrucChainAsyncGpuPartCUsAccum   = 0.0;
                    m_FrucChainAsyncGpuTotalUsAccum   = 0.0;
                    m_FrucChainAsyncGpuCount          = 0;
                }
            }
        }
        m_FrucChainAsyncTimerSlot = (m_FrucChainAsyncTimerSlot + 1) % kFrucFramesInFlight;

        // ===== partA: NV12 image→buffer copy + ownership release =====
        if (m_RtPfn.BeginCommandBuffer(preCmd, &cbbi2C) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] partA BeginCommandBuffer failed — demote async");
            m_FrucChainAsyncAvailable = false;
            return;
        }

        // §J.3.e.2.i.35 — partA reset 6 queries + ts[0] start.
        if (m_FrucChainAsyncTimerPool && pfnCmdResetQueryPool_swt && pfnCmdWriteTimestamp_swt) {
            pfnCmdResetQueryPool_swt(preCmd, m_FrucChainAsyncTimerPool, fcaTimerBaseSw, 6);
            pfnCmdWriteTimestamp_swt(preCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBaseSw + 0);
        }

        // m_SwUploadImage SHADER_READ → TRANSFER_SRC + m_SwFrucNv12Buf
        // SHADER_READ → TRANSFER_WRITE (mirror single-cmd path 的 11266-11291).
        VkImageMemoryBarrier toSrcBarA = {};
        toSrcBarA.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrcBarA.srcAccessMask       = VK_ACCESS_SHADER_READ_BIT;
        toSrcBarA.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        toSrcBarA.oldLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toSrcBarA.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrcBarA.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrcBarA.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrcBarA.image               = m_SwUploadImage;
        toSrcBarA.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toSrcBarA.subresourceRange.levelCount = 1;
        toSrcBarA.subresourceRange.layerCount = 1;
        VkBufferMemoryBarrier preCopyBarA = {};
        preCopyBarA.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        preCopyBarA.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        preCopyBarA.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        preCopyBarA.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBarA.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBarA.buffer = m_SwFrucNv12Buf;
        preCopyBarA.offset = 0;
        preCopyBarA.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(preCmd,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &preCopyBarA, 1, &toSrcBarA);

        // image→buffer copy (兩 region: PLANE_0 + PLANE_1).
        VkBufferImageCopy regsA[2] = {};
        regsA[0].bufferOffset      = 0;
        regsA[0].bufferRowLength   = (uint32_t)W;
        regsA[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        regsA[0].imageSubresource.layerCount = 1;
        regsA[0].imageExtent       = { (uint32_t)W, (uint32_t)H, 1 };
        regsA[1].bufferOffset      = (VkDeviceSize)W * H;
        regsA[1].bufferRowLength   = (uint32_t)W / 2;
        regsA[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        regsA[1].imageSubresource.layerCount = 1;
        regsA[1].imageExtent       = { (uint32_t)W / 2, (uint32_t)H / 2, 1 };
        m_RtPfn.CmdCopyImageToBuffer(preCmd, m_SwUploadImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            m_SwFrucNv12Buf, 2, regsA);

        // m_SwUploadImage TRANSFER_SRC → SHADER_READ_ONLY (partC fragment shader 讀).
        VkImageMemoryBarrier toShaderBarA = toSrcBarA;
        toShaderBarA.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toShaderBarA.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toShaderBarA.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toShaderBarA.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        m_RtPfn.CmdPipelineBarrier(preCmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toShaderBarA);

        // overlay drain + upload (CPU + transfer cmd).
        drainOverlayStash();
        uploadPendingOverlay(preCmd);

        // Release m_SwFrucNv12Buf ownership graphics → compute (對應 cmpCmd
        // 內 acquireBufferOwnership at TRANSFER → COMPUTE 層級).
        releaseBufferOwnership(preCmd, m_SwFrucNv12Buf,
            m_QueueFamily, m_ComputeQueueFamily,
            VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        // §J.3.e.2.i.35 — partA ts[1] end.
        if (m_FrucChainAsyncTimerPool && pfnCmdWriteTimestamp_swt) {
            pfnCmdWriteTimestamp_swt(preCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBaseSw + 1);
        }

        if (m_RtPfn.EndCommandBuffer(preCmd) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] partA EndCommandBuffer failed — demote async");
            m_FrucChainAsyncAvailable = false;
            return;
        }

        // ===== cmpCmd: recordFrucChainOnCompute (begin + acquire + chain + release + end) =====
        // §J.3.e.2.i.35 — 傳 timer pool + base + 2 給 helper for cmpCmd
        // ts[2]/[3] (cross-QF compute).
        m_RtPfn.ResetCommandBuffer(cmpCmd, 0);
        if (!recordFrucChainOnCompute(cmpCmd, (uint32_t)W, (uint32_t)H, slot,
                                       m_FrucChainAsyncTimerPool,
                                       fcaTimerBaseSw + 2)) {
            // helper 已 demote m_FrucChainAsyncAvailable.
            return;
        }

        // ===== partC: acquire ownership + dual-present + real-frame =====
        if (m_RtPfn.BeginCommandBuffer(postCmd, &cbbi2C) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] partC BeginCommandBuffer failed — demote async");
            m_FrucChainAsyncAvailable = false;
            return;
        }

        // §J.3.e.2.i.35 — partC ts[4] start.
        if (m_FrucChainAsyncTimerPool && pfnCmdWriteTimestamp_swt) {
            pfnCmdWriteTimestamp_swt(postCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBaseSw + 4);
        }

        // §J.3.e.2.i.37 (v1.4.99) — refactored: 抽 3 個 partC helper.
        recordFrucPartC_AcquireOutputs(postCmd);

        // §VKFIX：SW async chain 每幀都寫 m_FrucCurrRgbBuf，補幀與真實幀共用一個決定。
        const bool fastCycleSwA = fastUpscaleUsable((int)m_SwImageWidth, (int)m_SwImageHeight);
        int pathInterpFastSwA = 0, pathInterpFragSwA = 0;
        // dual-present render pass (interp_1 on imgIdxA via m_InterpDescSet).
        if (dualPresentThisFrame) {
            if (recordFrucPartC_InterpRenderPass(postCmd, imgIdxA, m_InterpDescSet,
                                                  (int)m_SwImageWidth, (int)m_SwImageHeight,
                                                  fastCycleSwA)) pathInterpFastSwA++;
            else pathInterpFragSwA++;
        }
        // real-frame render pass.  SW path 永遠 useCrgbForReal=false (沒
        // §B-quality (d) 路徑)；compute 放大則照 fastCycleSwA。
        const bool pathRealFastSwA = recordFrucPartC_RealFrameRenderPass(postCmd, imgIdx,
                                              (int)m_SwImageWidth, (int)m_SwImageHeight,
                                              /*useCrgbForReal*/false, slot, fastCycleSwA);
        noteUpscalePaths(pathInterpFastSwA, pathInterpFragSwA, pathRealFastSwA);

        // §J.3.e.2.i.35 — partC ts[5] end.
        if (m_FrucChainAsyncTimerPool && pfnCmdWriteTimestamp_swt) {
            pfnCmdWriteTimestamp_swt(postCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      m_FrucChainAsyncTimerPool, fcaTimerBaseSw + 5);
        }

        if (m_RtPfn.EndCommandBuffer(postCmd) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] partC EndCommandBuffer failed — demote async");
            m_FrucChainAsyncAvailable = false;
            return;
        }

        m_SwImageLayoutInited = true;

        // ===== 三 submit + timeline sem chain =====
        const uint64_t computeV_pre  = m_AsyncComputeNext.fetch_add(2, std::memory_order_acq_rel);
        const uint64_t computeV_post = computeV_pre + 1;
        uint64_t timelineWaitValueA = m_LastDecodeValue.load(std::memory_order_acquire);
        uint64_t gfxSignalValC      = m_GfxTimelineNext.fetch_add(1, std::memory_order_acq_rel);

        // ---- partA submit (graphics queue, decode wait → compute@V_pre) ----
        {
            VkPipelineStageFlags waitMA[1] = { VK_PIPELINE_STAGE_TRANSFER_BIT };
            VkSemaphore          waitSA[1] = { m_TimelineSem };
            uint64_t             waitVA[1] = { timelineWaitValueA };
            VkSemaphore          sigSA[1]  = { m_ComputeTimelineSem };
            uint64_t             sigVA[1]  = { computeV_pre };
            VkTimelineSemaphoreSubmitInfo tssiA = {};
            tssiA.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            // §REVIEW-1215 R067：不成立——waitSemaphoreValueCount 比 waitSemaphoreCount 多 1 只發生在 timeline 等待值為 0 的時候，
            // 這時等待清單裡沒有 timeline semaphore（這裡是 0 個，軟體路徑 dual／single 剩下的都是 binary），
            // 規格只在清單含 timeline semaphore 時才要求兩個數量相等，驅動也只讀 waitSemaphoreCount 個。
            tssiA.waitSemaphoreValueCount   = 1;
            tssiA.pWaitSemaphoreValues      = waitVA;
            tssiA.signalSemaphoreValueCount = 1;
            tssiA.pSignalSemaphoreValues    = sigVA;
            VkSubmitInfo siA = {};
            siA.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            siA.pNext                = &tssiA;
            siA.waitSemaphoreCount   = (timelineWaitValueA > 0) ? 1 : 0;
            siA.pWaitSemaphores      = (timelineWaitValueA > 0) ? waitSA : nullptr;
            siA.pWaitDstStageMask    = (timelineWaitValueA > 0) ? waitMA : nullptr;
            siA.commandBufferCount   = 1;
            siA.pCommandBuffers      = &preCmd;
            siA.signalSemaphoreCount = 1;
            siA.pSignalSemaphores    = sigSA;
            VkResult vrA;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrA = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &siA, VK_NULL_HANDLE);
            }
            if (vrA != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] partA QueueSubmit failed (%d) — demote", (int)vrA);
                m_FrucChainAsyncAvailable = false;
                if (vrA == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
                return;
            }
        }

        // ---- cmpCmd submit (compute queue, V_pre → V_post) ----
        {
            VkPipelineStageFlags waitMC[1] = { VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT };
            VkSemaphore          waitSC[1] = { m_ComputeTimelineSem };
            uint64_t             waitVC[1] = { computeV_pre };
            VkSemaphore          sigSC[1]  = { m_ComputeTimelineSem };
            uint64_t             sigVC[1]  = { computeV_post };
            VkTimelineSemaphoreSubmitInfo tssiCmp = {};
            tssiCmp.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssiCmp.waitSemaphoreValueCount   = 1;
            tssiCmp.pWaitSemaphoreValues      = waitVC;
            tssiCmp.signalSemaphoreValueCount = 1;
            tssiCmp.pSignalSemaphoreValues    = sigVC;
            VkSubmitInfo siCmp = {};
            siCmp.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            siCmp.pNext                = &tssiCmp;
            siCmp.waitSemaphoreCount   = 1;
            siCmp.pWaitSemaphores      = waitSC;
            siCmp.pWaitDstStageMask    = waitMC;
            siCmp.commandBufferCount   = 1;
            siCmp.pCommandBuffers      = &cmpCmd;
            siCmp.signalSemaphoreCount = 1;
            siCmp.pSignalSemaphores    = sigSC;
            VkResult vrC;
            {
                std::lock_guard<std::mutex> lk(s_VkFrucComputeLock);
                vrC = m_RtPfn.QueueSubmit(m_ComputeQueue, 1, &siCmp, VK_NULL_HANDLE);
            }
            if (vrC != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] cmpCmd QueueSubmit failed (%d) — demote", (int)vrC);
                m_FrucChainAsyncAvailable = false;
                if (vrC == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
                return;
            }
        }

        // ---- partC submit (graphics queue, V_post + acquire → renderDone + gfx + fence) ----
        {
            VkPipelineStageFlags waitMP[3] = {
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            };
            VkSemaphore waitSP[3] = {
                m_ComputeTimelineSem,
                m_SlotAcquireSem[slot][0],
                m_SlotAcquireSem[slot][1],
            };
            uint64_t waitVP[3] = { computeV_post, 0, 0 };
            const uint32_t nWaitP = dualPresentThisFrame ? 3 : 2;

            VkSemaphore sigSPdual[3] = {
                m_SwapchainRenderDoneSem[imgIdxA],
                m_SwapchainRenderDoneSem[imgIdxB],
                m_GfxTimelineSem,
            };
            uint64_t sigVPdual[3] = { 0, 0, gfxSignalValC };
            VkSemaphore sigSPsingle[2] = {
                m_SwapchainRenderDoneSem[imgIdx],
                m_GfxTimelineSem,
            };
            uint64_t sigVPsingle[2] = { 0, gfxSignalValC };

            VkSemaphore* sigSP = dualPresentThisFrame ? sigSPdual : sigSPsingle;
            uint64_t*    sigVP = dualPresentThisFrame ? sigVPdual : sigVPsingle;
            const uint32_t nSigP = dualPresentThisFrame ? 3 : 2;

            VkTimelineSemaphoreSubmitInfo tssiP = {};
            tssiP.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tssiP.waitSemaphoreValueCount   = nWaitP;
            tssiP.pWaitSemaphoreValues      = waitVP;
            tssiP.signalSemaphoreValueCount = nSigP;
            tssiP.pSignalSemaphoreValues    = sigVP;
            VkSubmitInfo siP = {};
            siP.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            siP.pNext                = &tssiP;
            siP.waitSemaphoreCount   = nWaitP;
            siP.pWaitSemaphores      = waitSP;
            siP.pWaitDstStageMask    = waitMP;
            siP.commandBufferCount   = 1;
            siP.pCommandBuffers      = &postCmd;
            siP.signalSemaphoreCount = nSigP;
            siP.pSignalSemaphores    = sigSP;
            VkResult vrP;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
                vrP = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &siP, m_SlotInFlightFence[slot]);
            }
            if (vrP != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] partC QueueSubmit failed (%d) — demote", (int)vrP);
                m_FrucChainAsyncAvailable = false;
                if (vrP == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
                return;
            }
            m_LastGraphicsValue.store(gfxSignalValC, std::memory_order_release);
        }

        // First-frame log (mirror RIFE Phase 2B 9874+).
        static std::atomic<bool> s_frucChainAsyncLogged{false};
        bool expFC = false;
        if (s_frucChainAsyncLogged.compare_exchange_strong(expFC, true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-FRUC-ASYNC] §J.3.e.2.i.28 wiring active: 3-cmd-buf "
                "chain (gfx-pre → CMP(QF=%u) → gfx-post), timeline V_pre=%llu "
                "V_post=%llu — async-compute parallel with graphics (v1.4.90)",
                (unsigned)m_ComputeQueueFamily,
                (unsigned long long)computeV_pre,
                (unsigned long long)computeV_post);
        }

        // §J.3.e.2.i.35 (v1.4.97) — partC submit succeeded → mark SW timer
        // slot armed so next pass through SAME slot reads its 6 timestamps.
        if (m_FrucChainAsyncTimerPool) {
            m_FrucChainAsyncTimerArmed[fcaTimerSlotSw] = true;
        }

        // ===== Present (mirror 11623-11716) =====
        if (dualPresentThisFrame) {
            VkPresentInfoKHR piA = {};
            piA.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            piA.waitSemaphoreCount = 1;
            piA.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxA];
            piA.swapchainCount     = 1;
            piA.pSwapchains        = &m_Swapchain;
            piA.pImageIndices      = &imgIdxA;
            VkResult vrPA;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrPA = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
            }
            (void)vrPA;
            VkPresentInfoKHR piB = {};
            piB.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            piB.waitSemaphoreCount = 1;
            piB.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxB];
            piB.swapchainCount     = 1;
            piB.pSwapchains        = &m_Swapchain;
            piB.pImageIndices      = &imgIdxB;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                VkResult vrPB = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
                if (vrPB != VK_SUCCESS && vrPB != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-FRUC-ASYNC] dual: present(real) returned %d", (int)vrPB);
                }
                notePresentResult("SW async present", vrPB);
            }
        } else {
            VkPresentInfoKHR pi = {};
            pi.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdx];
            pi.swapchainCount     = 1;
            pi.pSwapchains        = &m_Swapchain;
            pi.pImageIndices      = &imgIdx;
            VkResult vrP;
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vrP = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &pi);
            }
            if (vrP != VK_SUCCESS && vrP != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-FRUC-ASYNC] single: present returned %d", (int)vrP);
            }
            notePresentResult("SW async single present", vrP);
        }

        return;  // 跳過下方 single-cmd path.
    }

    // ---- 4. Record cmd buffer ----
    VkCommandBuffer cmd = m_SlotCmdBuf[slot];
    m_RtPfn.ResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo cbbi = {};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    m_RtPfn.BeginCommandBuffer(cmd, &cbbi);

    // §J.3.e.2.i.8 Phase 1.4 — when native decode produced a fresh slot,
    // the decode-queue cmd buffer (in submitDecodeFrame) already copied DPB→
    // m_SwUploadImage and left it in SHADER_READ_ONLY layout.  Skip the
    // staging upload + layout transitions entirely; just sample.
    int nativeSlot = m_NewestDecodedSlot.load(std::memory_order_acquire);
    // Reuse useNativeDecodeEarly's semantics — keeps the early-return path
    // (synth frame dropped if !ready) consistent with the late barrier gating.
    bool useNativeDecode = useNativeDecodeEarly;
    {
        static std::atomic<uint64_t> s_renderCount{0};
        uint64_t r = s_renderCount.fetch_add(1) + 1;
        if (r == 1 || (r % 120) == 0) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] §J.3.e.2.i.8 renderFrameSw#%llu — nativeSlot=%d "
                        "useNative=%d", (unsigned long long)r, nativeSlot, (int)useNativeDecode);
        }
    }

    if (!useNativeDecode) {
        // 4a. Barrier upload image → TRANSFER_DST_OPTIMAL (oldLayout depends
        // on whether this is the first frame).
        VkImageLayout oldImgLayout = m_SwImageLayoutInited
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageMemoryBarrier toDstBar = {};
        toDstBar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toDstBar.srcAccessMask       = m_SwImageLayoutInited ? VK_ACCESS_SHADER_READ_BIT : (VkAccessFlags)0;
        toDstBar.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDstBar.oldLayout           = oldImgLayout;
        toDstBar.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDstBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDstBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDstBar.image               = m_SwUploadImage;
        toDstBar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toDstBar.subresourceRange.levelCount = 1;
        toDstBar.subresourceRange.layerCount = 1;
        m_RtPfn.CmdPipelineBarrier(cmd,
            m_SwImageLayoutInited ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                  : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toDstBar);

        // 4b. Staging buffer → image, two regions per plane.
        // bufferOffset starts at this slot's region within the unified staging
        // buffer (0 when m_FrucMode is on — see memcpy comment above).
        VkBufferImageCopy regions[2] = {};
        regions[0].bufferOffset      = stagingSlotOffset + 0;
        regions[0].bufferRowLength   = (uint32_t)W;
        regions[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        regions[0].imageSubresource.layerCount = 1;
        regions[0].imageExtent       = { (uint32_t)W, (uint32_t)H, 1 };
        regions[1].bufferOffset      = stagingSlotOffset + (VkDeviceSize)W * H;
        regions[1].bufferRowLength   = (uint32_t)W / 2;
        regions[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        regions[1].imageSubresource.layerCount = 1;
        regions[1].imageExtent       = { (uint32_t)W / 2, (uint32_t)H / 2, 1 };
        m_RtPfn.CmdCopyBufferToImage(cmd, m_SwStagingBuffer, m_SwUploadImage,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      2, regions);

        // 4c. Barrier upload image → SHADER_READ_ONLY_OPTIMAL.
        VkImageMemoryBarrier toShaderBar = toDstBar;
        toShaderBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toShaderBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toShaderBar.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toShaderBar.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toShaderBar);
    }
    // §J.3.e.2.i.8 Phase 1.4 — when useNativeDecode, decode-queue cmd buffer
    // already wrote into m_SwUploadImage and left it in SHADER_READ_ONLY,
    // so this whole 4a-4c upload block is skipped.

    // §J.3.e.2.i.8 Phase 2.5 — when native decode is active AND FRUC is on,
    // mirror m_SwUploadImage → m_SwFrucNv12Buf (gpu-only) so FRUC's NV12→RGB
    // compute reads exactly the same content the real-frame fragment shader
    // samples.  Without this, FRUC reads m_SwStagingBuffer (FFmpeg's parallel
    // SW decode output) and the real frame samples m_SwUploadImage (native
    // decode output) → source asymmetry → 3-4 Hz blur/sharp flicker.
    //
    // Layout flow:
    //   m_SwUploadImage: SHADER_READ_ONLY (decode QF wrote, our timeline-sem
    //   wait at TRANSFER stage gates this transition) → TRANSFER_SRC →
    //   copy → SHADER_READ_ONLY (so the later fragment-shader passes still
    //   see it sampled).
    //   m_SwFrucNv12Buf: TRANSFER_WRITE → SHADER_READ (compute), barrier
    //   inserted before runFrucComputeChain dispatches Stage 0.
    //
    // Skip on the very first frame (m_SwImageLayoutInited=false) — there's
    // nothing valid to copy from yet, FRUC just sees stale prevRGB once.
    if (useNativeDecode && m_FrucMode && m_FrucReady && !frucPausedThisFrame && m_SwImageLayoutInited) {
        // §J.3.e.2.i.8 Phase 2.5 v2 (2026-05-05) — pre-copy barrier on
        // m_SwFrucNv12Buf to drain prior frame's compute SHADER_READ before
        // this frame's TRANSFER_WRITE.  Closes the residual cross-frame WAW
        // race v1.3.275~277 acknowledged: with kFrucFramesInFlight=2 and a
        // single shared NV12 mirror buffer, slot 0's compute may still be
        // reading the buffer when slot 1's vkCmdCopyImageToBuffer
        // overwrites it.  v1.3.276 measured "occasional blur" from this
        // race over 2940+ frames; v1.3.276→277 tried per-slot buffer →
        // reliable VK_ERROR_DEVICE_LOST after ~1380 frames on NV 596.84
        // (driver-side descriptor set / buffer state-tracking issue).
        // Single-buffer + barrier sidesteps the NV bug entirely while
        // serialising the WAW at the command stream level — pipeline
        // barriers respect submission order across cmd buffers on the
        // same queue.  Folded into the same vkCmdPipelineBarrier call as
        // the m_SwUploadImage SHADER_READ → TRANSFER_SRC layout transition
        // so we don't pay an extra barrier dispatch.
        VkImageMemoryBarrier toSrcBar = {};
        toSrcBar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrcBar.srcAccessMask       = VK_ACCESS_SHADER_READ_BIT;
        toSrcBar.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        toSrcBar.oldLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toSrcBar.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrcBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrcBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrcBar.image               = m_SwUploadImage;
        toSrcBar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toSrcBar.subresourceRange.levelCount = 1;
        toSrcBar.subresourceRange.layerCount = 1;
        VkBufferMemoryBarrier preCopyBar = {};
        preCopyBar.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        preCopyBar.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        preCopyBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        preCopyBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preCopyBar.buffer = m_SwFrucNv12Buf;
        preCopyBar.offset = 0;
        preCopyBar.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &preCopyBar, 1, &toSrcBar);

        // Image → buffer copy.  Two regions for NV12 multi-plane image:
        //   region 0: PLANE_0 (Y) → buffer offset 0,        size W×H
        //   region 1: PLANE_1 (UV) → buffer offset W×H,     size (W/2)×(H/2)×2
        // Layout in m_SwFrucNv12Buf matches m_SwStagingBuffer (Y at 0,
        // UV-interleaved at W×H), so the existing NV12→RGB shader reads either
        // buffer identically.
        VkBufferImageCopy regs[2] = {};
        const int W = m_SwImageWidth;
        const int H = m_SwImageHeight;
        regs[0].bufferOffset      = 0;
        regs[0].bufferRowLength   = (uint32_t)W;
        regs[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        regs[0].imageSubresource.layerCount = 1;
        regs[0].imageExtent       = { (uint32_t)W, (uint32_t)H, 1 };
        regs[1].bufferOffset      = (VkDeviceSize)W * H;
        regs[1].bufferRowLength   = (uint32_t)W / 2;
        regs[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        regs[1].imageSubresource.layerCount = 1;
        regs[1].imageExtent       = { (uint32_t)W / 2, (uint32_t)H / 2, 1 };
        m_RtPfn.CmdCopyImageToBuffer(cmd, m_SwUploadImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            m_SwFrucNv12Buf, 2, regs);

        // m_SwUploadImage TRANSFER_SRC → SHADER_READ_ONLY (so later fragment
        // shader passes can sample it for the real-frame render pass).
        VkImageMemoryBarrier toShaderBar = toSrcBar;
        toShaderBar.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toShaderBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toShaderBar.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toShaderBar.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toShaderBar);

        // m_SwFrucNv12Buf TRANSFER_WRITE → COMPUTE_SHADER_READ.
        VkBufferMemoryBarrier bufBar = {};
        bufBar.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bufBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bufBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bufBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bufBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bufBar.buffer = m_SwFrucNv12Buf;
        bufBar.offset = 0;
        bufBar.size   = VK_WHOLE_SIZE;
        m_RtPfn.CmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 1, &bufBar, 0, nullptr);
    }

    // §J.3.e.2.i overlay：drain stash → memcpy 到 staging（可能 alloc 新
    // image 若尺寸變了），然後 uploadPendingOverlay 在 cmd buffer 內把
    // staging copy 進 image + barrier 到 SHADER_READ_ONLY_OPTIMAL.  必須
    // 在 BeginRenderPass 之前做（cmdCopyBufferToImage 不能在 render pass
    // 裡）.
    drainOverlayStash();
    uploadPendingOverlay(cmd);

    // §J.3.e.2.i.4 — FRUC compute chain (ME → median → warp).  Records
    // dispatches into the same cmd buffer as our graphics rendering; the
    // GPU executes them in order.  Outputs to m_FrucInterpRgbBuf which is
    // not yet displayed (i.4.2 will add dual-present); for now we just
    // verify the chain runs without crash.
    if (m_SrvAssistActive) {
        prepareSrvAssistField(frame, (uint32_t)m_SwImageWidth, (uint32_t)m_SwImageHeight, slot,
                              m_FrucMode && m_FrucReady && !frucPausedThisFrame);
    }

    bool frucCurrRgbFresh = false;  // §VKFIX：這個 cmd 有沒有寫好 m_FrucCurrRgbBuf
    if (m_FrucMode && m_FrucReady && !frucPausedThisFrame) {
        // §J.3.e.2.i.8 Phase 2.5 — useNativeDecode gates FRUC's NV12 source.
        frucCurrRgbFresh = runFrucComputeChain(cmd, (uint32_t)m_SwImageWidth, (uint32_t)m_SwImageHeight,
                                               useNativeDecode, slot);
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] frame#%llu FRUC compute chain dispatched (%ux%u "
                        "block=8 mv=%ux%u)",
                        (unsigned long long)fnum,
                        (unsigned)m_SwImageWidth, (unsigned)m_SwImageHeight,
                        (unsigned)m_FrucMvWidth, (unsigned)m_FrucMvHeight);
        }
    }

    VkClearValue clearVal = {};
    clearVal.color.float32[3] = 1.0f;

    // §VKFIX（2026-12-03）：審查問題 1——這條（主機協力補幀固定走的 SW single-cmd）
    // 之前補幀幀走 compute 真 Catmull-Rom＋CAS，真實幀卻固定走 vkfruc.frag，[補幀, 真實]
    // 一銳一軟交替。改成週期開頭決定一次：
    //   - compute chain 這幀寫好了 m_FrucCurrRgbBuf → 兩張都走 compute；
    //   - 補幀暫停（chain 沒跑、單張 present）→ 自己補做 NV12→RGB（Stage 0）再走
    //     compute，開關補幀時清晰度不變；native decode（env 才開）時沒有 NV12 鏡像，
    //     退回 fragment；
    //   - compute 不可用、縮放比超限、檔位 <=0 → 兩張都走 fragment。
    const int swSrcW = (int)m_SwImageWidth;
    const int swSrcH = (int)m_SwImageHeight;
    bool fastCycleSw = fastUpscaleUsable(swSrcW, swSrcH);
    bool swNeedStage0Only = false;
    if (fastCycleSw && !frucCurrRgbFresh) {
        swNeedStage0Only = !dualPresentThisFrame && !useNativeDecode
                        && m_FrucMode && m_FrucReady
                        && m_FrucNv12RgbPipeline != VK_NULL_HANDLE
                        && m_FrucNv12RgbDescSet != VK_NULL_HANDLE;
        fastCycleSw = swNeedStage0Only;
    }
    int pathInterpFastSw = 0, pathInterpFragSw = 0;

    // §J.3.e.2.i.4.2 dual-present: first render pass writes interp via
    // m_InterpPipeline (samples bufInterpRGB) into framebuffer[imgIdxA].
    if (dualPresentThisFrame) {
        // Need pfnCmdPushConstants for interp shader; load via m_RtPfn isn't
        // there for push-const, so resolve here.
        auto getDevPa2 = (PFN_vkGetDeviceProcAddr)m_pfnGetInstanceProcAddr(
            m_Instance, "vkGetDeviceProcAddr");
        auto pfnCmdPushConst = (PFN_vkCmdPushConstants)getDevPa2(m_Device, "vkCmdPushConstants");

        VkRenderPassBeginInfo rpbiA = {};
        rpbiA.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbiA.renderPass           = m_RenderPass;
        rpbiA.framebuffer          = m_Framebuffers[imgIdxA];
        rpbiA.renderArea.extent    = m_SwapchainExtent;
        rpbiA.clearValueCount      = 1;
        rpbiA.pClearValues         = &clearVal;
        // §VKFIX：SW single-cmd 之前完全沒寫放大 timestamp，選檔器永遠停在試探、
        // 量不到成本。dual 時一個來源幀有兩次放大，兩張都量（同 partC 的做法），
        // 加總才是預算（來源幀間隔的 6%）真正要比的成本。
        writeUpscaleTimestamp(cmd, true);
        const bool fastInterp = fastCycleSw && dispatchFastUpscale(cmd, 0, swSrcW, swSrcH);
        if (fastInterp) pathInterpFastSw++; else pathInterpFragSw++;
        m_RtPfn.CmdBeginRenderPass(cmd, &rpbiA, VK_SUBPASS_CONTENTS_INLINE);
        if (fastInterp) {
            drawFastUpscaleBlit(cmd);
        } else {
            m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_InterpPipeline);
            m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          m_InterpPipelineLayout, 0,
                                          1, &m_InterpDescSet, 0, nullptr);
            struct { int srcW, srcH, upscaleMode, _pad; } pcInterp = {
                (int)m_SwImageWidth, (int)m_SwImageHeight, m_UpscaleMode, 0
            };
            if (pfnCmdPushConst) {
                pfnCmdPushConst(cmd, m_InterpPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                                0, sizeof(pcInterp), &pcInterp);
            }
            m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
        }
        writeUpscaleTimestamp(cmd, false);  // 只量放大，不含 overlay
        // overlay 疊在 interp pass 上（dual mode 下兩 pass 都疊，跟 D3D11VA
        // dual-FRUC 一樣 d3d11va.cpp:1107、1139）。
        drawOverlayInRenderPass(cmd);
        m_RtPfn.CmdEndRenderPass(cmd);
    }

    // Real-frame render pass (always runs) — samples m_SwUploadImage NV12
    // via ycbcr conversion sampler.  In dual mode goes to imgIdxB; in
    // single mode goes to imgIdx (== imgIdxB).
    VkRenderPassBeginInfo rpbi = {};
    rpbi.sType                = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass           = m_RenderPass;
    rpbi.framebuffer          = m_Framebuffers[imgIdx];
    rpbi.renderArea.extent    = m_SwapchainExtent;
    rpbi.clearValueCount      = 1;
    rpbi.pClearValues         = &clearVal;
    // §REVIEW-1203（VKFIX 驗證）：暫停補幀時補做的 Stage 0（NV12→RGB）不算進放大成本——
    // 補幀開著時 Stage 0 屬於 compute chain、不在量測範圍內，算進來會讓暫停時被誤降到雙線性，
    // 恢復後又要等很久才往上試。Stage 0 先錄，timestamp 只包放大本身。
    bool srcReadySw = true;
    if (fastCycleSw && swNeedStage0Only) {
        srcReadySw = recordNv12ToCurrRgbOnly(cmd, (uint32_t)swSrcW, (uint32_t)swSrcH);
    }
    writeUpscaleTimestamp(cmd, true);
    bool fastRealSw = false;
    if (fastCycleSw) {
        fastRealSw = srcReadySw && dispatchFastUpscale(cmd, 2, swSrcW, swSrcH);
    }
    m_RtPfn.CmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    if (fastRealSw) {
        drawFastUpscaleBlit(cmd);
    } else {
        m_RtPfn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_GraphicsPipeline);
        m_RtPfn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      m_GraphicsPipelineLayout, 0,
                                      1, &m_SlotDescSet[slot], 0, nullptr);
        if (m_FrameFns.CmdPushConstants) {
            struct { int srcW, srcH, upscaleMode, _pad; } pcReal = {
                (int)m_SwImageWidth, (int)m_SwImageHeight, m_UpscaleMode, 0
            };
            m_FrameFns.CmdPushConstants(cmd, m_GraphicsPipelineLayout,
                                        VK_SHADER_STAGE_FRAGMENT_BIT,
                                        0, sizeof(pcReal), &pcReal);
        }
        m_RtPfn.CmdDraw(cmd, 3, 1, 0, 0);
    }
    writeUpscaleTimestamp(cmd, false);  // 只量放大，不含 overlay
    noteUpscalePaths(pathInterpFastSw, pathInterpFragSw, fastRealSw);
    drawOverlayInRenderPass(cmd);  // overlay 疊在 real frame pass 上.
    m_RtPfn.CmdEndRenderPass(cmd);
    m_RtPfn.EndCommandBuffer(cmd);
    // §REVIEW-1215 R067：不修——這個旗標（與 async 分支那一處）在 submit 成功前就設了；第一幀 submit 失敗時下一幀的 barrier
    // 會用錯 oldLayout。只有「第一幀 submit 就失敗」才會發生，而 submit 失敗後這條路徑本來就走不下去（device lost）。
    // 移到 submit 之後要改每幀路徑上的順序，換不到實際好處。
    m_SwImageLayoutInited = true;  // image is now in SHADER_READ_ONLY for next frame's barrier

    // ---- 5. Submit + present ----
    // §J.3.e.2.i.8 Phase 1.5b — when sampling native-decoded m_SwUploadImage,
    // wait on decode's timeline value before fragment-shader sample.  Skip
    // the timeline wait if no decode has signaled yet (timelineWaitValue == 0).
    //
    // §J.3.e.2.i.8 Phase 2.5 — wait stage moved to TRANSFER_BIT when both
    // native decode + FRUC are active, because we now also do an image→buffer
    // copy (m_SwUploadImage → m_SwFrucNv12Buf) at TRANSFER stage before the
    // FRUC compute reads m_SwFrucNv12Buf.  TRANSFER fires earlier in the cmd
    // buf than fragment-shader sampling, so a wait at TRANSFER blocks the
    // copy until decode has finished writing the image — and the in-cmd-buf
    // image layout barriers chain that dependency forward to the later
    // fragment-shader sample, so the real-frame render still sees up-to-date
    // pixels.  Without FRUC, no transfer needs to wait → keep FRAGMENT_SHADER.
    uint64_t timelineWaitValue = useNativeDecode ? m_LastDecodeValue.load(std::memory_order_acquire) : 0;
    const VkPipelineStageFlags timelineWaitStage =
        (useNativeDecode && m_FrucMode && m_FrucReady && !frucPausedThisFrame)
            ? VK_PIPELINE_STAGE_TRANSFER_BIT
            : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    VkResult vr;
    // §J.3.e.2.i.8 Phase 1.5c — always allocate gfx timeline signal value (so
    // decode side can always vkWaitSemaphores on the latest published value).
    uint64_t gfxSignalVal = m_GfxTimelineNext.fetch_add(1, std::memory_order_acq_rel);
    if (dualPresentThisFrame) {
        // Dual: wait both acquire sems (pass 0 = interp, pass 1 = real),
        // signal both per-IMAGE renderDone sems + m_GfxTimelineSem (gfx→decode sync).
        // §J.3.e.2.i.8 Phase 1.5c-final — renderDone sems indexed by swapchain
        // image idx (not slot), so reuse is gated by Vulkan's swapchain image
        // re-acquire rule (image idx X re-acquired only after present consumed
        // its sem) → no VUID-vkQueueSubmit-pSignalSemaphores-00067 race.
        VkSemaphore waitSems[3]   = { m_SlotAcquireSem[slot][0], m_SlotAcquireSem[slot][1], m_TimelineSem };
        VkSemaphore signalSems[3] = { m_SwapchainRenderDoneSem[imgIdxA], m_SwapchainRenderDoneSem[imgIdxB], m_GfxTimelineSem };
        VkPipelineStageFlags waitMasks[3] = {
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            timelineWaitStage,
        };
        // Timeline values: 0 ignored for binary sems; real value for timeline.
        uint64_t waitVals[3]   = { 0, 0, timelineWaitValue };
        uint64_t signalVals[3] = { 0, 0, gfxSignalVal };
        // §FRUC-VALIDATE：SW dump 模式（無 native decode）下 createDecodeCommandResources
        // 未執行 → m_GfxTimelineSem = VK_NULL_HANDLE。不可把 null sem 放進 signal 清單
        // （NV driver 在 vkQueueSubmit 解 null timeline sem 時會 null-deref crash，
        // 見 §FRUC-VALIDATE frame#0 crash）。正常串流 / native decode 下 sem 非 null，
        // 行為不變（count=3）；SW dump 模式無 decode thread 等此 timeline，少 signal 無害。
        const uint32_t dualSigCount = (m_GfxTimelineSem != VK_NULL_HANDLE) ? 3u : 2u;
        VkTimelineSemaphoreSubmitInfo tssi = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
        tssi.waitSemaphoreValueCount   = 3;
        tssi.pWaitSemaphoreValues      = waitVals;
        tssi.signalSemaphoreValueCount = dualSigCount;
        tssi.pSignalSemaphoreValues    = signalVals;
        VkSubmitInfo si = {};
        si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext                = &tssi;  // always attach now (gfx sem always signals)
        si.waitSemaphoreCount   = (timelineWaitValue > 0) ? 3 : 2;
        si.pWaitSemaphores      = waitSems;
        si.pWaitDstStageMask    = waitMasks;
        si.commandBufferCount   = 1;
        si.pCommandBuffers      = &cmd;
        si.signalSemaphoreCount = dualSigCount;
        si.pSignalSemaphores    = signalSems;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
            vr = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
        }
        if (vr != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-SW] dual: vkQueueSubmit failed (%d) — disabling native path", (int)vr);
            if (vr == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
            return;
        }
        // §J.3.e.2.i.8 Phase 1.5c — publish gfx timeline value so decode-thread
        // submitDecodeFrame can vkWaitSemaphores on it before recording its next
        // m_SwUploadImage write.  Replaces racey m_LastGraphicsFence pattern.
        m_LastGraphicsValue.store(gfxSignalVal, std::memory_order_release);

        // §J.3.e.2.i.8 Phase 1.5c-final — present per-image renderDone sems.
        VkPresentInfoKHR piA = {};
        piA.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        piA.waitSemaphoreCount = 1;
        piA.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxA];
        piA.swapchainCount     = 1;
        piA.pSwapchains        = &m_Swapchain;
        piA.pImageIndices      = &imgIdxA;
        VkPresentInfoKHR piB = {};
        piB.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        piB.waitSemaphoreCount = 1;
        piB.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdxB];
        piB.swapchainCount     = 1;
        piB.pSwapchains        = &m_Swapchain;
        piB.pImageIndices      = &imgIdxB;
        const bool swExtrapOrder = (m_SrvAssistActive && m_SrvExtrap);
        if (swExtrapOrder) {
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
            }
            if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-SW] extrap: present(real) returned %d", (int)vr);
            }
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                VkResult vrA2 = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
                if (vrA2 != VK_SUCCESS && vrA2 != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC-SW] extrap: present(extrap) returned %d", (int)vrA2);
                }
                notePresentResult("SW extrap present", vrA2);
            }
        } else {
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piA);
            }
            {
                std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
                VkResult vrB = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &piB);
                if (vrB != VK_SUCCESS && vrB != VK_SUBOPTIMAL_KHR) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VKFRUC-SW] dual: present(real) returned %d", (int)vrB);
                }
                notePresentResult("SW dual present", vrB);
            }
        }
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] frame#%llu DUAL OK — interp imgA=%u + real imgB=%u "
                        "presented", (unsigned long long)fnum, imgIdxA, imgIdxB);
        }
    } else {
        // Single-present (legacy SW path, m_DualMode off)
        // §J.3.e.2.i.8 Phase 1.5c-final — renderDone sem per-image (imgIdx).
        VkSemaphore singleWaitSems[2] = { m_SlotAcquireSem[slot][0], m_TimelineSem };
        VkSemaphore singleSignalSems[2] = { m_SwapchainRenderDoneSem[imgIdx], m_GfxTimelineSem };
        VkPipelineStageFlags singleWaitMasks[2] = {
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            timelineWaitStage,  // §J.3.e.2.i.8 Phase 2.5 — see comment above.
        };
        uint64_t singleWaitVals[2]   = { 0, timelineWaitValue };
        uint64_t singleSignalVals[2] = { 0, gfxSignalVal };
        // §FRUC-VALIDATE：同 dual-present，SW dump 模式 m_GfxTimelineSem 為 null 時不 signal。
        const uint32_t singleSigCount = (m_GfxTimelineSem != VK_NULL_HANDLE) ? 2u : 1u;
        VkTimelineSemaphoreSubmitInfo singleTssi = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
        singleTssi.waitSemaphoreValueCount   = 2;
        singleTssi.pWaitSemaphoreValues      = singleWaitVals;
        singleTssi.signalSemaphoreValueCount = singleSigCount;
        singleTssi.pSignalSemaphoreValues    = singleSignalVals;
        VkSubmitInfo si = {};
        si.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext                = &singleTssi;  // always attach (gfx sem always signals)
        si.waitSemaphoreCount   = (timelineWaitValue > 0) ? 2 : 1;
        si.pWaitSemaphores      = singleWaitSems;
        si.pWaitDstStageMask    = singleWaitMasks;
        si.commandBufferCount   = 1;
        si.pCommandBuffers      = &cmd;
        si.signalSemaphoreCount = singleSigCount;
        si.pSignalSemaphores    = singleSignalSems;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            m_RtPfn.ResetFences(m_Device, 1, &m_SlotInFlightFence[slot]);  // §REVIEW-1104：見函式開頭的說明
            vr = m_RtPfn.QueueSubmit(m_GraphicsQueue, 1, &si, m_SlotInFlightFence[slot]);
        }
        _profT3 = std::chrono::steady_clock::now();
        if (vr != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-VKFRUC-SW] vkQueueSubmit failed (%d) — disabling native path", (int)vr);
            if (vr == VK_ERROR_DEVICE_LOST) m_DeviceLost.store(true, std::memory_order_release);
            return;
        }
        // §J.3.e.2.i.8 Phase 1.5c — see dual-mode comment above.
        m_LastGraphicsValue.store(gfxSignalVal, std::memory_order_release);

        // §J.3.e.2.i.8 Phase 1.5c-final — present per-image renderDone sem.
        VkPresentInfoKHR pi = {};
        pi.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores    = &m_SwapchainRenderDoneSem[imgIdx];
        pi.swapchainCount     = 1;
        pi.pSwapchains        = &m_Swapchain;
        pi.pImageIndices      = &imgIdx;
        {
            std::lock_guard<std::recursive_mutex> lk(s_VkFrucQueueLock);
            vr = m_RtPfn.QueuePresentKHR(m_GraphicsQueue, &pi);
        }
        _profT4 = std::chrono::steady_clock::now();
        if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] vkQueuePresentKHR returned %d", (int)vr);
        }
        notePresentResult("SW single present", vr);
        if (firstFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] frame#%llu OK — upload+render+present complete",
                        (unsigned long long)fnum);
        }
    }

    // §J.3.e.2.i.6 — periodic [VIPLE-VKFRUC-Stats] benchmark logging.
    // Mirrors D3D11+GenericFRUC's [VIPLE-PRESENT-Stats] format so we can
    // compare apples-to-apples.  Tracks frame-to-frame intervals (= present
    // pacing).  In dual mode, reports both real and "effective" (real +
    // interp counted as separate display events).  Emit every ~5 sec.
    {
        using namespace std::chrono;
        static thread_local steady_clock::time_point s_LastPresent{};
        static thread_local steady_clock::time_point s_StatsBucketStart{};
        static thread_local std::vector<double> s_FrameMsRing;  // intervals in current 5s bucket
        // §J.3.e.2.i.6 SW-PROF — per-phase microsecond samples in current bucket
        static thread_local std::vector<double> s_ProfMemUs;
        static thread_local std::vector<double> s_ProfMemY_Us;
        static thread_local std::vector<double> s_ProfMemUV_Us;
        static thread_local std::vector<double> s_ProfWaitUs;
        static thread_local std::vector<double> s_ProfSubmitUs;
        static thread_local std::vector<double> s_ProfPresentUs;
        static thread_local std::vector<double> s_ProfTotalUs;
        // record this frame's phase deltas.  With the async-pipelining reorder
        // the timestamp sequence is T0 → T2 (after WaitForFences) → T1aY
        // (after Y-plane memcpy) → T1 (after UV-plane memcpy) → T3 (after
        // QueueSubmit) → T4 (after QueuePresent).
        if (_profT4 > _profT0) {
            s_ProfWaitUs.push_back(duration_cast<duration<double, std::micro>>(_profT2 - _profT0).count());
            s_ProfMemUs.push_back(duration_cast<duration<double, std::micro>>(_profT1 - _profT2).count());
            s_ProfMemY_Us.push_back(yMemUs);
            s_ProfMemUV_Us.push_back(uvMemUs);
            s_ProfSubmitUs.push_back(duration_cast<duration<double, std::micro>>(_profT3 - _profT1).count());
            s_ProfPresentUs.push_back(duration_cast<duration<double, std::micro>>(_profT4 - _profT3).count());
            s_ProfTotalUs.push_back(duration_cast<duration<double, std::micro>>(_profT4 - _profT0).count());
        }
        static thread_local uint64_t s_CumulReal   = 0;
        static thread_local uint64_t s_CumulInterp = 0;

        auto now = steady_clock::now();
        if (s_LastPresent.time_since_epoch().count() != 0) {
            double dtMs = duration_cast<duration<double, std::milli>>(now - s_LastPresent).count();
            s_FrameMsRing.push_back(dtMs);
        } else {
            s_StatsBucketStart = now;
        }
        s_LastPresent = now;
        s_CumulReal++;
        if (dualPresentThisFrame) s_CumulInterp++;

        // Emit every ~5 seconds of wall time in the current bucket.
        double bucketSec = duration_cast<duration<double>>(now - s_StatsBucketStart).count();
        if (bucketSec >= 5.0 && !s_FrameMsRing.empty()) {
            // Compute percentiles by sorted copy (small N=~150 at 30fps).
            std::vector<double> sorted = s_FrameMsRing;
            std::sort(sorted.begin(), sorted.end());
            auto pct = [&](double q) -> double {
                size_t idx = (size_t)((sorted.size() - 1) * q + 0.5);
                if (idx >= sorted.size()) idx = sorted.size() - 1;
                return sorted[idx];
            };
            double sum = 0;
            for (double v : sorted) sum += v;
            double mean = sum / sorted.size();
            double fps = sorted.size() / bucketSec;

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-Stats] %s n=%zu fps=%.2f ft_mean=%.2fms "
                        "p50=%.2f p95=%.2f p99=%.2f p99.9=%.2f (window %.1fs)",
                        m_DualMode ? "dual-present" : "single-present",
                        sorted.size(), fps, mean,
                        pct(0.50), pct(0.95), pct(0.99), pct(0.999),
                        bucketSec);
            // §J.3.e.2.i.6 / §J.3.g v2 — GPU compute chain timing per stage,
            // averaged over the window.  Stage attribution is what told us
            // §J.3.g v1's ME-resolution-downsample experiment couldn't help
            // (real bottleneck wasn't ME).  Now we report all 5 stages so
            // the next optimisation lands on the actual hot one.
            int gpuN = m_FrucGpuUsCount;
            double gpuTotalMeanUs = (gpuN > 0) ? (m_FrucGpuUsAccum / gpuN) : 0.0;
            double sNv12 = (gpuN > 0) ? (m_FrucGpuStageUsAccum[0] / gpuN) : 0.0;
            double sMe   = (gpuN > 0) ? (m_FrucGpuStageUsAccum[1] / gpuN) : 0.0;
            double sMed  = (gpuN > 0) ? (m_FrucGpuStageUsAccum[2] / gpuN) : 0.0;
            double sWarp = (gpuN > 0) ? (m_FrucGpuStageUsAccum[3] / gpuN) : 0.0;
            double sCopy = (gpuN > 0) ? (m_FrucGpuStageUsAccum[4] / gpuN) : 0.0;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-Stats] cumul real=%llu interp=%llu "
                        "compute_gpu_total=%.3fms (n=%d) "
                        "(swMode=%d frucMode=%d dualMode=%d)",
                        (unsigned long long)s_CumulReal,
                        (unsigned long long)s_CumulInterp,
                        gpuTotalMeanUs / 1000.0,
                        gpuN,
                        m_SwMode ? 1 : 0, m_FrucMode ? 1 : 0, m_DualMode ? 1 : 0);
            // Per-stage breakdown (us, mean over window).  Look for the
            // largest stage; share-of-total tells you where to optimise.
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-GPU-PROF] nv12rgb=%.0fus me=%.0fus "
                        "median=%.0fus warp=%.0fus copy=%.0fus "
                        "(total=%.0fus, n=%d)",
                        sNv12, sMe, sMed, sWarp, sCopy,
                        gpuTotalMeanUs, gpuN);
            m_FrucGpuUsAccum = 0.0;
            for (int i = 0; i < kFrucStageCount; ++i) {
                m_FrucGpuStageUsAccum[i] = 0.0;
            }
            m_FrucGpuUsCount = 0;

            // §J.3.e.2.i.6 SW-PROF — emit per-phase breakdown when we have
            // single-mode samples (synth / dual frames don't measure all 4
            // phases, so the arrays may be smaller than s_FrameMsRing).
            auto phasePctLog = [&](const char* name, std::vector<double>& vec) {
                if (vec.empty()) return;
                std::sort(vec.begin(), vec.end());
                auto pp = [&](double q) -> double {
                    size_t idx = (size_t)((vec.size() - 1) * q + 0.5);
                    if (idx >= vec.size()) idx = vec.size() - 1;
                    return vec[idx];
                };
                double sum = 0; for (double v : vec) sum += v;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-SW-PROF] %-8s n=%zu mean=%.0fus p50=%.0f p95=%.0f p99=%.0f max=%.0f",
                            name, vec.size(), sum / vec.size(),
                            pp(0.50), pp(0.95), pp(0.99), vec.back());
                vec.clear();
            };
            phasePctLog("memcpy",   s_ProfMemUs);
            phasePctLog(" mem_Y",   s_ProfMemY_Us);
            phasePctLog(" mem_UV",  s_ProfMemUV_Us);
            phasePctLog("fence",    s_ProfWaitUs);
            phasePctLog("submit",   s_ProfSubmitUs);
            phasePctLog("present",  s_ProfPresentUs);
            phasePctLog("totalfn",  s_ProfTotalUs);

            s_FrameMsRing.clear();
            s_StatsBucketStart = now;
        }
    }
}

int VkFrucRenderer::getDecoderCapabilities()  { return 0; }
int VkFrucRenderer::getRendererAttributes()    { return 0; }

#endif // HAVE_LIBPLACEBO_VULKAN
