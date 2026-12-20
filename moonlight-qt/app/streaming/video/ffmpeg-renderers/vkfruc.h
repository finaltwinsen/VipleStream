// VipleStream §J.3.e.2.i — VkFrucRenderer
//
// Native Vulkan FRUC renderer ported from
// `moonlight-android/app/src/main/jni/moonlight-core/vk_backend.c`.
// Bypasses libplacebo entirely: owns its own VkSwapchainKHR, calls
// vkAcquireNextImageKHR / vkQueuePresentKHR directly, single
// vkQueueSubmit + 2× vkQueuePresentKHR for dual-present (interp + real).
//
// See docs/J.3.e.2.i_vulkan_native_renderer.md for the full design.

#pragma once

#include "renderer.h"

#ifdef HAVE_LIBPLACEBO_VULKAN

#ifdef Q_OS_WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nvof_timeline.h"    // §NVOF-TIMELINE：光流 timeline 值在兩條執行緒之間的交接
#include "swapchain_watch.h"  // §SWAPCHAIN-WATCH：swapchain 失效時何時請 session 重建
#include "rifetierpolicy.h"   // §RIFE-TIER-BLIND：RIFE 過慢時的自動檔位降級規則
#include "upscale_auto.h"  // §UPSCALE-AUTO：依實測成本選放大檔位

// §B Phase B 重啟 — composite D3D11VA-decode + Vulkan-render bridge.
// Forward-declared so vkfruc.h doesn't pull in d3d11_4.h / dxgi for
// every translation unit that includes us; the actual impl is reached
// via std::unique_ptr through vkfruc.cpp.  Linux / macOS keep these
// members null (composite path never engaged off Windows).
class D3D11VkBridge;

// §K.linux VAAPI→Vulkan bridge. Linux only (HAVE_LIBVA).
class VAAPIVkBridge;
#ifdef Q_OS_WIN32
struct ID3D11Device5;
struct ID3D11DeviceContext4;
struct IDXGIAdapter1;
#endif

// §J.3.e.X Path β — native RIFE Vulkan executor (re-uses VkFrucRenderer's
// VkInstance / VkDevice / universal queue, avoiding the dual-VkDevice
// VK_ERROR_INITIALIZATION_FAILED that NV driver 596.144 hits when ncnn
// already holds one device).  Forward-declared via the existing header
// (cheap include — uses Qt strings + STL only).
#include "rife_native_vk.h"

// §J.3.e.2.i.8 Phase 1.1d — forward decl from nvvideoparser; full def lives in
// 3rdparty/nvvideoparser/include/vkvideo_parser/StdVideoPictureParametersSet.h
// and is only pulled in by vkfruc-decode.cpp (keeps vkfruc.cpp's #include set
// from ballooning).
class StdVideoPictureParametersSet;

// X11's X.h defines `None` as a macro (`#define None 0L`), which Qt6's
// Gui module transitively pulls in on Linux via xcb headers.  Our
// `enum class CompositeMode { None, ... }` below would then get
// preprocessed into `{ 0L, ... }` and the build fails with "expected
// identifier before numeric constant".  Drop the macro before the
// class definition — no moonlight-qt code uses the X11 `None` constant.
#ifdef None
#undef None
#endif

class VkFrucRenderer : public IFFmpegRenderer {
public:
    // §B Phase B 重啟 — composite mode picked by ffmpeg.cpp cascade.
    //   None       : 既有 SW upload + Vulkan-native HW decode 雙路徑
    //                （由 m_SwMode 旗標 / RS_VULKAN preference 決定）
    //   D3D11_HEVC : 走 D3D11VA HW decode → SHARED_NTHANDLE → Vulkan
    //                import → VkFruc FRUC.  目標是 AMD 780M 這類沒
    //                VK_KHR_video_decode_h265 driver 還是能拿 HW
    //                decode + 補幀.
    //   ProbeOnly  : pass=99 ctor 用，跑 device pick + extension probe
    //                + teardown，只為填 s_VkVideoDecodeH265Unavailable
    //                static，cost ~50ms.  ffmpeg.cpp cascade 第一次
    //                看 HEVC 時呼叫；之後不再 probe.
    //   VAAPI_VK   : 走 VAAPI HW decode → DMA-BUF fd → Vulkan import →
    //                VkFruc FRUC.  目標是 RADV/Vega 10 這類沒
    //                VK_KHR_video_decode_* 但有 VAAPI 的 Linux 機器.
    enum class CompositeMode { None, D3D11_HEVC, ProbeOnly, VAAPI_VK };

    // §FLAT-FRUC-SRV（2026-12-02）：swUpload=true 表示這個實例專門吃 CPU
    // 解碼後的 YUV420P／NV12（Vulkan compute 上傳路徑）。ffmpeg.cpp 在
    // Linux server 協力補幀時會明確指定，不再依賴 VIPLE_VKFRUC_SW 環境變數。
    VkFrucRenderer(int pass, CompositeMode compositeMode = CompositeMode::None, bool swUpload = false);
    ~VkFrucRenderer() override;

    bool initialize(PDECODER_PARAMETERS params) override;
    bool prepareDecoderContext(AVCodecContext* context, AVDictionary** options) override;
    // §B Phase B 重啟 — composite path needs the D3D11VA frames-context
    // to carry SHARED|SHARED_NTHANDLE MiscFlags so the bridge can open
    // each decoded array texture as a Vulkan import handle.  Override
    // does nothing on the SW / Vulkan-native paths.
    bool prepareDecoderContextInGetFormat(AVCodecContext* context,
                                          AVPixelFormat pixelFormat) override;
    void renderFrame(AVFrame* frame) override;

    // §J.3.e.2.i.3.e-SW — software-decode pixel format hooks.  When the
    // env-var VIPLE_VKFRUC_SW=1 is set, this renderer is reachable via the
    // software cascade in ffmpeg.cpp (TRY_PREFERRED_PIXEL_FORMAT).  Returns
    // AV_PIX_FMT_NV12 so FFmpeg's get_format() picks software NV12 output
    // (no hwaccel), which we upload to our VkDevice via staging buffer.
    AVPixelFormat getPreferredPixelFormat(int videoFormat) override;
    bool isPixelFormatSupported(int videoFormat, AVPixelFormat pixelFormat) override;

    InitFailureReason getInitFailureReason() override { return m_InitFailureReason; }
    int getDecoderCapabilities() override;
    int getRendererAttributes() override;
    int getDecoderColorspace() override { return COLORSPACE_REC_709; }

    void notifyOverlayUpdated(Overlay::OverlayType type) override;

    // §J.3.e.2.i — FRUC status hooks 給 perf overlay 用 (ffmpeg.cpp:1075).
    // 沒 override 時 base class 全 return false，overlay 會顯示「未啟用」.
    // Pacer::renderFrame (pacer.cpp:348) 也用 lastFrameHadFRUCInterp 來
    // 累加 frucInterpolatedFrames，要正確才能算出補幀比例.
    bool isFRUCActive() const override;
    bool lastFrameHadFRUCInterp() const override;
    int  lastFrameInterpolatedCount() const override;
    const char* getFRUCBackendName() const override;
    // §UPSCALE-2D：效能浮層顯示目前放大方式。
    const char* getUpscalerName() const override;

    // VipleStream: Ctrl+Alt+Shift+F runtime toggle.  D3D11VARenderer 走
    // 這條 (d3d11va.cpp:2324) 用 m_FRUCPaused atomically gate dual-present.
    // VkFruc 之前漏 override，使得 Vulkan hwaccel 路徑 (RS_VULKAN，§J.3.f
    // 之後成預設) 上 hotkey 完全無作用.  Override 把 m_FRUCPaused 翻轉,
    // renderFrameSw 在每一幀開頭快照值，跳過 dual-acquire + interp pass
    // + FRUC compute chain，等同單影像直通顯示.
    void toggleFRUC() override;

    // v1.4.153 §R2-γ-4 — runtime effective ratio control (passive mode).
    // ffmpeg.cpp 1s tick 依 recv% 呼叫 setEffectiveRatio(1/2/3).
    bool isPassiveFrucMode() const override { return m_PassiveMode; }
    int  effectiveFrucRatio() const override { return m_EffectiveRatio.load(std::memory_order_acquire); }
    void setEffectiveFrucRatio(int ratio) override {
        if (ratio < 1) ratio = 1;
        if (ratio > 3) ratio = 3;
        m_EffectiveRatio.store(ratio, std::memory_order_release);
    }
    // v1.4.156 §R2-ζ-3 — autotier 當前 tier 查詢 (給 overlay 顯示用).
    int frucCurrentTier() const override {
        return m_CurrentTier.load(std::memory_order_relaxed);
    }
    // v1.4.168 §R2-η-2 — display refresh rate for ffmpeg.cpp passive-mode
    // ratio alignment gate.  Resolves via StreamUtils::getDisplayRefreshRate
    // off m_Window (same path used by Pacer at render time).
    int getRendererDisplayHz() const override;

    // §J.3.e.2.i.8 Phase 3a — VkFrucDecodeClient::DecodePicture needs to gate
    // on codec before reading the CodecSpecific union (hevc / av1 share storage).
    int  getVideoCodecMask() const { return m_VideoCodec; }

private:
    // §J.3.e.2.i.2 sub-helpers — port from Android vk_backend.c
    bool createInstanceAndSurface(SDL_Window* window);
    bool pickPhysicalDeviceAndQueue();
    bool createLogicalDevice();
    bool createSwapchain();
    void destroySwapchain();
    bool createYcbcrSamplerAndLayouts();
    void destroyYcbcrSamplerAndLayouts();
    bool createRenderPassAndFramebuffers();
    void destroyRenderPassAndFramebuffers();
    bool createGraphicsPipeline();
    void destroyGraphicsPipeline();
    bool createInFlightRing();
    void destroyInFlightRing();
    bool createSwUploadResources(int width, int height);
    void destroySwUploadResources();
    void renderFrameSw(AVFrame* frame);
    // §B Phase B 重啟 — composite path renderFrame.  B7 stage: pure
    // import + sync check (no swapchain present); B9 adds blit + FRUC.
    void renderFrameD3D11Import(AVFrame* frame);
    void teardown();

    int m_Pass;
    InitFailureReason m_InitFailureReason = InitFailureReason::Unknown;

    // §B Phase B 重啟 — see enum CompositeMode for semantics.  None for
    // every existing callsite (default ctor arg); D3D11_HEVC / ProbeOnly
    // only set by the new ffmpeg.cpp cascade branch in B8.
    CompositeMode m_CompositeMode = CompositeMode::None;

#ifdef Q_OS_WIN32
    // §B Phase B 重啟 — D3D11→Vulkan bridge.  Only allocated when
    // m_CompositeMode == D3D11_HEVC; null on all other code paths
    // (including ProbeOnly, which never reaches B3/B4).  Kept inside
    // the Q_OS_WIN32 block so non-Windows TUs (which never #include
    // d3d11_vk_bridge.h) don't drag the forward-declared bridge type
    // into unique_ptr's default_delete — GCC instantiates the
    // destructor at every ctor exit and rejects incomplete types
    // (MSVC was more lenient and let v1.4.167 ship).
    std::unique_ptr<D3D11VkBridge> m_Bridge;
    // Raw COM pointers — manually Release()'d in dtor.  These are
    // *owned* by VkFrucRenderer when composite mode is engaged (we
    // create our own D3D11 device just for the decode side so we can
    // hold an ID3D11Device5 + ID3D11DeviceContext4 for the fence sync).
    ID3D11Device5*        m_BridgeD3D11Device = nullptr;
    ID3D11DeviceContext4* m_BridgeD3D11Ctx4   = nullptr;
    IDXGIAdapter1*        m_BridgeAdapter     = nullptr;
    // Imported-VkImage cache by FFmpeg D3D11VAFramesContext texture
    // pointer (ID3D11Texture2D*).  Decoder reuses the same array
    // texture across many frames; we vkCreateImage once per texture
    // (B3) and pick slices via image-view layer index at draw time.
    // VkImageView per slice is created lazily during renderFrame (B7).
    struct BridgeImport {
        VkImage        image  = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint32_t       arraySize = 0;
        std::vector<VkImageView> sliceViews;  // one per layer, lazily
    };
    std::unordered_map<void*, BridgeImport> m_BridgeImports;
#endif

    SDL_Window* m_Window = nullptr;

    // §J.3.e.2.i.2 — Vulkan handles owned by VkFrucRenderer (NOT shared
    // with PlVkRenderer's libplacebo handles — they're alternatives).
    VkInstance       m_Instance       = VK_NULL_HANDLE;
    VkPhysicalDevice m_PhysicalDevice = VK_NULL_HANDLE;
    VkDevice         m_Device         = VK_NULL_HANDLE;
    VkSurfaceKHR     m_Surface        = VK_NULL_HANDLE;

    // Single graphics+present queue family (PC NVIDIA / AMD typically
    // expose a "universal" queue family; Android's same-family pattern
    // ports cleanly).  Compute work also runs on this queue — we don't
    // need async compute for the FRUC pipeline (motion est ~0.7ms is
    // already under frame budget).
    uint32_t m_QueueFamily       = UINT32_MAX;  // graphics + present (universal)
    uint32_t m_DecodeQueueFamily = UINT32_MAX;  // VK_QUEUE_VIDEO_DECODE_BIT_KHR (separate on NV)
    uint32_t m_DecodeQueueCount  = 0;
    VkQueue  m_GraphicsQueue     = VK_NULL_HANDLE;
    // §J.3.e.2.i.10 (2026-05-09) Phase 2A — async-compute queue infrastructure.
    // RTX 3060 / Ampere-class NV GPUs expose a dedicated COMPUTE_BIT-only
    // queue family (typically QF=2) that can run compute work in parallel
    // with the universal graphics queue's render+present work.  Migrating
    // FRUC compute (nv12rgb / ME / median / RIFE / warp) onto this queue
    // lets the graphics queue dedicate itself to the final interp draw +
    // 2× present so the two GPU lanes overlap.
    //
    // UINT32_MAX = no dedicated compute QF found (Intel iGPU, some AMD);
    // fallback caller path keeps using m_GraphicsQueue for compute.  Phase
    // 2A only stands up the resources; Phase 2B+ wire FRUC dispatches
    // through this queue.  Per-slot cmd buffer + timeline sem live with
    // the rest of the slot ring resources further down.
    //
    // §K.linux K.3 build fix: hoisted kFrucFramesInFlight here so that the
    // m_VAAPISlotImport[kFrucFramesInFlight] declaration at ~L441 (gated by
    // HAVE_LIBVA && !Q_OS_WIN32) sees the constant. Non-function class
    // members can't forward-reference later static constexpr members.
    // Original declaration further down is removed; constant lives only
    // here now.
    static constexpr uint32_t kFrucFramesInFlight = 2;

    uint32_t   m_ComputeQueueFamily = UINT32_MAX;
    VkQueue    m_ComputeQueue       = VK_NULL_HANDLE;
    // §J.3.e.2.i.11 (v1.4.66) — cross-hardware FRUC auto-tier 偵測結果。
    // 在 pickPhysicalDeviceAndQueue 之後由 deviceName + limits heuristic 寫入；
    // v1.4.67 加 Conv2D micro-benchmark 後再修正；v1.4.68 開始實際 wire 到
    // m_RifeNativeMode + inferDim 自動套用。0 = unknown (尚未偵測).
    int        m_DetectedGpuTier    = 0;  // matches StreamingPreferences::VkfrucGpuTier
    // §B2 follow-up 2026-05-06 — VK_QUEUE_OPTICAL_FLOW_BIT_NV (NV Ampere+).
    // UINT32_MAX 表示沒啟用 / 不支援；handle = VK_NULL_HANDLE 在 OF 路徑
    // 走 fallback (block-matching ME).  Gated by VIPLE_VKFRUC_NV_OF=1.
    uint32_t m_OpticalFlowQueueFamily = UINT32_MAX;
    VkQueue  m_OpticalFlowQueue       = VK_NULL_HANDLE;
    // §B-NVOF Phase 3 — NVIDIA Optical Flow SDK 5.0.7 Vulkan API.
    // Loaded from system nvofapi64.dll (NV driver provides). funcList holds
    // 9 PFNs: nvCreateOpticalFlowVk / nvOFInit / nvOFRegisterResourceVk /
    // nvOFExecuteVk / etc.  Owned by VkFrucRenderer; NULL when extension not
    // enabled or DLL load fails.  Forward-declared — actual struct size pulled
    // in by vkfruc.cpp via nvOpticalFlowVulkan.h.
    void* m_NvOfApiModule  = nullptr;   // HMODULE (Win) / dlopen handle (Linux)
    void* m_NvOfFuncList   = nullptr;   // NV_OF_VK_API_FUNCTION_LIST*
    bool loadNvOfApi();
    void unloadNvOfApi();
    // §B-NVOF Phase 3c — OF session: owned NvOFHandle + per-frame image
    // resources (curr/prev NV12 input, flow vector output).  Created lazily
    // from createFrucComputeResources when m_NvOfFuncList non-null.
    void* m_NvOfHandle              = nullptr;  // NvOFHandle
    VkImage        m_NvOfInputCurr       = VK_NULL_HANDLE;
    VkDeviceMemory m_NvOfInputCurrMem    = VK_NULL_HANDLE;
    VkImage        m_NvOfInputPrev       = VK_NULL_HANDLE;
    VkDeviceMemory m_NvOfInputPrevMem    = VK_NULL_HANDLE;
    VkImage        m_NvOfFlowImage       = VK_NULL_HANDLE;
    VkDeviceMemory m_NvOfFlowImageMem    = VK_NULL_HANDLE;
    VkImageView    m_NvOfFlowImageView   = VK_NULL_HANDLE;
    // §J.3.e.2.i.48 (v1.4.112) — second flow image for ping-pong
    // (mirror m_NvOfInputCurr/Prev pattern). 語意:
    //   m_NvOfFlowImage     = THIS frame's NVOF write target
    //   m_NvOfFlowImagePrev = LAST frame's NVOF output (chain useNvOf 讀)
    // 每次 nvOFExecuteVk 成功後 swap. v1.4.112 是純 plumbing, 跟
    // v1.4.111 行為一致 (chain 仍讀 prev frame's flow, NVOF execute
    // 位置不動). v1.4.113 會 reapply early-kickoff (NVOF 寫 m_NvOfFlowImage
    // 跟 chain 讀 m_NvOfFlowImagePrev 平行跑, 不同 image 無 race).
    VkImage        m_NvOfFlowImagePrev    = VK_NULL_HANDLE;
    VkDeviceMemory m_NvOfFlowImagePrevMem = VK_NULL_HANDLE;
    void*          m_NvOfHandleCurr      = nullptr;  // NvOFGPUBufferHandle
    void*          m_NvOfHandlePrev      = nullptr;
    void*          m_NvOfHandleFlow      = nullptr;
    void*          m_NvOfHandleFlowPrev  = nullptr;   // §J.3.e.2.i.48 v1.4.112 ping-pong
    uint32_t       m_NvOfWidth           = 0;
    uint32_t       m_NvOfHeight          = 0;
    uint32_t       m_NvOfGridSize        = 2;       // 1 / 2 / 4 (output grid)
                                                    // Default 2 chosen by §B-NVOF Phase 7CD benchmark: beats grid=4
                                                    // (less precision loss SFIXED5→Q1) and beats grid=1 (less
                                                    // over-smoothing of motion magnitude variation in converter).
                                                    // Override via VIPLE_VKFRUC_NV_OF_GRID=1|2|4.
    // §J.3.e.2.i.53 (v1.4.118) — atomic for cross-thread access.
    // Render thread reads (many places), worker thread writes on 30-consec
    // demote. v1.4.118 起 NVOF dispatch SDK 呼叫從 render thread 移到
    // worker thread → 必須 atomic 避免 race.
    std::atomic<bool> m_NvOfReady       {false};
    // §B-NVOF Phase 4a — cross-queue execution resources.
    //   m_NvOfCmdPool / m_NvOfCmdBuf: independent command pool + buffer
    //     for the optical-flow queue (queueFamilyIndex = m_OpticalFlowQueueFamily).
    //     Used to record vkCmdCopyImage prev/curr-input copies + nvOFExecuteVk +
    //     vkCmdCopyImageToBuffer flow→staging in one OF-queue submit per frame.
    //   m_NvOfTimelineSem / m_NvOfTimeline: timeline semaphore that
    //     paces graphics→OF→graphics handoff.  Per-frame value increments by 2
    //     (one for "graphics finished writing inputs", one for "OF finished
    //     writing flow"). Replaces ad-hoc binary semaphores so we don't have
    //     to track sem reuse.  §NVOF-TIMELINE：值由 Ledger 管（只在繪製執行緒用），
    //     worker 失敗時用 m_NvOfWaitSemaphores／m_NvOfSignalSemaphore 補 signal.
    //   m_NvOfFlowStaging / Mem: storage buffer that receives flow image via
    //     vkCmdCopyImageToBuffer; format converter compute shader (Phase 5)
    //     reads it as raw int16x2 (Q10.5) and writes Q1 to m_FrucMvFilteredBuf.
    VkCommandPool   m_NvOfCmdPool        = VK_NULL_HANDLE;
    VkCommandBuffer m_NvOfCmdBuf         = VK_NULL_HANDLE;
    VkSemaphore     m_NvOfTimelineSem    = VK_NULL_HANDLE;
    NvOfTimeline::Ledger    m_NvOfTimeline;
    PFN_vkWaitSemaphores    m_NvOfWaitSemaphores   = nullptr;
    PFN_vkSignalSemaphore   m_NvOfSignalSemaphore  = nullptr;
    VkBuffer        m_NvOfFlowStaging    = VK_NULL_HANDLE;
    VkDeviceMemory  m_NvOfFlowStagingMem = VK_NULL_HANDLE;
    // §J.3.e.2.i.51 (v1.4.116) — NVOF frame counter for split early-kickoff
    // (Phase B). v1.4.115 用 static thread_local 在單一 post-partC NVOF
    // block; split 成 Block A (post-partA marker) + Block B (post-partC
    // SDK call) 需跨兩 block 共用, promote 成 instance member.
    // Render thread 單一執行緒 access pattern 不變.
    uint32_t        m_NvOfFrameCountFCAH = 0;
    bool createOpticalFlowSession(uint32_t width, uint32_t height);
    void destroyOpticalFlowSession();

    // §J.3.e.2.i.44 (v1.4.108) — NVOF 穩定度 60s window log 累加器.
    // dispatchCount / failCount 偵測 driver glitch / consecutive fail;
    // chainMsAccum/Samples 量 useNvOf=true 時的 chain mean (跟 block-match
    // 對比 quality). consecFails >= 30 → m_NvOfReady=false 自我 demote,
    // 整 session 切回 block-match (production-grade self-healing).
    // §J.3.e.2.i.53 (v1.4.118) — atomic for cross-thread access. Worker
    // thread writes dispatchCount/failCount/consecFails; render thread
    // reads them in PROF flush log + resets via .exchange(0).
    std::atomic<uint64_t> m_NvOfProfDispatchCount {0};
    std::atomic<uint64_t> m_NvOfProfFailCount     {0};
    std::atomic<uint64_t> m_NvOfProfConsecFails   {0};
    // §J.3.e.2.i.54 (v1.4.119) — drop counter for bounded worker queue.
    // 每當 render thread 想 push 但 queue 已滿 (worker 還在跑上一筆) 就 inc.
    // 高 drop rate = NVOF SDK throughput 跟不上 render 60fps → NVOF 實際 rate
    // 是 1000ms / SDK_mean_ms, 視覺上 motion vector 更新頻率降低但不卡頓.
    std::atomic<uint64_t> m_NvOfProfDroppedCount  {0};
    double          m_NvOfProfChainMsAccum  = 0.0;
    uint64_t        m_NvOfProfChainSamples  = 0;
    std::chrono::steady_clock::time_point m_NvOfProfLastLog{};

    // §J.3.e.2.i.53 (v1.4.118) — NVOF dispatch worker thread (Option B).
    // Goal: render thread 不再被 nvOFExecuteVk SDK CPU call (1-15ms 變動)
    // 阻塞. Render thread push request 後立刻 return; worker pop + 呼叫
    // SDK + 更新 prof counters + 30-consec fail demote m_NvOfReady.
    // Render thread 在 push 後做 "樂觀 swap" (假設 SDK 會成功): swap
    // handles + 進 m_NvOfTimeline. SDK 失敗時下幀 chain 讀 stale
    // flow (1 frame visual artifact), timeline 值由 worker 補 signal
    // (§NVOF-TIMELINE), 下一幀的 submit 才等得到.
    // Worker drains queue + joins 必須在 NVOF resources destroy 之前.
    struct NvOfRequest {
        NvOfTimeline::Ticket ticket;
        void*    capturedCurr;       // NvOFGPUBufferHandle (opaque)
        void*    capturedPrev;
        void*    capturedFlow;
    };
    std::thread             m_NvOfWorker;
    std::mutex              m_NvOfWorkerMutex;
    std::condition_variable m_NvOfWorkerCv;
    std::queue<NvOfRequest> m_NvOfWorkerQueue;
    std::atomic<bool>       m_NvOfWorkerStop {false};
    // §J.3.e.2.i.54 (v1.4.119) — in-flight counter (含 queue 跟 SDK 正在跑的).
    // Render thread 每 frame 在 partA NvOf copy 時 load == 0 判斷一次, 結果存
    // m_NvOfActiveThisFrame 給後續 dispatch sites 用; 確保同一幀內 partA copy /
    // marker submit / push 三 site 決策一致, 避免 worker 在 site 之間結束導致
    // partA skip 但 dispatch 進行, worker 拿到 stale data 的 race.
    // Increment 在 push (Submit 函式內, 在 lock 內); decrement 在 worker SDK
    // call return 之後 (loop 內). 這樣 "in-flight = queued + executing".
    std::atomic<int>        m_NvOfWorkerInFlight {0};
    // Frame-level captured bool. Single render thread access, 不用 atomic.
    // 在每 frame 第一個 NvOf copy site 設定 (path D copy OR HW chain partA OR
    // single-cmd partA — 三 path 互斥), 之後 dispatch sites 讀此值. true 表示
    // 本幀可安全 partA write + dispatch worker; false 表示 worker busy 或 NVOF
    // 沒 ready, 本幀全 skip NVOF (chain 仍跑, 讀上次 flow ping-pong 結果).
    bool                    m_NvOfActiveThisFrame {false};
    // §J.3.e.2.i.55 (v1.4.120) — Option E: NVOF skip throttling. 計每 frame +
    // 每 N 幀只 1 幀跑 NVOF (env VIPLE_VKFRUC_NVOF_EVERY_N_FRAMES, default 2).
    // 動機: GPU 低 clock 時, NVOF + chain cmpCmd 並行搶 SM/power → chain_mean
    // 1-7ms 不穩 (v1.4.119 觀察到啟動 4 分鐘後才 GPU 升 clock 拉穩, 不能依靠).
    // 降頻 NVOF (N=2) 讓一半幀 chain 不跟 NVOF GPU 並行 → chain 預期穩定 <1ms.
    // 代價: motion vector 更新從 60Hz 降 30Hz (FRUC 內插品質微降, 主觀影響極小).
    uint32_t                m_NvOfThrottleCounter {0};
    // Helper: compute m_NvOfActiveThisFrame for current frame.
    // 整合 (a) m_NvOfReady (b) worker in-flight gate (race guard) (c) Option E
    // throttle (d) first-frame init exception. 3 個 partA NvOf copy site 都呼叫
    // 此 helper, 確保 counter 一致 + throttle 行為一致.
    bool computeNvOfActiveThisFrame();
    void nvOfWorkerLoop();
    void nvOfWorkerStart();
    void nvOfWorkerStop();
    // 回傳 worker 有沒有接單；沒接單時 ticket.out 沒有人會 signal，呼叫端不可以拿去等
    bool nvOfWorkerSubmit(const NvOfTimeline::Ticket& ticket,
                          void* curr, void* prev, void* flow);

    // §B-DUMP — definitions live below kFrucFramesInFlight (line ~600).
    // §J.3.e.2.i.3.a — ffmpeg AVHWDeviceContext bridges our VkDevice
    // to ffmpeg's Vulkan video decoder so AVVkFrame.img[0] gets created
    // on the same device our graphics pipeline samples from.
    AVBufferRef* m_HwDeviceCtx = nullptr;
    int          m_VideoFormat = 0;
    bool populateAvHwDeviceCtx(int videoFormat);

    // §B Phase B 重啟 — D3D11VA hw_device_ctx 給 composite path 用.
    // Only allocated when m_CompositeMode == D3D11_HEVC and the bridge
    // initialisation succeeds (initializeCompositeD3D11).
    AVBufferRef* m_BridgeHwDeviceCtx = nullptr;
    bool         m_BridgeInitDone    = false;
    bool initializeCompositeD3D11();
    void teardownCompositeD3D11();

#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)
    // §K.linux VAAPI→Vulkan bridge.
    // Only allocated when m_CompositeMode == VAAPI_VK.
    std::unique_ptr<VAAPIVkBridge> m_VAAPIBridge;
    AVBufferRef* m_BridgeVAAPIDevCtx = nullptr;
    bool         m_VAAPIBridgeInitDone = false;
    bool initializeCompositeVAAPI();
    void teardownCompositeVAAPI();
    void renderFrameVAAPIImport(AVFrame* frame);
    // §K.3 — per-slot imported VkImage cache。在下次同 slot fence wait 後釋放，
    // 確保 GPU 完成 CopyImageToBuffer 後才 vkDestroyImage。
    // (Actual array m_VAAPISlotImport[kFrucFramesInFlight] is declared
    //  further down with the rest of the per-slot ring resources, after
    //  kFrucFramesInFlight is in scope at the original location.)
    struct VAAPISlotImport {
        VkImage        image  = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };
#endif

    // §J.3.e.2.i.7 HW path：actual extension list enabled at vkCreateDevice
    // (filtered wanted∩available).  populateAvHwDeviceCtx 把這個交給
    // FFmpeg's vkCtx->enabled_dev_extensions —— 要跟實際 enable 完全一致,
    // 否則 hwcontext_vulkan PFN dispatch table mis-init → NV driver NULL deref.
    std::vector<const char*> m_EnabledDevExts;

    // §J.3.e.2.i.8 — native VK_KHR_video_decode (skip FFmpeg).
    //
    // Phase 1.0 scaffold：createVideoSession() 建 VkVideoSessionKHR +
    // memory bindings（per-codec H.265 / H.264 / AV1）.  確認 API 在 NV
    // driver 走得通後，再進 Phase 1.1+ 接 NAL parsing + per-frame decode.
    //
    // 流程:
    //   1. vkCreateVideoSessionKHR (codec profile + maxCodedExtent + format)
    //   2. vkGetVideoSessionMemoryRequirementsKHR (多個 binding)
    //   3. vkAllocateMemory + vkBindVideoSessionMemoryKHR
    //   4. vkCreateVideoSessionParametersKHR (VPS/SPS/PPS, Phase 1.1 填)
    // v1.4.140 §J.3.e.2.i.55b — streamWidth / streamHeight 從 caller 傳入,
    // 用來 round-up 算 maxCodedExtent. 之前寫死 4096×4096 在 AMD APU 上跟
    // FFmpeg vulkan hwaccel session 並存時 driver crash; 收成 stream 尺寸後
    // 兩個 session 共存 fit AMD APU video decode IP context budget.
    bool createVideoSession(int videoFormat, uint32_t streamWidth, uint32_t streamHeight);
    bool createVideoSessionParameters(int videoFormat);  // Phase 1.1: empty
    void destroyVideoSession();
    VkVideoSessionKHR           m_VideoSession       = VK_NULL_HANDLE;
    VkVideoSessionParametersKHR m_VideoSessionParams = VK_NULL_HANDLE;
    std::vector<VkDeviceMemory> m_VideoSessionMem;  // per binding
    int                         m_VideoCodec         = 0;  // VIDEO_FORMAT_MASK_H264/H265/AV1

    // §J.3.e.2.i.8 Phase 1.1d — H.265 VPS/SPS/PPS upload to VkVideoSessionParametersKHR.
    //
    // Parser hands us the active StdVideoPictureParametersSet* for the current
    // picture inside the DecodePicture callback (CodecSpecific.hevc.pStdVps/Sps/Pps).
    // We track the last-seen GetUpdateSequenceCount() per ID and only call
    // vkUpdateVideoSessionParametersKHR when we see a new ID, or a strictly
    // higher seq count for an existing ID (Sunshine resends on every IDR but
    // typically without changes, so this avoids spamming the driver).
    //
    // Defined in vkfruc-decode.cpp where StdVideoPictureParametersSet's full
    // header is already pulled in.
public:
    bool onH265PictureParametersFromParser(const StdVideoPictureParametersSet* vps,
                                           const StdVideoPictureParametersSet* sps,
                                           const StdVideoPictureParametersSet* pps);

    // §J.3.e.2.i.8 Phase 2 — H.264 SPS/PPS upload to VkVideoSessionParametersKHR.
    // Same incremental add-info pattern as H.265 but two param-set types instead
    // of three (no VPS).  Caches per-id GetUpdateSequenceCount() so repeat
    // callbacks are no-ops.
    bool onH264PictureParametersFromParser(const StdVideoPictureParametersSet* sps,
                                           const StdVideoPictureParametersSet* pps);

    // §J.3.e.2.i.8 Phase 3b.1 — AV1 sequence-header upload to VkVideoSessionParametersKHR.
    //
    // Vulkan AV1 session parameters are immutable (no VkVideoDecodeAV1SessionParametersAddInfoKHR
    // exists, unlike H.265/H.264).  When we see a NEW sequence header (parser bumps
    // GetUpdateSequenceCount), the strategy is destroy + recreate the
    // m_VideoSessionParams object with the real StdVideoAV1SequenceHeader, replacing
    // the zero-init placeholder that createVideoSessionParameters initially builds.
    // Cache the seq count to no-op repeated calls with the same header (parser
    // re-delivers the same pStdSps every picture).
    bool onAv1SequenceHeaderFromParser(const StdVideoPictureParametersSet* sps);

    // §J.3.e.2.i.8 Phase 1.3a — GPU bitstream buffer factory for the parser.
    // Allocates a host-visible+coherent VkBuffer with VIDEO_DECODE_SRC_BIT_KHR
    // usage and the codec profile chained in pNext.  Returned handles are
    // owned by the caller — must call destroyGpuBitstreamBuffer to free.
    // outMappedPtr points to the persistent mapping (no need to vkMap on
    // every Resize/CopyDataFrom).
    bool createGpuBitstreamBuffer(VkDeviceSize size,
                                  VkBuffer& outBuffer,
                                  VkDeviceMemory& outMemory,
                                  void*& outMappedPtr,
                                  VkDeviceSize& outActualSize);
    void destroyGpuBitstreamBuffer(VkBuffer buffer, VkDeviceMemory memory);

    // §J.3.e.2.i.8 Phase 1.3b — DPB image pool, lazy-allocated when the parser
    // BeginSequence callback delivers stream dimensions.  17 NV12 images
    // (DPB+DST+SAMPLED), profile chained for the active codec.  ensureDpbImagePool
    // is idempotent; first call provisions, subsequent calls no-op (unless we
    // teardown via destroyVideoSession which clears m_DpbReady).
    bool ensureDpbImagePool(int width, int height);
    void destroyDpbImagePool();
private:
    PFN_vkUpdateVideoSessionParametersKHR m_pfnUpdateVideoSessionParams = nullptr;
    // Vulkan spec requires updateSequenceCount to be exactly the current value
    // of the session params object's update count + 1 on each call — we track
    // it ourselves and bump after every successful call.
    uint32_t                m_H265SessionParamsSeq = 0;
    std::map<int, uint32_t> m_H265VpsSeqSeen;
    std::map<int, uint32_t> m_H265SpsSeqSeen;
    std::map<int, uint32_t> m_H265PpsSeqSeen;
    // §J.3.e.2.i.8 Phase 2 — H.264 SPS/PPS tracking, parallel structure.
    uint32_t                m_H264SessionParamsSeq = 0;
    std::map<int, uint32_t> m_H264SpsSeqSeen;
    std::map<int, uint32_t> m_H264PpsSeqSeen;

    // §J.3.e.2.i.8 Phase 3b.1 — AV1 sequence header tracking.  AV1 has no SPS ID
    // (single sequence header per stream); cache by GetUpdateSequenceCount() so
    // repeat callbacks are no-ops.  m_AV1SeqHdrApplied flips true once the
    // zero-init placeholder has been replaced by the parser-supplied real header.
    PFN_vkDestroyVideoSessionParametersKHR m_pfnDestroyVideoSessionParams = nullptr;
    PFN_vkCreateVideoSessionParametersKHR  m_pfnCreateVideoSessionParams  = nullptr;
    uint32_t m_AV1SeqHdrSeqSeen = 0;
    bool     m_AV1SeqHdrApplied = false;
    // §J.3.e.2.i.8 Phase 3d.4d — content-aware dedup snapshot.  Parser bumps
    // GetUpdateSequenceCount() on every Sunshine OBU_SEQUENCE_HEADER resend
    // (≈once per second) even when the std header content is identical, so
    // count-based dedup thrashes session params.  Compare full struct bytes.
    StdVideoAV1SequenceHeader m_AV1SeqHdrCached = {};

    // §J.3.e.2.i.8 Phase 1.3 — codec profile structs kept alive at member scope
    // so VkVideoProfileListInfoKHR (used by bitstream buffer + DPB image creation)
    // can chain into them.  Populated by createVideoSession() based on m_VideoCodec.
    // Only one of m_H264/H265/AV1 is actually used; the chosen one is wired into
    // m_VideoProfile.pNext.
    VkVideoProfileInfoKHR           m_VideoProfile      = {};
    VkVideoDecodeH264ProfileInfoKHR m_H264ProfileInfo   = {};
    VkVideoDecodeH265ProfileInfoKHR m_H265ProfileInfo   = {};
    VkVideoDecodeAV1ProfileInfoKHR  m_AV1ProfileInfo    = {};
    bool                            m_VideoProfileReady = false;

    // §J.3.e.2.i.8 Phase 1.3b — DPB image pool state.  m_DpbReady gates per-frame
    // decode submission until the pool is provisioned at the actual stream
    // resolution (rounded up to a 64-pixel multiple for HEVC CTU alignment).
    //
    // §J.3.e.2.i.8 Phase 1.3d.2.b — refactored from N independent VkImage to
    // ONE VkImage with arrayLayers=kPicPoolSize: NV HEVC profile doesn't
    // expose VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR, so all
    // DPB slots must alias the same underlying VkImage.  Each slot still has
    // a unique VkImageView with its own baseArrayLayer.
    bool           m_DpbReady       = false;
    int            m_DpbAlignedW    = 0;
    int            m_DpbAlignedH    = 0;
    VkImage        m_DpbSharedImage = VK_NULL_HANDLE;
    VkDeviceMemory m_DpbSharedMem   = VK_NULL_HANDLE;
    // §J.3.e.2.i.8 Phase 1.4 — newest decoded slot index, set by submitDecodeFrame
    // and consumed by renderFrameSw (atomic for cross-thread).  -1 = no native
    // decode result yet, fall back to ffmpeg staging upload.
    std::atomic<int> m_NewestDecodedSlot{-1};
    // §J.3.e.2.i.8 Phase 1.4 proper — fence of the most recent graphics-queue
    // submit that sampled m_SwUploadImage.  Decode submit waits on this before
    // recording its own m_SwUploadImage write so the sample (graphics) finishes
    // before the next overwrite (decode).  Atomic because set on render thread,
    // read on parser/decode thread.
    //
    // §J.3.e.2.i.8 Phase 1.5c — DEPRECATED.  Cross-thread fence access raced
    // with render-thread fence reset (validation v1.3.284:
    // VUID-vkResetFences-pFences-01123 + VUID-vkBeginCommandBuffer-cmdBuf-00049
    // chains into VK_ERROR_DEVICE_LOST after ~12 seconds in ONLY mode).  Replaced
    // by m_GfxTimelineSem below (timeline sems support concurrent multi-thread
    // wait without reset).  Field kept VK_NULL_HANDLE for now until migration
    // confirmed clean.
    std::atomic<VkFence> m_LastGraphicsFence{VK_NULL_HANDLE};

    // §J.3.e.2.i.8 Phase 1.5c — graphics→decode timeline semaphore.
    // Replaces the racey m_LastGraphicsFence pattern: graphics submit signals
    // m_GfxTimelineSem at monotonic value N, decode submit blocks via host
    // vkWaitSemaphores(N) before recording its m_SwUploadImage write.  Timeline
    // sems are designed for concurrent multi-thread waits without state races
    // (unlike VkFence which can't be safely reset while another thread is in
    // WaitForFences).  Mirrors m_TimelineSem (decode→graphics) but in the
    // opposite direction.
    VkSemaphore           m_GfxTimelineSem    = VK_NULL_HANDLE;
    std::atomic<uint64_t> m_GfxTimelineNext   {1};   // next value to allocate
    std::atomic<uint64_t> m_LastGraphicsValue {0};   // last value signaled by graphics

    // §J.3.e.2.i.8 Phase 1.3d.2.d — single 2D_ARRAY view for video-decode
    // (NV vk_video_samples pattern).  vkCmdDecodeVideoKHR uses this view
    // with VkVideoPictureResourceInfoKHR.baseArrayLayer = slot index.
    // Per-slot 2D views (in m_PicPool[].view) remain for Phase 1.4 graphics
    // sampling (each will get its own VkSamplerYcbcrConversion).
    VkImageView    m_DpbDecodeArrayView = VK_NULL_HANDLE;
    // Per-slot active state — flipped to true after the slot has been used as
    // pSetupReferenceSlot in a successful vkCmdDecodeVideoKHR submission.
    // Drives setupSlot.slotIndex in BeginCoding (must be -1 until activated).
    bool           m_DpbSlotActive[17] = {};

    // §J.3.e.2.i.8 Phase 1.3c — decode queue + cmd pool + per-frame sync.
    //
    // Single-frame serial pattern for first cut: record → submit → wait fence →
    // reset cmd buf → repeat.  m_DecodeDoneSem signals graphics queue when
    // decode finishes (Phase 1.4 will wait on this in the render-pass submit).
    // Phase 1.3+ may upgrade to N-deep ring for pipelining.
    bool createDecodeCommandResources();
    void destroyDecodeCommandResources();
    VkQueue         m_DecodeQueue       = VK_NULL_HANDLE;
    VkCommandPool   m_DecodeCmdPool     = VK_NULL_HANDLE;
    VkCommandBuffer m_DecodeCmdBuf      = VK_NULL_HANDLE;
    VkFence         m_DecodeFence       = VK_NULL_HANDLE;
    VkSemaphore     m_DecodeDoneSem     = VK_NULL_HANDLE;
    // §J.3.e.2.i.8 Phase 1.5b — cross-queue timeline semaphore.
    // Decode submit signals monotonic value N; graphics submit waits for N
    // before sampling m_SwUploadImage.  Replaces the racey CPU-side
    // WaitForFences(m_DecodeFence) attempt that hit VUID-vkResetFences-pFences-01123
    // (renderFrameSw and submitDecodeFrame both touched the same fence).
    // §J.3.e.2.i.8 Phase 1.5c-final — device-lost flag.  ONLY mode runs
    // 24-57 sec then GPU goes into DEVICE_LOST silently (NV TDR or driver
    // bug — root cause needs RenderDoc / Nsight to identify).  Once any
    // call returns rc=-4 we set this flag; subsequent renderFrameSw /
    // submitDecodeFrame* early-return without trying any Vulkan call.
    // Stops the cascade of validation errors and prevents log spam.  User
    // sees frozen frame; restart the stream to recover (proper device
    // recreate is future work).
    std::atomic<bool>     m_DeviceLost {false};
    VkSemaphore           m_TimelineSem      = VK_NULL_HANDLE;
    std::atomic<uint64_t> m_TimelineNext     {1};   // next value to allocate
    std::atomic<uint64_t> m_LastDecodeValue  {0};   // last value signaled by decode
    bool            m_DecodeCmdReady    = false;
    // True until the very first vkCmdControlVideoCodingKHR with RESET fires
    // (driver requires session reset before first decode submit).
    bool            m_DecodeNeedsReset  = true;
    uint64_t        m_DecodeSubmitCount = 0;
    uint64_t        m_DecodeSkipCount   = 0;

    // §J.3.e.2.i.8 Phase 1.3d — record + submit one decode frame.  Called from
    // VkFrucDecodeClient::DecodePicture callback.  Returns true if submitted,
    // false if skipped (P/B references not yet supported, or pre-conditions
    // unmet).  forward decl avoids dragging nvvideoparser headers into vkfruc.h.
    //
    // Phase 3b.2a — submitDecodeFrame is a thin codec dispatcher; the actual
    // recording lives in submitDecodeFrameH265 / submitDecodeFrameAv1.  Both
    // helpers assume the universal pre-checks (DPB ready, video session live,
    // PFNs loaded) already ran in the dispatcher.
    struct VkParserPictureData_;  // alias to avoid pulling header
public:
    bool submitDecodeFrame(struct VkParserPictureData* ppd);
private:
    bool submitDecodeFrameH265(struct VkParserPictureData* ppd);
    bool submitDecodeFrameH264(struct VkParserPictureData* ppd);
    bool submitDecodeFrameAv1 (struct VkParserPictureData* ppd);

    // Decode-time PFN cache (looked up lazily on first submit).
    // Uses sync2 barrier — VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR is only
    // defined on the sync2 path; legacy VkAccessFlagBits has no VIDEO_DECODE_*.
    struct {
        PFN_vkBeginCommandBuffer       BeginCommandBuffer;
        PFN_vkEndCommandBuffer         EndCommandBuffer;
        PFN_vkResetCommandBuffer       ResetCommandBuffer;
        PFN_vkCmdPipelineBarrier2      CmdPipelineBarrier2;
        PFN_vkCmdBeginVideoCodingKHR   CmdBeginVideoCodingKHR;
        PFN_vkCmdEndVideoCodingKHR     CmdEndVideoCodingKHR;
        PFN_vkCmdControlVideoCodingKHR CmdControlVideoCodingKHR;
        PFN_vkCmdDecodeVideoKHR        CmdDecodeVideoKHR;
        PFN_vkQueueSubmit              QueueSubmit;
        PFN_vkWaitForFences            WaitForFences;
        PFN_vkResetFences              ResetFences;
        // §J.3.e.2.i.8 Phase 1.5c — host-side timeline-sem wait for gfx→decode sync.
        PFN_vkWaitSemaphores           WaitSemaphores;
    } m_DecodeRtPfn = {};
    bool m_DecodeRtPfnReady = false;
    bool loadDecodeRtPfns();

    // Phase 1.2 — native NAL intercept hook (renderer.h interface).
    bool acceptsNativeDecode() const override;
    bool isNativelyDecodingCurrentCodec() const override;
    void submitNativeDecodeUnit(const uint8_t* data, size_t len) override;

    // Phase 1.1c — NvVideoParser instance + callback handler.
    // Pimpl 完整型別在 vkfruc-decode.cpp，這裡只 forward decl + 指標.
    struct NvParserPimpl;
    NvParserPimpl* m_NvParser = nullptr;
    bool createNvVideoParser();
    void destroyNvVideoParser();
    void feedNalToNvParser(const uint8_t* data, size_t len);
    // Phase 1.1b scaffold — NAL type detection (parser comes next session).
    // Counts per NAL type accumulated; logged periodically for diagnostics.
    struct NalCounts {
        uint64_t vps = 0;
        uint64_t sps = 0;
        uint64_t pps = 0;
        uint64_t idr_slice = 0;
        uint64_t trailing_slice = 0;
        uint64_t aud = 0;     // access unit delimiter (NAL=35)
        uint64_t prefix_sei = 0;  // (NAL=39)
        uint64_t other = 0;
        uint64_t total_packets = 0;
        uint64_t total_bytes = 0;
    } m_NalCounts;
    uint64_t m_LastNalLogUs = 0;

    // §J.3.e.2.i.3.a — feature structs MUST persist for FFmpeg's lifetime
    // because vkCtx->device_features.pNext points into them.  Allocating
    // on stack in createLogicalDevice → use-after-free when FFmpeg later
    // walks the chain (NV driver crashes on NULL deref of feature state).
    VkPhysicalDeviceSynchronization2Features          m_Sync2Feat   = {};
    VkPhysicalDeviceTimelineSemaphoreFeatures         m_TimelineFeat = {};
    VkPhysicalDeviceSamplerYcbcrConversionFeatures    m_YcbcrFeat   = {};
    VkPhysicalDeviceFeatures2                         m_DevFeat2    = {};
    // §B-NVOF Phase 3c — VkPhysicalDeviceOpticalFlowFeaturesNV (extension
    // VK_NV_optical_flow). Linked into m_DevFeat2.pNext chain when
    // m_OpticalFlowQueueFamily != UINT32_MAX. Required by NV driver: nvOFInit
    // returns DEVICE_DOES_NOT_EXIST (status 3) if VkDevice was created
    // without opticalFlow=VK_TRUE in pNext chain.
    VkPhysicalDeviceOpticalFlowFeaturesNV             m_OfFeat      = {};
    static void  lockQueueStub(struct AVHWDeviceContext* ctx, uint32_t qf, uint32_t idx);
    static void  unlockQueueStub(struct AVHWDeviceContext* ctx, uint32_t qf, uint32_t idx);
    // §J.3.e.2.i.16 (v1.4.81) — Wrapping get_proc_addr for FFmpeg's hwcontext_vulkan.
    // Returns our serialised wrappers for vkQueueSubmit / 2 / 2KHR so FFmpeg's
    // decode-thread submits go through s_VkFrucQueueLock.
    static PFN_vkVoidFunction VKAPI_CALL wrappedGetInstanceProcAddr(VkInstance instance, const char* pName);

    // §J.3.e.2.i.2.b — swapchain
    VkSwapchainKHR             m_Swapchain       = VK_NULL_HANDLE;
    VkFormat                   m_SwapchainFormat = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR            m_SwapchainColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D                 m_SwapchainExtent = { 0, 0 };
    VkPresentModeKHR           m_SwapchainPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage>       m_SwapchainImages;
    std::vector<VkImageView>   m_SwapchainViews;
    // §J.3.e.2.i.8 Phase 1.5c-final — per-swapchain-image renderDone semaphore.
    // Replaces per-slot m_SlotRenderDoneSem (which raced with vkQueuePresentKHR
    // when slot cycle reused sem before present consumed prior signal →
    // VUID-vkQueueSubmit-pSignalSemaphores-00067, in turn the trigger for
    // ONLY mode's eventual DEVICE_LOST cascade).  Vulkan guarantees the same
    // swapchain image won't be re-acquired until present completes — so
    // indexing renderDone sem by image index naturally serializes its reuse
    // with present completion, no explicit sync needed.  Sized at
    // m_SwapchainImages.size() (typically 6 in ONLY mode, 4 in dual-FRUC,
    // 3 in vanilla single).
    std::vector<VkSemaphore>   m_SwapchainRenderDoneSem;

    // §J.3.e.2.i.3.b — VkSamplerYcbcrConversion + sampler + layouts.
    // The sampler must be IMMUTABLE on the descriptor binding so that
    // GLSL fragment shader sees a single combined image+sampler with
    // YCbCr→RGB conversion baked in (ports Android's ensure_ycbcr_sampler).
    VkSamplerYcbcrConversion m_YcbcrConversion = VK_NULL_HANDLE;
    VkSampler                m_YcbcrSampler    = VK_NULL_HANDLE;
    VkDescriptorSetLayout    m_DescSetLayout   = VK_NULL_HANDLE;
    VkPipelineLayout         m_GraphicsPipelineLayout = VK_NULL_HANDLE;

    // §J.3.e.2.i.3.c — render pass + framebuffer per swapchain image
    // + graphics pipeline (vertex + fragment).  Fragment shader samples
    // NV12 plane via the immutable ycbcr sampler from i.3.b.
    VkRenderPass               m_RenderPass         = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_Framebuffers;
    VkShaderModule             m_VertShaderModule   = VK_NULL_HANDLE;
    VkShaderModule             m_FragShaderModule   = VK_NULL_HANDLE;
    VkPipeline                 m_GraphicsPipeline   = VK_NULL_HANDLE;

    // §J.3.e.2.i.3.d — per-slot in-flight ring.  Mirrors Android's
    // VK_FRAMES_IN_FLIGHT pattern in moonlight-android/app/src/main/jni/
    // moonlight-core/vk_backend.c (init_in_flight_ring): N slots, each
    // with 1 cmd buffer + 2 acquireSems + 2 renderDoneSems + 1 fence.
    //
    // Two of each semaphore so §J.3.e.2.i.5 (dual-present interp + real)
    // can use the [0] pair for the interp present and the [1] pair for
    // the real-frame present without cross-pass sync hazards.  i.3.e
    // single-present uses only the [0] pair.
    // §J.3.e.2.i.8 Phase 1.5c — first attempt to bump 2→4 hit
    // VUID-vkQueueSubmit-pSignalSemaphores-00067 within 10s because per-slot
    // m_SlotRenderDoneSem was being signaled before the previous wait
    // consumed it.  Reverted to 2.
    //
    // §J.3.e.2.i.8 Phase 1.5c-final shipped per-swapchain-image renderDone
    // sems (m_SwapchainRenderDoneSem, indexed by image idx returned by
    // vkAcquireNextImageKHR).  DUAL/TRIPLE present + ONLY mode now use those
    // for present wait; Vulkan swapchain reuse rule guarantees image idx X
    // won't re-acquire until present consumed sem[X], so sem reuse is
    // serialized.  This was the prerequisite the 1.5c attempt was missing.
    //
    // §J.3.e.2.i.9 (2026-05-09) — ring count bumped 2→4 to fix the post-v1.4.0
    // 90fps server frame-latency issue.  Path β + native RIFE + 4Y.7 fusion +
    // β.5.2 bicubic in v1.4.0 default chain pushed compute slot lifecycle
    // ~18ms → ~28ms (decode + chain + 2× present @ 180Hz).  Throughput math
    // assumed CPU pipelining — but Vulkan single-graphics-queue cmd buffers
    // execute serially on GPU regardless of slot count.  More slots only let
    // CPU prep ahead, NOT increase GPU throughput.
    //
    // §J.3.e.2.i.10e Round 5 (2026-05-09) — REVERT 4→2.  Live-trace root cause
    // of vulkan + FRUC ON's 80-100ms decodeMeanMs (vs vulkan + FRUC OFF
    // 0.3ms): each slot pins one AVFrame for the FULL chain duration
    // (~20ms) until vkf->sem[0] @ V+1 signals at cmd buffer execution end.
    // FFmpeg's hwcontext_vulkan pool gates new decode allocations on
    // sem signal; with N slots × 20ms hold, decoder waits proportionally.
    // 4 slots → 80ms hold cycle → matches observed decodeMeanMs.  Going
    // back to 2 → 40ms hold cycle, still bad but ½ the latency.  Real fix
    // (Path D: signal sem mid-chain via two-submit pattern) deferred until
    // render-pass refactor lets fragment shader sample our RGB buffer
    // instead of vkf->img[0] directly.
    // (kFrucFramesInFlight declaration hoisted to ~L251 to satisfy
    //  forward-reference rules — see comment there.)

    // §J.3.e.2.i.22 (v1.4.84) — 動態 TRIPLE/DUAL 降階狀態.
    // 偵測 chain mean > 5ms 連續 30 幀 → 自動降 DUAL (省 1 個 warp dispatch +
    // 1 個 swapchain image acquire); chain mean < 3ms 連續 60 幀 → 升回 TRIPLE.
    // hysteresis 避免抖動.  Env VIPLE_VKFRUC_DYNAMIC_TIER=0 完全關閉自動降階.
    std::atomic<bool> m_DynamicDualDowngrade{false};
    static constexpr int kChainRingSize = 60;
    double             m_ChainMeanMsRing[kChainRingSize] = {};
    int                m_ChainMeanMsRingIdx     = 0;
    int                m_ChainMeanMsRingFilled  = 0;
    int                m_FramesAboveThreshold   = 0;
    int                m_FramesBelowThreshold   = 0;
    // v1.4.155 §R2-ε-1: latency-driven tier transition counters.
    // 跟 m_FramesAbove/BelowThreshold 不同來源 (那兩個是 TRIPLE/DUAL 用 chain
    // mean > 5ms/< 3ms 判斷, 跟 tier 升降階是 orthogonal).
    int                m_TierLatencyHighFrames  = 0;
    int                m_TierLatencyLowFrames   = 0;
    RifeTierPolicy::Judge m_RifeJudge;                // §RIFE-TIER-BLIND：RIFE 太慢的整場判定（暖機、連續兩個視窗）
    bool               m_RifeTripleFallbackTried = false;  // §RIFE-TIER-BLIND：三倍補幀太慢時已經先退過一次兩倍
    bool               m_RifeJudgedTriple       = false;  // §RIFE-TIER-BLIND：上一幀判定時是不是三倍補幀（變了就重量）

    // §J.3.e.2.i.41 (v1.4.105) — chain_level autotier 二次降階.
    // 純 TRIPLE→DUAL (v1.4.84) 在 1080p60 高動 game content 下不夠救;
    // chain compute 本身要降才能跟上 server rate. 偵測 DUAL 期間 mean
    // > 8ms 連 30 幀 → effective level 由 s_FrucLevel 上限往下掉
    // (3→2→1, 卸 Phase B 4×4 ME / bidirectional ME). 反向: mean
    // < 2.5ms 連 60 幀升回, 直到回到 s_FrucLevel.
    // sentinel -1: 第一個 chain frame 時從 env var s_FrucLevel 初始化.
    std::atomic<int>   m_EffectiveChainLevel{-1};
    int                m_InitialChainLevel              = -1;
    int                m_FramesAboveChainLevelThresh    = 0;
    int                m_FramesBelowChainLevelThresh    = 0;

    // §J.3.e.2.i.42 (v1.4.106) — anti-thrashing cool-down (shared 跨
    // TRIPLE↔DUAL 與 chain_level 兩 loop). 任何 downgrade 後 stamp
    // m_LastDowngradeTime; 所有 upgrade 加 (now - stamp) >= cooldownMs
    // guard. 兩 loop 因果關聯 (chain_level 只在 DUAL 期間 active),
    // shared timer 防止「chain recovered → 立刻 TRIPLE→DUAL 又 trigger」
    // ping-pong. epoch default 代表「never downgraded」, 首次 upgrade
    // (now - epoch ≈ years) 自然 > cooldown 不被 block. steady_clock
    // 跨平台 monotonic, 不需 sleep/resume defensive.
    // True-idle bypass: mean<1ms 連 600 frame (10s 真 desktop idle)
    // 跳過 cool-down 直接 upgrade, 避免 alt-tab 桌面 30s 才恢復的呆滯感.
    std::chrono::steady_clock::time_point m_LastDowngradeTime{};
    int                m_FramesBelowIdleThreshold       = 0;

    // §J.3.e.2.i.45 (v1.4.109) — handoff-aware sync fallback.
    // §J.3.e.2.i.56 (v1.4.121) — REDESIGNED: 原 handoff metric (cmpWait - cmpDur)
    // 把 swapchain acquire wait + vsync wait 算進去, 在 fast-chain GPU + 60Hz
    // display 條件下 handoff 自然=14-15ms (vsync wait dominate), autotier 誤判
    // 為 cross-QF 慢, 不停 ASYNC↔SYNC 抖. 改用 chainBusy = partA + cmpDur +
    // partC (pure GPU active 不含任何 wait/cross-QF/vsync), 跟 server frame
    // budget (1000/m_StreamFps) 比, 超過 72% 才視為 chain 太重 → SYNC fallback.
    // 通用條件:
    //   - chainBusy 是「實際 GPU 用了多少時間做 chain」, 跟 GPU 廠商 / 模型無關
    //   - TRIPLE 自然有更高 partC (3 render passes), 同 threshold 帶 head-room
    //   - server fps 動態套用: 60fps→12ms, 30fps→24ms, 90fps→8ms, 120fps→6ms
    //   - SW path / HW chain async / single-cmd 都 sum ts[1]-ts[0]+ts[3]-ts[2]+
    //     ts[5]-ts[4] 同公式, 三 path 通用
    // 共用 m_LastDowngradeTime cool-down (v1.4.106): demote 後等 30s 才試
    // re-enable. Member 名稱 m_HandoffMsRing 保留以減少 churn, 但語意是 chainBusy.
    std::atomic<bool>  m_FrucChainAsyncTempDisabled{false};
    double             m_HandoffMsRing[kChainRingSize] = {};  // v1.4.121: stores chainBusy ms
    int                m_HandoffMsRingIdx              = 0;
    int                m_HandoffMsRingFilled           = 0;
    int                m_FramesAboveHandoffThresh      = 0;
    // §J.3.e.2.i.56 (v1.4.121) — server stream fps for chainBusy threshold.
    // populated at init() from params->frameRate. Default 60 (safe for first
    // frames before init runs, just slightly conservative threshold).
    // VipleStream: §S.8 std::atomic to fix race between decoder-thread init()
    // write and renderer-thread reads in runAutotierTransition() / frame
    // budget calculations. Plain int was UB on dual-core reads, and a torn
    // read of 0 would divide-by-zero in `1000.0 / m_StreamFps`.
    std::atomic<int>   m_StreamFps {60};

    // §J.3.e.2.i.57 (v1.4.122) — adaptive latency-aware frame drop throttle.
    // 偵測 max(decodeMeanMs, chain_mean) 過某 threshold 時, 每 N 幀主動 skip
    // chain (decoder 仍 pull, FRUC chain 跳, present 維持上一幀). 預防 v1.4.115
    // 觀察到的「decode latency 緩慢爬到 200ms 後 server-side 突然 drop 17 frame」
    // 那個 burst pattern, 換成 smooth 1/N drop rate.
    // 5 階梯 (latencyMs → drop every N frames):
    //    <40ms      → N=0 (no drop)
    //    40-60ms    → N=120 (~0.83% drop)
    //    60-100ms   → N=60  (~1.67% drop)
    //    100-140ms  → N=30  (~3.33% drop)
    //    140-180ms  → N=20  (5.00% drop)
    //    >180ms     → N=10  (10.00% drop)
    // Recovery hysteresis: 進入較重 step 後, 5 秒內不降回較輕 step (避免在邊界
    // 抖動). 從輕 step 升重 step 沒有 hold (對 latency spike 立刻反應).
    // Step 0 = no drop, 1..5 = above ladders. m_LatencyThrottleStepEnteredMs
    // 記錄當前 step 何時進入, 用來判斷 hold 期是否結束.
    int                m_LatencyThrottleStep            = 0;
    int64_t            m_LatencyThrottleStepEnteredMs   = 0;
    // §Q.3 (v1.5.200)：第一次 throttle 評估的時間戳（startup grace 用）。
    // -1 = 尚未評估過；新 renderer 物件 = 每次連線重新計時。
    int64_t            m_ThrottleStartMs                = -1;
    uint32_t           m_LatencyThrottleCounter         = 0;
    std::atomic<uint64_t> m_LatencyThrottleDroppedCount {0};
    // §J.3.e.2.i.59 (v1.4.126) — latency slope tracking for predictive boost.
    // 8-entry ring + current index. Per frame: write latency, advance index,
    // compute (latency_now - latency_ring[idx_8_ago]) / 8 = slope per frame.
    // Used in computeLatencyThrottleDrop() to boost target step under fast rise.
    // 8-frame window ≈ 130ms @ 60fps - 短到能 catch 真實 spike, 長到 avoid 抖動.
    // 模仿 s_DecodeLatencyRingMs[8] (ffmpeg.cpp:2580+) pattern. Cost: 1 store +
    // 1 subtract + 1 compare/frame ≈ 5ns 可忽略.
    double             m_LatencyHistMs[8]               = {};
    uint32_t           m_LatencyHistIdx                 = 0;
    bool               m_LatencyHistFilled              = false;
    // PROF accumulator: log 每 60s window latency throttle state. Atomic 因為
    // throttle counter inc 在 render thread, PROF flush 在不同處 (相同 thread
    // 實際上, 但保險用 atomic).
    bool computeLatencyThrottleDrop();  // 在 renderFrame top 叫. true=skip chain.

    // §J.3.e.2.i.60 (v1.4.127) — unified Vulkan FRUC autotier.
    // 7 tiers (DISABLED..T5). 取代 v1.4.121 之前 4 條獨立 autotier 分支
    // (DUAL↔TRIPLE, chain_lv 1-3, ASYNC↔SYNC, NVOF demote) — 改成單一 ladder.
    // Tier 決定 4 個 feature axis: NVOF on/off, chain_lv 1-3, ASYNC/SYNC,
    // RIFE on/off+dim. TRIPLE/DUAL 仍是 orthogonal axis (chain_mean 觸發).
    // §J.3.e.2.i.60 (v1.4.132) — redesigned tier hierarchy to avoid death spiral.
    // v1.4.131 had T3→T2 dropping NVOF on chainBusy>14ms, but removing NVOF makes
    // chain HEAVIER (falls back to GPU compute block-match ME, 80ms+ cmpDur).
    // New T2: NVOF + chain_lv 1 (lightest NVOF tier). NVOF stays unless SDK fails.
    enum class VkFrucTier : int {
        DISABLED = -1,  // FRUC off, pass-through decode+present (no chain, no FRUC)
        T0       =  0,  // last-resort: SYNC chain, chain_lv 1, no NVOF, no RIFE
        T1       =  1,  // ASYNC, chain_lv 2, no NVOF, no RIFE (for non-NVOF BALANCED)
        T2       =  2,  // ASYNC, chain_lv 1, NVOF, no RIFE (lightest NVOF tier)
        T3       =  3,  // ASYNC, chain_lv 2, NVOF, RIFE dim=128
        T4       =  4,  // ASYNC, chain_lv 3, NVOF, RIFE dim=128
        T5       =  5,  // ASYNC, chain_lv 3, NVOF, RIFE dim=256
    };
    struct VkFrucTierConfig {
        bool useNvOf;
        bool useAsync;
        int  chainLevel;   // 1, 2, or 3; 0 for DISABLED
        bool useRife;
        int  rifeInferDim; // 128 or 256; 0 if useRife=false
    };
    static VkFrucTierConfig tierConfig(VkFrucTier t);  // pure lookup, no side effect

    // Runtime tier state. Atomic because render thread reads + autotier
    // transition (also render thread) writes; defensive against future
    // cross-thread access (e.g., UI changes pause toggle).
    std::atomic<int>   m_CurrentTier   { (int)VkFrucTier::DISABLED };
    int                m_TierCap       = (int)VkFrucTier::DISABLED;  // max achievable by GPU
    int64_t            m_TierEnteredMs = 0;                          // current tier 何時進入
    int64_t            m_AutotierStartMs = 0;  // §R2-ζ-3b: autotier 首次啟動時刻 (startup grace 基準)
    // T0 → T-1 trigger: 60s 滾動視窗內進 T0 >= 3 次 → 結構性跑不動 FRUC.
    int64_t            m_T0EnterTimes[3]       = {0, 0, 0};
    int                m_T0EnterIdx            = 0;
    // T-1 hold: 進入 T-1 後 5 分鐘 hold, 之後重試 cap.
    int64_t            m_TierDisabledEnteredMs = 0;

    // Decide initial tier cap from GPU caps + detected tier + queue family.
    // Called once at session init, sets m_TierCap. Runtime autotier 從 cap 開始.
    int  detectInitialTierCap();
    // §RIFE-TIER-BLIND：無光流佇列或環境變數關掉光流，給 tier cap 與 RIFE 推論尺寸共用
    bool noOpticalFlow() const;
    // §RIFE-TIER-BLIND：單一 cmd 與 phase2BActive 非同步路徑共用，寫入 chain ring 與效能資訊
    void recordChainSampleMs(double chainMs, bool reportToOverlay);
    // Autotier transition decision: 每 frame 末叫 (在 chain measurement block).
    // 讀 chain_mean / chainBusy / NVOF fails, 比對 thresholds + hysteresis,
    // update m_CurrentTier. 取代既有 4 條 autotier 分支.
    void runAutotierTransition();
    // §J.3.e.2.i.60 (v1.4.127) — combined FRUC-disabled gate. true iff
    // m_FRUCPaused OR current tier == DISABLED. 取代既有 m_FRUCPaused.load()
    // 散落 check, 集中讓 T-1 跟 user Ctrl+Alt+Shift+F pause 同邏輯走 fallback.
    bool isFrucEffectivelyDisabled() const {
        return m_FRUCPaused.load(std::memory_order_relaxed)
            || m_CurrentTier.load(std::memory_order_relaxed) == (int)VkFrucTier::DISABLED;
    }

    // PROF accumulator: 60s window tier transition counts.
    std::atomic<uint64_t> m_TierTransitionCount {0};

    // §B-DUMP 2026-05-07 — diagnostic frame dump for visual real-vs-interp
    // comparison.  Triggered by VIPLE_VKFRUC_DUMP_DIR=path; copies real /
    // interp_1 / interp_2 RGB compute buffers into host-visible staging
    // (per-slot ring), then memcpy to writer thread queue post slot-fence-
    // wait.  Single writer thread converts fp32 → uint8 RGBA → PNG offline
    // — render thread sees only ~3 cmdCopyBuffer ops + 1 memcpy per dump
    // frame, no fence wait beyond existing slot reuse, no PNG compression
    // on render thread.  Zero overhead when env var unset.
    bool           m_DumpEnabled        = false;
    std::string    m_DumpDir;
    int            m_DumpFramesTotal    = 10;     // server frames to dump (~0.17s @ 60fps)
    int64_t        m_DumpDelayMs        = 10000;  // warmup before capture starts
    static constexpr size_t kDumpQueueCap = 30;   // backpressure: skip when queue full
    int64_t        m_DumpSessionStartMs = 0;
    int            m_DumpFramesQueued   = 0;      // server frames cmdCopyBuffer-ed so far
    int            m_DumpFramesWritten  = 0;      // PNGs flushed by writer thread
    // Monotonic display-order counter for flat naming `frame_NNNN_<label>.bmp`
    // (matches D3D11 dump layout — single dir, suffix distinguishes real vs
    // interp).  Only advances when the whole frame's set of jobs (DUAL: 1
    // interp + 1 real; TRIPLE: 2 interp + 1 real) fits into the writer
    // queue and is committed atomically; on drop the counter stays put so
    // file indices stay dense + alternation parity (even=interp / odd=real
    // for DUAL after the first real) is preserved for analyzer downstream.
    int            m_DumpDisplayCounter = 0;
    bool           m_DumpDoneLogged     = false;
    // 3 src × kFrucFramesInFlight slots = 6 staging buffers (per-slot ring
    // matches existing chain rotation; slot S's staging stable when fence S
    // signaled = at next reuse of slot S).  Sized for full source RGB fp32
    // (1920×1080×3×4 ≈ 25 MB each at 1080p).
    VkBuffer       m_DumpStagingReal[kFrucFramesInFlight]      = {};
    VkDeviceMemory m_DumpStagingRealMem[kFrucFramesInFlight]   = {};
    VkBuffer       m_DumpStagingInterp1[kFrucFramesInFlight]   = {};
    VkDeviceMemory m_DumpStagingInterp1Mem[kFrucFramesInFlight] = {};
    VkBuffer       m_DumpStagingInterp2[kFrucFramesInFlight]   = {};
    VkDeviceMemory m_DumpStagingInterp2Mem[kFrucFramesInFlight] = {};
    void*          m_DumpStagingRealMap[kFrucFramesInFlight]    = {};
    void*          m_DumpStagingInterp1Map[kFrucFramesInFlight] = {};
    void*          m_DumpStagingInterp2Map[kFrucFramesInFlight] = {};
    VkDeviceSize   m_DumpStagingSize    = 0;
    // §B-DUMP MV — also capture m_FrucMvFilteredBuf (mvW*mvH*2*int = ~256KB
    // for 1080p) to diagnose whether ME produces real motion vectors.  If
    // this buffer is all zeros, the issue is in ME or median; if it has
    // real motion data, the bug is in warp.
    VkBuffer       m_DumpStagingMv[kFrucFramesInFlight]    = {};
    VkDeviceMemory m_DumpStagingMvMem[kFrucFramesInFlight] = {};
    void*          m_DumpStagingMvMap[kFrucFramesInFlight] = {};
    VkDeviceSize   m_DumpStagingMvSize  = 0;
    // Per-slot record: which server frame index used this slot, and whether
    // it was a triple frame (so memcpy reads 3 stagings vs 2 vs 1).
    struct DumpSlotRec {
        int  serverFrameIdx;  // -1 = no pending dump
        bool wasTriple;
    };
    DumpSlotRec    m_DumpSlotRec[kFrucFramesInFlight] = { {-1, false}, {-1, false} };
    bool           m_DumpStarted        = false;  // captured first frame this run
    int            m_DumpCleanupExtra   = 0;      // post-capture frames to drain ring (= kFrucFramesInFlight)
    // Writer thread: PNG conversion + disk write off render thread.
    struct DumpJob {
        std::vector<uint8_t> rgba;     // pre-converted uint8 RGBA, ready for stbi_write_png
        uint32_t width = 0, height = 0;
        std::string path;
    };
    std::thread                  m_DumpWriterThread;
    std::mutex                   m_DumpQueueMutex;
    std::condition_variable      m_DumpQueueCv;
    std::queue<DumpJob>          m_DumpQueue;
    std::atomic<bool>            m_DumpWriterStop{false};
    bool initFrameDump();
    void teardownFrameDump();
    // Called at slot fence-wait reuse point (both renderFrame + renderFrameSw).
    // If a dump record is pending for this slot, converts fp32 → uint8 RGBA
    // (read from host-visible coherent staging) and pushes 2-3 DumpJobs to
    // writer thread queue.  Resets slot record to -1.  Cheap when no record
    // pending.  zero-cost when m_DumpEnabled == false.
    void flushDumpSlotIfPending(uint32_t slotIdx);
    // Helper: convert fp32 planar RGB (W*H*3 fp32, byte order [R-plane,
    // G-plane, B-plane]) to uint8 RGBA (W*H*4 packed).  Caller-allocates
    // dst (size W*H*4).  Used both by render-thread memcpy step (small)
    // and worker thread (PNG encode).  Inline-able.
    static void planarFp32RgbToUint8Rgba(const float* src, uint8_t* dst,
                                          uint32_t w, uint32_t h);

    VkCommandPool   m_CmdPool                = VK_NULL_HANDLE;
    VkCommandBuffer m_SlotCmdBuf[kFrucFramesInFlight]            = {};
    // §B2 2026-05-06 — TRIPLE 60→180 needs 3 acquire sems per slot (interp 1/3 +
    // interp 2/3 + real). Slot [0]/[1] used in DUAL; [2] only used when TRIPLE.
    VkSemaphore     m_SlotAcquireSem[kFrucFramesInFlight][3]     = {};
    // §REVIEW-1213 H20：雙張／三張 acquire 時前面成功、後面失敗，已取得的 image 永遠不會 present
    // （swapchain 少一張），對應的 acquire semaphore 也停在 signaled，同 slot 下一次 acquire 違反
    // VUID-vkAcquireNextImageKHR-semaphore-01286。這支 renderer 沒有重建 swapchain 的路徑，改成
    // 推一次 SDL_RENDER_DEVICE_RESET 整個重建；在那之前所有 acquire 都跳過，不再碰這組 semaphore。
    // §SWAPCHAIN-WATCH：第一張就拿不到、或 present 回報失效而視窗大小沒變時，也由這裡決定何時重建。
    SwapchainWatch::Watch m_SwapchainWatch;
    uint64_t        m_AcquireErrors = 0;  // 不是 swapchain 失效的 acquire 失敗次數（log 限流用，只在繪製執行緒）
    void abandonSwapchainAfterPartialAcquire(const char* where, int vr);
    // 第一張 acquire 就失敗（還沒拿到任何 image）
    void noteAcquireFailure(const char* where, VkResult vr);
    // 每幀最後一次 vkQueuePresentKHR 的結果
    void notePresentResult(const char* where, VkResult vr);
    // 這一幀不能再用這個 swapchain 就回 true（等 session 重建，順便看現在能不能請求）
    bool swapchainUnusable();
    void checkSwapchainFailure(const char* where, int vr);
    bool isSurfaceHidden() const;
    VkSemaphore     m_SlotRenderDoneSem[kFrucFramesInFlight][2]  = {};
    VkFence         m_SlotInFlightFence[kFrucFramesInFlight]     = {};
    // §K.3 — per-slot VAAPI import cache，在下次同 slot fence wait 後釋放。
#if defined(HAVE_LIBVA) && !defined(Q_OS_WIN32)
    VAAPISlotImport m_VAAPISlotImport[kFrucFramesInFlight] = {};
#endif
    uint32_t        m_CurrentSlot            = 0;

    // §J.3.e.2.i.10 (2026-05-09) Phase 2A — async-compute queue per-slot
    // resources.  See header-top comment near m_ComputeQueueFamily.
    // Empty / VK_NULL_HANDLE when no dedicated compute QF is available
    // on the picked physical device (caller falls back to graphics queue).
    VkCommandPool   m_ComputeCmdPool                              = VK_NULL_HANDLE;
    VkCommandBuffer m_ComputeCmdBuf[kFrucFramesInFlight]          = {};
    VkSemaphore     m_ComputeTimelineSem                          = VK_NULL_HANDLE;
    uint64_t        m_ComputeTimelineValue                        = 0;

    // §J.3.e.2.i.10 Phase 2B (v1.4.54) — opt-in env var gate.
    // VIPLE_RIFE_VK_ASYNC_COMPUTE=1 enables the Phase 2B compute-queue
    // submit path.  Default 0 keeps the single-queue (graphics-only) path
    // unchanged, matching v1.4.53 behaviour.  Phase 2B wiring across
    // multiple commits (v1.4.55+) will gate its runtime branching on
    //   (m_AsyncComputeRequested && m_AsyncComputeAvailable)
    // where m_AsyncComputeAvailable = Phase 2A infra fully READY
    // (m_ComputeQueue != NULL && m_ComputeCmdPool != NULL &&
    // m_ComputeTimelineSem != NULL).
    bool            m_AsyncComputeRequested                       = false;
    bool            m_AsyncComputeAvailable                       = false;

    // §J.3.e.2.i.25 (v1.4.87) — FRUC chain async compute gate.
    // 跟 RIFE 路徑的 m_AsyncCompute* 分開: RIFE 是 inference 在 compute queue,
    // FRUC chain 是 ME/median/warp 在 compute queue.  兩 path 互斥
    // (m_RifeNativeReady=true 走 RIFE, false 走 FRUC), 所以兩 gate 可共用
    // 底層 m_ComputeQueue + m_ComputeCmdBuf 但用獨立 enable flag.
    // VIPLE_VKFRUC_FRUC_ASYNC=1 啟用; 預設 0 (v1.4.86 行為).
    bool            m_FrucChainAsyncRequested                     = false;
    bool            m_FrucChainAsyncAvailable                     = false;

    // §J.3.e.2.i.10 Phase 2B step 2-4 (v1.4.55) — per-slot pre/post
    // graphics cmd buffers + timeline-sem counter.  Used by the 3-submit
    // chain wiring landed in v1.4.56+:
    //   m_SlotPreCmdBuf : graphics cmd recording nv12rgb + bilinear-DOWN,
    //                     last submit before compute hands off to RIFE.
    //                     Signals m_ComputeTimelineSem @ V.
    //   m_SlotPostCmdBuf: graphics cmd recording bilinear-UP + native warp
    //                     + render-pass + present.  Waits compute @ V+1.
    //   m_ComputeCmdBuf  (Phase 2A) carries RIFE inference dispatches in
    //                     between, waits V and signals V+1.
    // Allocated from m_CmdPool (graphics QF) so they share lifecycle with
    // m_SlotCmdBuf.  VK_NULL_HANDLE when async-compute infra unavailable
    // (single-QF GPUs, alloc failure, etc.) — async path falls back to
    // single-submit on graphics queue at the gate.
    VkCommandBuffer m_SlotPreCmdBuf[kFrucFramesInFlight]          = {};
    VkCommandBuffer m_SlotPostCmdBuf[kFrucFramesInFlight]         = {};

    // §J.3.e.2.i.10 Phase 2B (v1.4.55) — monotonic counter for the
    // m_ComputeTimelineSem chain.  Each DUAL frame consumes 2 values
    // (V → V+1); TRIPLE still 2 (both inferences share one cmpCmd, one
    // signal value at the end).  atomic so kFrucFramesInFlight=2 slots
    // don't race incrementing under back-to-back renderFrame calls.
    std::atomic<uint64_t> m_AsyncComputeNext                      {1};

    // §J.3.e.2.i.10f (2026-05-09) Path D — early AVFrame release.
    // Splits renderFrame into two submits on the graphics queue:
    //   submit 1 (m_SlotCopyCmdBuf): cmdCopyImageToBuffer (vkf->img[0] →
    //     m_SwFrucNv12Buf) + optional NvOf cmdCopyImage + acquire/release
    //     barriers.  Signals vkf->sem[0] @ V+1 here (instead of at end of
    //     full chain) so FFmpeg's hwcontext_vulkan pool can reuse the
    //     image after just the ~100us copy completes, not after the full
    //     ~20ms chain.  Also signals m_CopyDoneSem so submit 2 can wait.
    //   submit 2 (m_SlotCmdBuf, unchanged): nv12rgb compute + ME +
    //     median + RIFE + warp + 2-3 render passes + presents.  Waits
    //     m_CopyDoneSem and the swapchain acquire sems.  No vkf->img[0]
    //     access (DUAL+FRUC default uses m_FrucCurrRgbBuf via
    //     m_RealCurrRgbDescSet for real-frame display per
    //     VIPLE_VKFRUC_REAL_USE_CRGB code path).
    // Used only when (useCrgbForReal && dualPresentThisFrame) — single-
    // present mode keeps original ycbcr-sampler path that needs vkf
    // alive throughout cmd buffer.
    VkCommandBuffer m_SlotCopyCmdBuf[kFrucFramesInFlight]         = {};
    VkSemaphore     m_CopyDoneSem                                 = VK_NULL_HANDLE;
    std::atomic<uint64_t> m_CopyDoneNext                          {1};
    bool            m_RingInitialized        = false;

    // §J.3.e.2.i.3.e — descriptor pool + per-slot descriptor sets that
    // reference the AVVkFrame.img[0] image view of the frame currently
    // being rendered in that slot.  We allocate one set per ring slot;
    // each renderFrame() updates the slot's set with the new image view.
    //
    // Per-slot pending image view: AVVkFrame.img[0]'s VkImageView is
    // created fresh each frame (different AVFrame each call).  We can't
    // destroy it immediately because GPU is still reading from it after
    // submit — instead, the slot's "pending view" is destroyed on the
    // *next* iteration of that slot, after vkWaitForFences confirms the
    // previous frame has finished.
    bool createDescriptorPool();
    void destroyDescriptorPool();
    VkDescriptorPool m_DescPool                                  = VK_NULL_HANDLE;
    VkDescriptorSet  m_SlotDescSet[kFrucFramesInFlight]          = {};
    VkImageView      m_SlotPendingView[kFrucFramesInFlight]      = {};

    // §J.3.e.2.i.3.e — render-time PFNs cached at init for the hot path.
    // renderFrame() runs at ~60-120 fps; resolving these every call via
    // vkGetDeviceProcAddr would burn cycles on PFN lookup.  Cached once
    // by initialize() after device creation, used by renderFrame().
    struct {
        PFN_vkAcquireNextImageKHR    AcquireNextImageKHR;
        PFN_vkQueuePresentKHR        QueuePresentKHR;
        PFN_vkQueueSubmit            QueueSubmit;
        PFN_vkBeginCommandBuffer     BeginCommandBuffer;
        PFN_vkEndCommandBuffer       EndCommandBuffer;
        PFN_vkResetCommandBuffer     ResetCommandBuffer;
        PFN_vkCmdPipelineBarrier     CmdPipelineBarrier;
        PFN_vkCmdBeginRenderPass     CmdBeginRenderPass;
        PFN_vkCmdEndRenderPass       CmdEndRenderPass;
        PFN_vkCmdBindPipeline        CmdBindPipeline;
        PFN_vkCmdBindDescriptorSets  CmdBindDescriptorSets;
        PFN_vkCmdDraw                CmdDraw;
        PFN_vkWaitForFences          WaitForFences;
        PFN_vkResetFences            ResetFences;
        PFN_vkUpdateDescriptorSets   UpdateDescriptorSets;
        PFN_vkCreateImageView        CreateImageView;
        PFN_vkDestroyImageView       DestroyImageView;
        // §J.3.e.2.i.3.e-SW additions (only used when m_SwMode):
        PFN_vkCmdCopyBufferToImage   CmdCopyBufferToImage;
        // §J.3.e.2.i.8 Phase 2.5 — image→buffer copy for FRUC native NV12 mirror.
        PFN_vkCmdCopyImageToBuffer   CmdCopyImageToBuffer;
    } m_RtPfn = {};
    bool loadRenderTimePfns();

    // §J.3.e.2.i.3+ — populated by later sub-phases:
    //   • Compute pipeline (motionest / median / warp) re-using §J.3.e.2.h.a shaders (i.4)
    //   • Dual-present second-pass cmd record + present (i.5)

    // §J.3.e.2.i.3.e-SW — software-decode upload path resources.
    // VIPLE_VKFRUC_SW=1 opts in.  Validates VkFrucRenderer's graphics +
    // swapchain pipeline in isolation from FFmpeg-Vulkan hwcontext (which
    // crashes on first frame; see docs/J.3.e.2.i_vulkan_native_renderer.md
    // known-broken section).
    bool             m_SwMode             = false;
    int              m_SwImageWidth       = 0;
    int              m_SwImageHeight      = 0;
    // Staging buffer is logically 2 (kFrucFramesInFlight) frames worth of
    // NV12 data, partitioned into back-to-back regions so per-frame CPU memcpy
    // can overlap with the previous frame's GPU upload (vkCmdCopyBufferToImage).
    // Slot rotation gates writes via the per-slot in-flight fence — when slot N
    // is rewritten, slot N's previous GPU upload has already retired.  When
    // FRUC compute is active (m_FrucMode), we always write to slot 0 so the
    // FRUC NV12-RGB descriptor set's hard-coded {Y@0, UV@W*H} layout still
    // refers to the freshest data (FRUC compute path never benefits from
    // async upload but stays semantically identical to pre-async behavior).
    VkBuffer         m_SwStagingBuffer    = VK_NULL_HANDLE;
    VkDeviceMemory   m_SwStagingMem       = VK_NULL_HANDLE;
    void*            m_SwStagingMapped    = nullptr;
    size_t           m_SwStagingSize      = 0;  // total: kFrucFramesInFlight × per-slot
    size_t           m_SwStagingPerSlot   = 0;  // single frame's NV12 = W*H*3/2
    VkImage          m_SwUploadImage      = VK_NULL_HANDLE;
    VkDeviceMemory   m_SwUploadImageMem   = VK_NULL_HANDLE;
    VkImageView      m_SwUploadView       = VK_NULL_HANDLE;
    // §REVIEW-1215 R065：不修——解碼執行緒與繪製執行緒都讀寫這個旗標而沒有同步。只改成 atomic 補不了
    // 「先發佈 timeline 值、後設旗標」的順序問題；要改的是 vkfruc.cpp 與 vkfruc-decode.cpp 兩邊的 layout 交接，
    // 得在有原生解碼的顯卡上跑驗證層確認。
    bool             m_SwImageLayoutInited = false;  // true after first transition
    // §J.3.e.2.i.8 Phase 2.5 — per-slot gpu-only NV12 buffer that mirrors
    // m_SwUploadImage for FRUC compute consumption when native VK decode is
    // active.  We avoid teaching the FRUC NV12→RGB compute shader to read
    // sampled images by copying the decoded NV12 bytes via vkCmdCopyImageToBuffer
    // at the start of renderFrameSw's cmd buffer; FRUC binding 0 then points
    // to this buffer (via m_FrucNv12RgbDescSetNative[slot]) instead of
    // m_SwStagingBuffer.  Removes the source asymmetry that caused 3-4 Hz
    // blur/sharp flicker in v1.3.275.
    //
    // PER-SLOT (kFrucFramesInFlight = 2): each frame slot owns its own buffer
    // and matching descriptor set so consecutive frames don't WAW-race on a
    // shared buffer across submissions (no implicit memory barrier between
    // separate vkQueueSubmit calls on the graphics queue).  The slot fence
    // (m_SlotInFlightFence[slot]) waited at the start of renderFrameSw
    // ensures the previous use of slot N has completed before slot N reuses
    // m_SwFrucNv12Buf[N].
    //
    // v1.3.277 REVERTED to single buffer — per-slot caused reliable
    // VK_ERROR_DEVICE_LOST after ~1380 frames on NV 596.84 + RTX 3060.
    // v1.3.276 single-buffer ran 2940+ frames stable (with theoretical WAW
    // race manifesting as "occasional blur" but no crash).  Keeping
    // single-buffer trade-off until we can root-cause the per-slot crash
    // (likely descriptor set / buffer interaction with NV driver).
    // §REVIEW-1215 R068：不修——兩個 slot 共用這一顆是上面寫明的取捨：改回每個 slot 一顆曾在實機上穩定重現
    // VK_ERROR_DEVICE_LOST，根因沒找到之前不能改；共用的後果是偶爾一張補幀偏糊，不會當掉。
    VkBuffer         m_SwFrucNv12Buf      = VK_NULL_HANDLE;
    VkDeviceMemory   m_SwFrucNv12BufMem   = VK_NULL_HANDLE;

    // §J.3.e.2.i.4.2 / §J.3.e.2.i.5 — interp graphics pipeline + dual-present.
    // Second graphics pipeline displays m_FrucInterpRgbBuf via fragment
    // shader that reads planar fp32 RGB storage buffer.  Used as the
    // FIRST of two render passes per frame when VIPLE_VKFRUC_DUAL=1.
    //
    // Per renderFrameSw call (when dual mode):
    //   1. acquire imgA + imgB
    //   2. begin cmd: NV12 upload + compute chain → bufInterpRGB
    //   3. render pass on m_Framebuffers[imgA] using m_InterpPipeline +
    //      m_InterpDescSet (samples bufInterpRGB)
    //   4. render pass on m_Framebuffers[imgB] using m_GraphicsPipeline
    //      (existing, samples m_SwUploadImage NV12 via ycbcr sampler)
    //   5. end cmd, submit (waits both acquireSems, signals both renderDones)
    //   6. present imgA, present imgB
    bool             m_DualMode             = false;
    // §UPSCALE-2D（2026-12-02）：swapchain 比串流大時的放大方式。
    // 0=關閉（雙線性）、1=Catmull-Rom、2=Catmull-Rom+CAS。
    int              m_UpscaleMode          = 2;
    // §UPSCALE-AUTO：依量到的 present draw GPU 成本選檔位（不是依顯卡類型）。
    UpscaleAuto::Selector m_AutoUpscale;
    bool             m_AutoConfigured       = false;
    std::atomic<bool> m_UpscaleActive       { false };
    bool             m_LoggedAutoUpscaler   = false;
    // 每次 present 的放大 draw 用一對 timestamp 夾住；每幀最多 3 個 render
    // pass，所以每個 slot 留 8 個 timestamp（4 對）。
    VkQueryPool      m_UpsTimerPool         = VK_NULL_HANDLE;
    bool             m_UpsTimerReady        = false;
    double           m_UpsNsPerTick         = 1.0;
    uint32_t         m_UpsTimerSlot         = 0;
    uint32_t         m_UpsTimerIndex        = 0;
    bool             m_UpsTimerResetThisFrame = false;
    int              m_UpsTimerTier[4]      = { -1, -1, -1, -1 };
    int              m_UpsTimerCount[4]     = {};
    bool             m_UpsTimerActiveSlot[4] = {};
    void createUpscaleTimer();
    void pollUpscaleTimer(uint32_t slot);
    void writeUpscaleTimestamp(VkCommandBuffer cmd, bool begin);
    // §B2 2026-05-06 — TRIPLE 60→180. Strictly subset of m_DualMode (i.e.
    // m_TripleMode=true → m_DualMode=true). Enables 3-present (interp_1 at
    // 1/3 + interp_2 at 2/3 + real) instead of 2-present. Gated by env var
    // VIPLE_VKFRUC_TRIPLE=1; session.cpp also asks server for fps/3.
    bool             m_TripleMode           = false;
    // v1.4.153 §R2-γ-4 — passive mode flag (set at ctor from prefs).
    //   true: passive (server pushes full UI fps, client adjusts ratio runtime)
    //         → m_TripleMode forced true (swapchain alloc for max).
    //         → m_EffectiveRatio runtime (1, 2, or 3) decides per-frame.
    //   false: active (R2-α default, server pushes UI/ratio).
    //          → m_EffectiveRatio fixed at ctor based on m_TripleMode.
    bool             m_PassiveMode          = false;
    // v1.4.153 §R2-γ-4 — runtime effective ratio for passive mode.
    //   1 = no interp (pass-through)
    //   2 = dual (1 real + 1 interp)
    //   3 = triple (1 real + 2 interp)
    // In ACTIVE mode set once at init from m_DualMode + m_TripleMode.
    // In PASSIVE mode updated by ffmpeg.cpp 1s tick based on recv_ratio.
    std::atomic<int> m_EffectiveRatio       {2};
    VkShaderModule   m_InterpFragShaderMod  = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_InterpDescSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_InterpPipelineLayout = VK_NULL_HANDLE;
    VkPipeline       m_InterpPipeline       = VK_NULL_HANDLE;
    VkDescriptorPool m_InterpDescPool       = VK_NULL_HANDLE;
    VkDescriptorSet  m_InterpDescSet        = VK_NULL_HANDLE;
    // §B-quality (d) 2026-05-06 — second desc set sharing m_InterpDescSetLayout
    // but binding 0 → m_FrucCurrRgbBuf.  Used when VIPLE_VKFRUC_REAL_USE_CRGB=1
    // so dual-present's real frame goes through the same compute-NV12→RGB
    // path as interp instead of the ycbcr sampler — eliminates the 30Hz
    // "Y-axis jitter" caused by the two NV12→RGB conversions producing
    // subtly different RGB on the same input NV12.
    VkDescriptorSet  m_RealCurrRgbDescSet   = VK_NULL_HANDLE;
    // §B2 2026-05-06 — TRIPLE 第二張 interp 顯示用，binding 0 → m_FrucInterpRgbBuf2.
    VkDescriptorSet  m_InterpDescSet2       = VK_NULL_HANDLE;
    bool createInterpGraphicsPipeline();
    void destroyInterpGraphicsPipeline();

    // §VK2：buffer present 的放大改走 compute。真 4×4 Catmull-Rom 從
    // shared tile 取樣，CAS 沿用原本的中心＋上下左右公式，結果寫進
    // 每 slot 一張 swapchain 尺寸的 RGBA16F，render pass 裡只做 nearest blit。
    // 建不起來或這幀對不上尺寸就回 false，呼叫端維持 vkfruc_interp.frag。
    bool             m_FastUpscaleReady     = false;
    int              m_FastExtentW          = 0;
    int              m_FastExtentH          = 0;
    VkShaderModule   m_FastCompShader       = VK_NULL_HANDLE;
    VkShaderModule   m_FastBlitShader       = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FastCompDsl     = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FastBlitDsl     = VK_NULL_HANDLE;
    VkPipelineLayout m_FastCompPipeLayout   = VK_NULL_HANDLE;
    VkPipelineLayout m_FastBlitPipeLayout   = VK_NULL_HANDLE;
    VkPipeline       m_FastCompPipeline     = VK_NULL_HANDLE;
    VkPipeline       m_FastBlitPipeline     = VK_NULL_HANDLE;
    VkDescriptorPool m_FastDescPool         = VK_NULL_HANDLE;
    VkSampler        m_FastBlitSampler      = VK_NULL_HANDLE;
    VkDescriptorSet  m_FastCompDs[3][kFrucFramesInFlight] = {};
    VkDescriptorSet  m_FastBlitDs[kFrucFramesInFlight] = {};
    VkImage          m_FastImage[kFrucFramesInFlight] = {};
    VkDeviceMemory   m_FastImageMem[kFrucFramesInFlight] = {};
    VkImageView      m_FastImageView[kFrucFramesInFlight] = {};
    bool createFastUpscale();
    void destroyFastUpscale();
    // which: 0=m_FrucInterpRgbBuf, 1=Buf2, 2=m_FrucCurrRgbBuf.
    // 必須在 render pass 外面呼叫。true 表示這張 pass 要改 blit。
    bool dispatchFastUpscale(VkCommandBuffer cmd, int which, int srcW, int srcH);
    void drawFastUpscaleBlit(VkCommandBuffer cmd);
    // §VKFIX：週期開頭判斷一次，補幀幀與真實幀共用（見 vkfruc.cpp）。
    bool fastUpscaleUsable(int srcW, int srcH) const;
    // §VKFIX：SW 路徑補幀暫停時只跑 NV12→RGB（Stage 0）寫 m_FrucCurrRgbBuf，
    // 讓真實幀仍能走同一套 compute 放大。
    bool recordNv12ToCurrRgbOnly(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                 bool useNativeSrc = false);
    // §VKFIX：[VIPLE-UPSCALE-PATH] 每 5 秒的路徑統計。
    void noteUpscalePaths(int interpCompute, int interpFragment, bool realCompute);
    uint32_t         m_PathStatRealCompute    = 0;
    uint32_t         m_PathStatRealFragment   = 0;
    uint32_t         m_PathStatInterpCompute  = 0;
    uint32_t         m_PathStatInterpFragment = 0;
    uint32_t         m_PathStatMixed          = 0;
    uint64_t         m_PathStatSinceMs        = 0;

    // §J.3.e.2.i.4 — FRUC compute pipeline (port from PlVkRenderer
    // §J.3.e.2.h.c).  Gated on VIPLE_VKFRUC_FRUC=1.  Allocates prev/curr/
    // interp RGB buffers + MV buffers, builds 3 compute pipelines (ME,
    // Median, Warp), dispatches the chain per-frame after our SW upload.
    // i.4.1 added NV12→RGB feed (real bufRGB instead of zeros).
    // i.4.2 added interp display via m_InterpPipeline (above).
    bool createFrucComputeResources(int width, int height);
    void destroyFrucComputeResources();
    bool runFrucComputeChain(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                             bool useNativeSrc, uint32_t slotIdx = 0);

    // §J.3.e.2.i.26 (v1.4.88) — Cross-QF ownership transfer helpers (stub).
    // v1.4.89 接到 runFrucComputeChain 拆 cmd buf 路徑.
    void releaseBufferOwnership(VkCommandBuffer cmd, VkBuffer buf,
                                  uint32_t srcQueueFamily, uint32_t dstQueueFamily,
                                  VkAccessFlags srcAccess,
                                  VkPipelineStageFlags srcStage,
                                  VkPipelineStageFlags dstStage);
    void acquireBufferOwnership(VkCommandBuffer cmd, VkBuffer buf,
                                  uint32_t srcQueueFamily, uint32_t dstQueueFamily,
                                  VkAccessFlags dstAccess,
                                  VkPipelineStageFlags srcStage,
                                  VkPipelineStageFlags dstStage);
    bool recordFrucChainOnCompute(VkCommandBuffer cmpCmd, uint32_t width, uint32_t height,
                                    uint32_t slot,
                                    VkQueryPool timerPool = VK_NULL_HANDLE,
                                    uint32_t    timerBase = 0);

    // §J.3.e.2.i.37 (v1.4.99) — partC helpers shared SW + HW frucChainAsync paths.
    // 抽 ~150 lines duplicate from renderFrameSw v1.4.90 / renderFrame v1.4.91+
    // 兩 caller 共用同一份邏輯, future feature (例 v1.4.93 triple, v1.4.96
    // PROF) 改 helper 一次兩 path 同時 benefit.
    void recordFrucPartC_AcquireOutputs(VkCommandBuffer postCmd);
    // §VKFIX：allowFast 由呼叫端每個 present 週期算一次（fastUpscaleUsable），
    // 回傳這張實際有沒有走 compute 放大。
    bool recordFrucPartC_InterpRenderPass(VkCommandBuffer postCmd,
                                            uint32_t imgIdx,
                                            VkDescriptorSet descSet,
                                            int srcW, int srcH,
                                            bool allowFast);
    bool recordFrucPartC_RealFrameRenderPass(VkCommandBuffer postCmd,
                                               uint32_t imgIdx,
                                               int srcW, int srcH,
                                               bool useCrgbForReal,
                                               uint32_t slot,
                                               bool allowFast);

    bool     m_FrucMode      = false;
    bool     m_FrucReady     = false;
    bool     m_FrucDisabled  = false;
    bool     m_NcnnInited    = false;  // §J.3.e.2.i.6: tracks ncnn::create_gpu_instance call
    uint32_t m_FrucMvWidth   = 0;   // ceil(W / 8)
    uint32_t m_FrucMvHeight  = 0;
    uint32_t m_FrucSrcWidth  = 0;   // raw source W (1920 etc.) — used for dump sizing
    uint32_t m_FrucSrcHeight = 0;
    uint64_t m_FrucFrameCount = 0;

    // §J.3.e.2.i.4.1 NV12 → planar fp32 RGB compute.  Reads raw NV12
    // bytes from m_SwStagingBuffer (Y at offset 0, UV at offset W*H),
    // writes to m_FrucCurrRgbBuf in [R-plane, G-plane, B-plane] layout
    // matching ME shader's expectation.
    VkShaderModule        m_FrucNv12RgbShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucNv12RgbDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucNv12RgbPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_FrucNv12RgbPipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucNv12RgbDescSet   = VK_NULL_HANDLE;
    // §J.3.e.2.i.8 Phase 2.5 — alternate descriptor set whose binding 0 points
    // at m_SwFrucNv12Buf (native-decoded NV12) instead of m_SwStagingBuffer
    // (FFmpeg memcpy NV12).  Bound by runFrucComputeChain when useNative=true.
    // (Reverted from per-slot in v1.3.278 — see m_SwFrucNv12Buf comment.)
    VkDescriptorSet       m_FrucNv12RgbDescSetNative = VK_NULL_HANDLE;

    // 3 compute pipelines (ME / Median / Warp).  Each has own DSL because
    // binding counts differ (ME=4, Median=2, Warp=4).
    VkShaderModule        m_FrucMeShaderMod  = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucMeDsl        = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucMePipeLay    = VK_NULL_HANDLE;
    VkPipeline            m_FrucMePipeline   = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucMeDescSet    = VK_NULL_HANDLE;

    VkShaderModule        m_FrucMedianShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucMedianDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucMedianPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_FrucMedianPipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucMedianDescSet   = VK_NULL_HANDLE;

    VkShaderModule        m_FrucWarpShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucWarpDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucWarpPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_FrucWarpPipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucWarpDescSet   = VK_NULL_HANDLE;

    // §J.3.e.2.i.17 (v1.4.82) — Backward ME pipeline + buffers + descsets for
    // bidirectional Phase A. Reuses median pipeline for bwd MV smoothing.
    VkShaderModule        m_FrucMeBackwardShaderMod   = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucMeBackwardDsl         = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucMeBackwardPipeLay     = VK_NULL_HANDLE;
    VkPipeline            m_FrucMeBackwardPipeline    = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucMeBackwardDescSet     = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucMedianBackwardDescSet = VK_NULL_HANDLE;

    // §J.3.e.2.i.23 (v1.4.85) Pyramid — RGB ½ downscale + ½ res forward ME pipelines.
    VkShaderModule        m_FrucDownscaleHalfShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucDownscaleHalfDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucDownscaleHalfPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_FrucDownscaleHalfPipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucDownscaleHalfPrevDescSet = VK_NULL_HANDLE;  // prev → halfPrev
    VkDescriptorSet       m_FrucDownscaleHalfCurrDescSet = VK_NULL_HANDLE;  // curr → halfCurr
    VkShaderModule        m_FrucMeHalfShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucMeHalfDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucMeHalfPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_FrucMeHalfPipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucMeHalfDescSet   = VK_NULL_HANDLE;
    // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid — ¼ res descsets (reuse same pipelines)
    VkDescriptorSet       m_FrucDownscaleHalfPrevQuarterDescSet = VK_NULL_HANDLE;  // halfPrev → quarterPrev
    VkDescriptorSet       m_FrucDownscaleHalfCurrQuarterDescSet = VK_NULL_HANDLE;  // halfCurr → quarterCurr
    VkDescriptorSet       m_FrucMeQuarterDescSet                = VK_NULL_HANDLE;  // ¼ res ME

    // §J.3.e.2.i.19 (v1.4.83) Phase B — uncertainty flag + 4×4 fine ME pipelines.
    VkShaderModule        m_FrucFlagShaderMod    = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucFlagDsl          = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucFlagPipeLay      = VK_NULL_HANDLE;
    VkPipeline            m_FrucFlagPipeline     = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucFlagDescSet      = VK_NULL_HANDLE;
    VkShaderModule        m_FrucFine4x4ShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucFine4x4Dsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucFine4x4PipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_FrucFine4x4Pipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucFine4x4DescSet   = VK_NULL_HANDLE;

    // §B-NVOF Phase 5 — SFIXED5→Q1 format converter compute pipeline.
    // Reads m_NvOfFlowStaging (storage buffer copy of m_NvOfFlowImage),
    // 2x2 average + sign-extend + divide-by-16, writes Q1 int2 to
    // m_FrucMvFilteredBuf (existing buffer warp shader consumes).  Built
    // alongside the rest of the FRUC compute pipelines when
    // m_NvOfFuncList non-null AND m_OpticalFlowQueueFamily set.
    VkShaderModule        m_FrucNvOfConvertShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_FrucNvOfConvertDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_FrucNvOfConvertPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_FrucNvOfConvertPipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_FrucNvOfConvertDescSet   = VK_NULL_HANDLE;

    // Storage buffers (DEVICE_LOCAL).  All planar fp32 R/G/B.
    VkBuffer       m_FrucPrevRgbBuf    = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucPrevRgbBufMem = VK_NULL_HANDLE;
    VkBuffer       m_FrucCurrRgbBuf    = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucCurrRgbBufMem = VK_NULL_HANDLE;
    VkBuffer       m_FrucMvBuf         = VK_NULL_HANDLE;  // mvW*mvH*2 int
    VkDeviceMemory m_FrucMvBufMem      = VK_NULL_HANDLE;
    VkBuffer       m_FrucMvFilteredBuf = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucMvFilteredMem = VK_NULL_HANDLE;
    VkBuffer       m_FrucPrevMvBuf     = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucPrevMvMem     = VK_NULL_HANDLE;
    // §J.3.e.2.i.17 (v1.4.82) — Backward MV buffers.
    VkBuffer       m_FrucMvBackwardBuf         = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucMvBackwardBufMem      = VK_NULL_HANDLE;
    VkBuffer       m_FrucMvBackwardFilteredBuf = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucMvBackwardFilteredMem = VK_NULL_HANDLE;
    // §J.3.e.2.i.19 (v1.4.83) Phase B — uncertainty flag buffer + fine MV buffer.
    VkBuffer       m_FrucRefineFlagBuf         = VK_NULL_HANDLE;  // mvW*mvH uint
    VkDeviceMemory m_FrucRefineFlagBufMem      = VK_NULL_HANDLE;
    VkBuffer       m_FrucMvFineBuf             = VK_NULL_HANDLE;  // (mvW*2)*(mvH*2)*2 int
    VkDeviceMemory m_FrucMvFineBufMem          = VK_NULL_HANDLE;

    // §J.3.e.2.i.23 (v1.4.85) Pyramid — ½ res RGB + MV buffers.
    VkBuffer       m_FrucPrevRgbHalfBuf        = VK_NULL_HANDLE;  // (W/2)*(H/2)*3*fp32
    VkDeviceMemory m_FrucPrevRgbHalfBufMem     = VK_NULL_HANDLE;
    VkBuffer       m_FrucCurrRgbHalfBuf        = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucCurrRgbHalfBufMem     = VK_NULL_HANDLE;
    VkBuffer       m_FrucMvHalfBuf             = VK_NULL_HANDLE;  // (mvW/2)*(mvH/2)*2*int
    VkDeviceMemory m_FrucMvHalfBufMem          = VK_NULL_HANDLE;
    // §J.3.e.2.i.24 (v1.4.86) 3-stage Pyramid — ¼ res RGB + MV buffers.
    VkBuffer       m_FrucPrevRgbQuarterBuf     = VK_NULL_HANDLE;  // (W/4)*(H/4)*3*fp32
    VkDeviceMemory m_FrucPrevRgbQuarterBufMem  = VK_NULL_HANDLE;
    VkBuffer       m_FrucCurrRgbQuarterBuf     = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucCurrRgbQuarterBufMem  = VK_NULL_HANDLE;
    VkBuffer       m_FrucMvQuarterBuf          = VK_NULL_HANDLE;  // (mvW/4)*(mvH/4)*2*int
    VkDeviceMemory m_FrucMvQuarterBufMem       = VK_NULL_HANDLE;
    VkBuffer       m_FrucInterpRgbBuf  = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucInterpRgbMem  = VK_NULL_HANDLE;
    // §B2 2026-05-06 — TRIPLE 60→180 路徑用第二個 interp buffer (1/3, 2/3 點).
    // alloc 條件：m_TripleMode 開啟. dual mode 時保持 NULL.
    VkBuffer       m_FrucInterpRgbBuf2 = VK_NULL_HANDLE;
    VkDeviceMemory m_FrucInterpRgbBuf2Mem = VK_NULL_HANDLE;
    // 第二份 warp desc set，binding 3 (output) → m_FrucInterpRgbBuf2.
    // 其餘 binding 跟 m_FrucWarpDescSet 共用 (prev/curr/mv_filtered).
    VkDescriptorSet m_FrucWarpDescSet2 = VK_NULL_HANDLE;

    // === §J.3.e.X Path β — native RIFE Vulkan integration ===
    // 共用 VkFrucRenderer 的 m_Instance / m_PhysicalDevice / m_Device /
    // m_GraphicsQueue 給 RifeNativeExecutor 用，規避 ncnnfruc Final.3b
    // 在 NV driver 596.144 撞到的 dual-VkDevice INITIALIZATION_FAILED.
    //
    // β.1 (this scaffold): init-only proof-of-life — verifies
    //   RifeNativeExecutor.initialize() works on VkFrucRenderer 的 VkDevice.
    //   不換 chain；ME→median→warp 路徑保留.
    // β.2 (next):           runInferenceGpu(cmd, in0Buf, in1Buf, t, outBuf)
    //   接到 chain 上替換 ME/median/warp.
    // Gated by VIPLE_VKFRUC_NATIVE_RIFE=1.
    viple::rife_native_vk::RifeNativeExecutor* m_RifeNative = nullptr;
    bool m_RifeNativeMode  = false;   // env var read at ctor
    bool m_TestFrameOnly   = false;   // initialize() 的 params->testFrameOnly：這個實例不會拿來播放
    bool m_RifeNativeReady = false;   // initialize() returned true
    bool m_RifeNativeFailed = false;  // §REVIEW-1104：runRifeNativeStage 失敗過，這場不再由 tier 打開 RIFE
    bool m_RifeTooSlow = false;       // §RIFE-TIER-BLIND：RIFE 放不進一幀（rifetierpolicy.h 判定），這場不再升回 RIFE（與 m_RifeNativeFailed 同為成員，不跨 renderer 重建保留）
    int  m_RifeNativeInferW = 0;      // β.1 = src W, β.4 = 384
    int  m_RifeNativeInferH = 0;
    bool createRifeNativeResources(int width, int height);
    void destroyRifeNativeResources();
    // β.2 chain replacement: records vkCmdCopyBuffer (curr/prev → in0/in1)
    // + RIFE inference dispatches + vkCmdCopyBuffer (out0 → m_FrucInterpRgbBuf)
    // into `cmd`.  Caller (runFrucComputeChain) owns the cmd buffer; this
    // does not submit.  Returns false if executor not ready or any layer
    // dispatch fails — caller should fall back to ME/median/warp.
    bool runRifeNativeStage(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                            uint32_t slotIdx);

    // §J.3.e.2.i.10 Phase 2B step 5-6 (v1.4.56) — DUAL-only β.5.1 split of
    // runRifeNativeStage into 3 record helpers, one per cmd buffer in the
    // pre/compute/post chain.  Caller (renderFrame phase2BActive path)
    // BeginCommandBuffer's each cmd separately and feeds the matching helper:
    //   recordRifeDown            → preCmd  (graphics QF): bilinear DOWN x2
    //                                + RifeDownPrev/Curr → TRANSFER_READ barrier
    //   recordRifeInferOnCompute  → cmpCmd  (graphics in v1.4.56, compute in
    //                                v1.4.57+): runInferenceGpuFlow at t=0.5
    //                                + flow/mask TRANSFER_WRITE → SHADER_READ
    //   recordRifeWarp            → postCmd (graphics QF): m_FrucPrev/CurrRgbBuf
    //                                TRANSFER_READ → SHADER_READ + interp prior
    //                                → SHADER_WRITE + native warp dispatch
    //                                + interp SHADER_WRITE → SHADER_READ
    // TRIPLE (m_TripleMode) is unsupported in this split for v1.4.56 — the
    // gate refuses phase2BActive when triplePresentThisFrame.  v1.4.57 may
    // add it once the cross-queue submit lands.
    bool recordRifeDown(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                        uint32_t slotIdx);
    bool recordRifeInferOnCompute(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                   uint32_t slotIdx);
    bool recordRifeWarp(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                        uint32_t slotIdx);

    // β.4 — downscale wrapper.  Full-res (1920×1080) RIFE blobs exhaust
    // BAR-resident host-visible memory (blob '394' alloc 17.7MB fail).
    // Downscale source pair via bilinear → infer at small dim → upscale
    // result back to m_FrucInterpRgbBuf.  Default infer dim = 512×288
    // (16:9 /32-aligned, ~14× smaller per area than 1080p so all RIFE
    // blobs fit BAR).  Override via env var VIPLE_VKFRUC_RIFE_INFER_DIM
    // (width only; height auto-derived to match source aspect, /32 round).
    VkBuffer       m_RifeDownPrev    = VK_NULL_HANDLE;
    VkDeviceMemory m_RifeDownPrevMem = VK_NULL_HANDLE;
    VkBuffer       m_RifeDownCurr    = VK_NULL_HANDLE;
    VkDeviceMemory m_RifeDownCurrMem = VK_NULL_HANDLE;
    VkBuffer       m_RifeDownInterp  = VK_NULL_HANDLE;
    VkDeviceMemory m_RifeDownInterpMem = VK_NULL_HANDLE;
    // Bilinear up/downscale pipeline — dimensions selected via push constants
    // each dispatch.  Built once in createFrucComputeResources.  Three desc
    // sets bind {DownPrev←PrevRgbBuf}, {DownCurr←CurrRgbBuf} (downscale dest
    // bindings 1) and {InterpRgbBuf←DownInterp} (upscale).
    VkShaderModule        m_RifeBilinearShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_RifeBilinearDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_RifeBilinearPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_RifeBilinearPipeline  = VK_NULL_HANDLE;
    VkDescriptorSet       m_RifeBilinearDownPrevDs = VK_NULL_HANDLE;
    VkDescriptorSet       m_RifeBilinearDownCurrDs = VK_NULL_HANDLE;
    VkDescriptorSet       m_RifeBilinearUpInterpDs = VK_NULL_HANDLE;

    // === §J.3.e.X Path β.5 — RIFE flow extraction + native-res warp ===
    // Replaces β.4's bilinear-up-RGB approach with: extract RIFE flow + mask
    // tensors (small, smooth) → bilinear up to source res → custom warp+blend
    // at native res preserves real frame sharpness.
    bool m_Beta5Enabled = true;  // VIPLE_VKFRUC_RIFE_BETA5=0 → fallback to β.4

    // Intermediate: RIFE outputs at infer dim
    VkBuffer       m_RifeFlowOutBuf  = VK_NULL_HANDLE;  // 4ch fp32 = tensor 714
    VkDeviceMemory m_RifeFlowOutMem  = VK_NULL_HANDLE;
    VkBuffer       m_RifeMaskOutBuf  = VK_NULL_HANDLE;  // 1ch fp32 = tensor 727
    VkDeviceMemory m_RifeMaskOutMem  = VK_NULL_HANDLE;
    // Upscaled to source dim
    VkBuffer       m_RifeFlow1080Buf = VK_NULL_HANDLE;  // 4ch fp32 @ src dim
    VkDeviceMemory m_RifeFlow1080Mem = VK_NULL_HANDLE;
    VkBuffer       m_RifeMask1080Buf = VK_NULL_HANDLE;  // 1ch fp32 @ src dim
    VkDeviceMemory m_RifeMask1080Mem = VK_NULL_HANDLE;

    // β.5 shader: bilinear up with flow magnitude scaling (channels 0/2 ×
    // scaleX, channels 1/3 × scaleY).  Separate from m_RifeBilinearPipeline
    // to keep that one's push-const struct small.
    VkShaderModule        m_RifeFlowBilinearShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_RifeFlowBilinearDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_RifeFlowBilinearPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_RifeFlowBilinearPipeline  = VK_NULL_HANDLE;
    // β.5 native-res warp+blend shader (= RIFE's internal Mul_517 + Sub_519
    // + Mul_520 + Add_521 done at source res with bilinear-up'd flow/mask).
    // 6 bindings: prev_1080p / curr_1080p / flow_prev_1080p / flow_curr_1080p
    // / mask_1080p / interp_out_1080p (= m_FrucInterpRgbBuf).
    VkShaderModule        m_RifeNativeWarpShaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_RifeNativeWarpDsl       = VK_NULL_HANDLE;
    VkPipelineLayout      m_RifeNativeWarpPipeLay   = VK_NULL_HANDLE;
    VkPipeline            m_RifeNativeWarpPipeline  = VK_NULL_HANDLE;

    // β.5 desc sets
    VkDescriptorSet       m_RifeBilinearUpFlowDs = VK_NULL_HANDLE;  // (flowOut → flow1080) via flow shader
    VkDescriptorSet       m_RifeBilinearUpMaskDs = VK_NULL_HANDLE;  // (maskOut → mask1080) via base bilinear shader
    VkDescriptorSet       m_RifeNativeWarpDs     = VK_NULL_HANDLE;  // 6-binding warp DS (DUAL: writes interp; TRIPLE: writes interp1 @ t=1/3)
    // §J.3.e.2.i.10c (2026-05-09) Phase β.9 — TRIPLE 60→180 + Native RIFE.
    // 第二個 warp desc set，跟 m_RifeNativeWarpDs 唯一差別 = output binding
    // (idx 4) 從 m_FrucInterpRgbBuf 換成 m_FrucInterpRgbBuf2.  RIFE inference
    // 跑 2 次 (t=1/3 → flow/mask, warp1 → interp1; t=2/3 → flow/mask, warp2
    // → interp2).  flow/mask buf 在兩次 inference 間被 overwrite，warp1
    // 必須在 inference 2 開始前完成 (read-after-write 障礙).
    VkDescriptorSet       m_RifeNativeWarpDs2    = VK_NULL_HANDLE;  // TRIPLE only: writes interp2 @ t=2/3

    VkDescriptorPool m_FrucDescPool = VK_NULL_HANDLE;

    // §J.3.e.2.i — overlay rendering (Ctrl+Alt+Shift+S 效能資訊).
    // moonlight-qt OverlayManager 給 SDL_Surface (RGBA8)，我們：
    //   1. notifyOverlayUpdated 拿 surface，alloc 配對 VkImage + staging
    //   2. memcpy surface pixels → staging buffer（host-visible coherent）
    //   3. mark m_OverlayUploadPending；renderFrameSw 拿到 cmdbuf 後
    //      cmdCopyBufferToImage staging → image，barrier to SHADER_READ
    //   4. 在 main video render pass 之後 bind overlay pipeline + descSet，
    //      draw 3 verts (fullscreen tri)，frag shader discard 在 rect 外的
    //      pixel + alpha blend 在 rect 內
    // Overlay rect 固定 top-left，按 surface 比例放置.
    bool createOverlayResources();
    void destroyOverlayResources();
    void drainOverlayStash();  // render-thread: process notifyOverlayUpdated stash, alloc/copy
    void uploadPendingOverlay(VkCommandBuffer cmd);  // call before render pass
    void drawOverlayInRenderPass(VkCommandBuffer cmd);  // call inside render pass
    static constexpr uint32_t kOverlayMax = 2;  // matches Overlay::OverlayMax
    // §J.3.e.2.i.40 (v1.4.104) — overlay image alloc with slack capacity to
    // avoid frequent vkDeviceWaitIdle on text size flicker.  m_OverlayWidth/
    // Height 是 logical text size (用 quad NDC + uvMax), m_OverlayCapacityW/
    // H 是 actual image alloc size (固定 max once).  Resize logic: 第一次
    // alloc 用 max; subsequent 只 update logical w/h (no realloc, no wait
    // idle).  唯一 fallback realloc: logical > max (rare, 4K+ overlay text).
    static constexpr int kOverlayMaxWidth  = 2048;  // ≥ 1080p OSD stats max
    static constexpr int kOverlayMaxHeight = 512;   // ≥ 2 行字 + padding
    int             m_OverlayWidth [kOverlayMax]    = {};
    int             m_OverlayHeight[kOverlayMax]    = {};
    int             m_OverlayCapacityW[kOverlayMax] = {};  // image alloc width
    int             m_OverlayCapacityH[kOverlayMax] = {};  // image alloc height
    int             m_OverlayPitch [kOverlayMax]    = {};
    bool            m_OverlayPending[kOverlayMax]   = {};  // staging has new data
    bool            m_OverlayHasContent[kOverlayMax]= {};  // image has valid content
    bool            m_OverlayLayoutInited[kOverlayMax] = {};
    VkImage         m_OverlayImage [kOverlayMax]    = {};
    VkDeviceMemory  m_OverlayMem   [kOverlayMax]    = {};
    VkImageView     m_OverlayView  [kOverlayMax]    = {};
    VkBuffer        m_OverlayStagingBuf[kOverlayMax]= {};
    VkDeviceMemory  m_OverlayStagingMem[kOverlayMax]= {};
    void*           m_OverlayStagingMapped[kOverlayMax] = {};
    size_t          m_OverlayStagingSize[kOverlayMax]   = {};
    VkDescriptorSet m_OverlayDescSet[kOverlayMax]   = {};
    VkSampler       m_OverlaySampler                = VK_NULL_HANDLE;
    VkShaderModule  m_OverlayFragShaderMod          = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_OverlayDescSetLayout    = VK_NULL_HANDLE;
    VkPipelineLayout      m_OverlayPipelineLayout   = VK_NULL_HANDLE;
    VkPipeline            m_OverlayPipeline         = VK_NULL_HANDLE;
    VkDescriptorPool      m_OverlayDescPool         = VK_NULL_HANDLE;

    // Cross-thread stash: notifyOverlayUpdated runs on任意 thread (見
    // overlaymanager.cpp:290 註解，跟 D3D11VARenderer 一樣），render thread
    // 在 renderFrameSw → drainOverlayStash() 拉資料。改用 SDL_AtomicLock
    // (spinlock) 取代 SDL_mutex —— D3D11VA 也是這個 pattern：render 拿不到
    // lock 就跳這幀，比 mutex block 安全（teardown 也不必先拆 mutex）。
    int              m_OverlayLock                  = 0;
    SDL_Surface*     m_OverlayStashedSurface[kOverlayMax] = {};
    bool             m_OverlayStashedDisable[kOverlayMax] = {};

    // §J.3.e.2.i.6 GPU timestamp queries — measures compute chain GPU
    // time per stage.
    //
    // §J.3.g v2 (2026-05-05): expanded from 2 timestamps (chain start + end)
    // to 6 timestamps (5 stage boundaries) so we can attribute
    // 4K120-FRUC-DUAL-stuck-at-77-84fps cost to a specific stage.  The
    // first §J.3.g attempt assumed warp shader at 4K was the bottleneck
    // and tried ME-resolution downsample → no fps change → real
    // bottleneck unknown.  This profiling closes that gap.
    //
    // Per ring slot (kFrucFramesInFlight):
    //   ts[0] TOP_OF_PIPE before NV12RGB dispatch
    //   ts[1] after NV12→RGB barrier
    //   ts[2] after ME barrier
    //   ts[3] after Median (copy-mode) barrier
    //   ts[4] after Warp barrier
    //   ts[5] BOTTOM_OF_PIPE after curr→prev copy barrier
    // Stages logged (us, p50/mean over stats bucket):
    //   nv12rgb / me / median / warp / copy / total
    // Read at start of next frame for the SAME slot (after fence wait →
    // GPU has finished prior pass).
    VkQueryPool m_FrucTimerPool   = VK_NULL_HANDLE;
    uint32_t    m_FrucTimerSlot   = 0;
    bool        m_FrucTimerArmed[kFrucFramesInFlight] = {};
    double      m_FrucTimerNsPerTick = 0.0;
    static constexpr int kFrucStageCount = 5; // nv12rgb / me / median / warp / copy
    double      m_FrucGpuUsAccum                    = 0.0;       // chain total
    double      m_FrucGpuStageUsAccum[kFrucStageCount] = {};     // per-stage
    int         m_FrucGpuUsCount  = 0;

    // §J.3.e.2.i.10 Phase 2B step 5-6 (v1.4.59) — independent GPU timer
    // pool for the phase2BActive split path.  6 timestamps × kFrucFramesInFlight
    // slots, written in order: preCmd start/end, cmpCmd start/end, postCmd
    // start/end.  Reset is emitted once in preCmd; the timeline-sem chain
    // (preCmd signal V_pre → cmpCmd wait V_pre + signal V_post → postCmd
    // wait V_post) gives the execution dep that lets later cmd buffers
    // write into the same pool slots reset by preCmd, even across QFs.
    // Read at start of next frame for SAME slot (slot fence guarantees
    // GPU is done).  Reports preCmd/cmpCmd/postCmd GPU time + cross-queue
    // handoff gaps + parallel savings every 60 frames.
    VkQueryPool m_Phase2BTimerPool        = VK_NULL_HANDLE;
    uint32_t    m_Phase2BTimerSlot        = 0;
    bool        m_Phase2BTimerArmed[kFrucFramesInFlight] = {};
    double      m_Phase2BGpuPreUsAccum    = 0.0;
    double      m_Phase2BGpuCmpUsAccum    = 0.0;
    double      m_Phase2BGpuPostUsAccum   = 0.0;
    double      m_Phase2BGpuTotalUsAccum  = 0.0;
    int         m_Phase2BGpuCount         = 0;

    // §J.3.e.2.i.33 (v1.4.95) — HW path frucChainAsyncActiveHw GPU
    // timestamp benchmark.
    // §J.3.e.2.i.34 (v1.4.96) — 加 cmpCmd internal timestamps (compute QF):
    //   ts[0] partA  TOP_OF_PIPE   start (graphics)
    //   ts[1] partA  BOTTOM_OF_PIPE end   (graphics)
    //   ts[2] cmpCmd TOP_OF_PIPE   start (compute)
    //   ts[3] cmpCmd BOTTOM_OF_PIPE end   (compute)
    //   ts[4] partC  TOP_OF_PIPE   start (graphics)
    //   ts[5] partC  BOTTOM_OF_PIPE end   (graphics)
    // 6 timestamps × kFrucFramesInFlight slots.  cmpCmd 在 compute QF, 跟
    // graphics QF partA/partC 的 timestamp 跨 QF 比較依賴 driver clock sync
    // (typically OK on same physical GPU, NV driver 經驗驗證).
    //   partA gpu      = ts[1]-ts[0]
    //   handoff_in     = ts[2]-ts[1] (cross-QF, may be negative if clock skew)
    //   cmpCmd gpu     = ts[3]-ts[2]
    //   handoff_out    = ts[4]-ts[3] (cross-QF)
    //   partC gpu      = ts[5]-ts[4]
    //   cmpWait (gfx)  = ts[4]-ts[1] (graphics 視角 effective wait,
    //                                  = handoff_in + cmpCmd + handoff_out)
    //   total          = ts[5]-ts[0]
    // 每 60 frame 印 mean.
    VkQueryPool m_FrucChainAsyncTimerPool          = VK_NULL_HANDLE;
    uint32_t    m_FrucChainAsyncTimerSlot          = 0;
    bool        m_FrucChainAsyncTimerArmed[kFrucFramesInFlight] = {};
    double      m_FrucChainAsyncGpuPartAUsAccum    = 0.0;
    double      m_FrucChainAsyncGpuCmpDurUsAccum   = 0.0;
    double      m_FrucChainAsyncGpuCmpWaitUsAccum  = 0.0;
    double      m_FrucChainAsyncGpuPartCUsAccum    = 0.0;
    double      m_FrucChainAsyncGpuTotalUsAccum    = 0.0;
    int         m_FrucChainAsyncGpuCount           = 0;

    // §J.3.e.2.i.36 (v1.4.98) — single-cmd HW path (frucChainAsyncActiveHw
    // gate=OFF) 整 cmd buf GPU 時間量測, 跟 async PROF 對比量化 actual
    // parallelism gain.  2 ts × kFrucFramesInFlight: ts[0] cmd buf TOP
    // (BeginCmd 之後), ts[1] cmd buf BOTTOM (EndCmd 之前 含 chain dispatch
    // + render passes + releaseBar).  Sync total = ts[1]-ts[0].
    //
    // User unset VIPLE_VKFRUC_FRUC_ASYNC 跑 sync mode → 拿
    // [VIPLE-VKFRUC-FRUC-SYNC-PROF] log → 跟 [VIPLE-VKFRUC-FRUC-ASYNC-PROF]
    // 的 total 對比, 算 async win = sync_total - async_total.
    VkQueryPool m_FrucChainSyncTimerPool           = VK_NULL_HANDLE;
    uint32_t    m_FrucChainSyncTimerSlot           = 0;
    bool        m_FrucChainSyncTimerArmed[kFrucFramesInFlight] = {};
    double      m_FrucChainSyncGpuTotalUsAccum     = 0.0;
    int         m_FrucChainSyncGpuCount            = 0;

    // Loaded PFNs (we don't have the libplacebo wrapper's lookup; use
    // SDL_Vulkan_GetVkGetInstanceProcAddr + raw vk*ProcAddr chain).
    PFN_vkGetInstanceProcAddr m_pfnGetInstanceProcAddr = nullptr;
    PFN_vkDestroyInstance     m_pfnDestroyInstance     = nullptr;
    PFN_vkDestroyDevice       m_pfnDestroyDevice       = nullptr;
    PFN_vkDestroySurfaceKHR   m_pfnDestroySurfaceKHR   = nullptr;

    // §PERF-R3（2026-11-26）：每幀錄製補幀 compute chain／RIFE／overlay 用的 device 函式指標。
    // 原本每幀每個函式各自 vkGetInstanceProcAddr＋十幾次 vkGetDeviceProcAddr（字串查表）。
    // device 層函式指標在 device 存活期間固定（Vulkan 規格），m_Device 只在 initialize 建一次，
    // 建好就一次查完，之後只讀；任何一個查不到就是 nullptr，各呼叫端原本的 null 檢查照舊生效。
    struct FrameCmdFns {
        PFN_vkCmdBindPipeline         CmdBindPipeline       = nullptr;
        PFN_vkCmdBindDescriptorSets   CmdBindDescriptorSets = nullptr;
        PFN_vkCmdPushConstants        CmdPushConstants      = nullptr;
        PFN_vkCmdDispatch             CmdDispatch           = nullptr;
        PFN_vkCmdPipelineBarrier      CmdPipelineBarrier    = nullptr;
        PFN_vkCmdCopyBuffer           CmdCopyBuffer         = nullptr;
        PFN_vkCmdResetQueryPool       CmdResetQueryPool     = nullptr;
        PFN_vkCmdWriteTimestamp       CmdWriteTimestamp     = nullptr;
        PFN_vkGetQueryPoolResults     GetQueryPoolResults   = nullptr;
        PFN_vkCmdCopyBufferToImage    CmdCopyBufferToImage  = nullptr;
        PFN_vkCmdCopyImageToBuffer    CmdCopyImageToBuffer  = nullptr;
    };
    FrameCmdFns m_FrameFns;

    // §J.3.e.2.i.8 Phase 1.3d.2 debug — VK_EXT_debug_utils messenger to route
    // Vulkan validation layer messages through SDL_Log so they land in our
    // log file alongside renderer events.  Created when the extension is
    // exposed (typical when the loader has the validation layer present).
    VkDebugUtilsMessengerEXT m_DebugMessenger = VK_NULL_HANDLE;
    static VkBool32 VKAPI_PTR debugMessengerCallback(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT types,
        const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
        void* pUserData);

    // §FLAT-FRUC-SRV（2026-12-01）：Linux/Vulkan server 協力補幀狀態與資源
    // （移植自 d3d11_srvfruc_warp.hlsl，純 Vulkan 1.1 compute，不依賴 NVIDIA）。
    bool                  m_SrvAssistRequested = false;
    bool                  m_SrvAssistActive    = false;
    bool                  m_SrvExtrap          = false;
    int                   m_SrvRepeat          = 0;  // §FLAT-FRUC-SRV-AUTO：0 正常；信心不足時是 SrvWarp::repeatMode()（內插 2、外推 3）
    bool                  m_SrvWantFallbackLog = false;
    VkShaderModule        m_SrvWarpShaderMod   = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_SrvWarpDsl         = VK_NULL_HANDLE;
    VkPipelineLayout      m_SrvWarpPipeLay     = VK_NULL_HANDLE;
    VkPipeline            m_SrvWarpPipeline    = VK_NULL_HANDLE;
    VkDescriptorSet       m_SrvWarpDescSet[kFrucFramesInFlight] = {};
    VkBuffer              m_SrvFieldBuf[kFrucFramesInFlight]    = {};
    VkDeviceMemory        m_SrvFieldMem[kFrucFramesInFlight]    = {};
    float*                m_SrvFieldMapped[kFrucFramesInFlight] = {};
    size_t                m_SrvFieldMaxCells   = 0;
    uint32_t              m_SrvLastFrameNumber = 0;
    bool                  m_SrvHaveLast        = false;
    int                   m_SrvCurGridW        = 1;
    int                   m_SrvCurGridH        = 1;
    float                 m_SrvCurCellPx       = 16.0f;
    float                 m_SrvCurCellPxY      = 16.0f;   // §REVIEW-1203 #4：格寬兩軸分開
    bool                  m_FrucChainRecordingOnCompute = false;  // §REVIEW-1203：runFrucComputeChain 正錄在 compute queue 的 cmpCmd
    bool                  m_SrvCurHadVectors   = false;
    uint64_t              m_SrvInitTimeMs      = 0;
    bool                  m_SrvGotAnyVector    = false;
    int                   m_SrvFramesSeen      = 0;
    double                m_SrvLastWarpMs      = 0.0;
    double                m_SrvLastChainMs     = 0.0;
    std::string           m_DeviceNameStr;
    uint32_t              m_DeviceVendorId     = 0;

    void prepareSrvAssistField(const AVFrame* frame, uint32_t width, uint32_t height, uint32_t slot, bool use);
};

// §J.3.e.2.i.57 (v1.4.122) — shared atomic for decode latency throttle.
// §J.3.e.2.i.58 (v1.4.125) — REDESIGNED: 從「每秒 1 次 publish 1s 平均」改成
// 「每幀 publish 最近 8 幀 ring max」. lag 從 ~1000ms 降到 ~16ms, throttle 對
// latency spike 反應更即時. ring-max 也避免 EMA outlier smear (要抓 worst).
// Ring 跟 publish 邏輯都在 ffmpeg.cpp 端 (data 來源 thread), 算完直接 store
// atomic; vkfruc renderFrame() throttle 決策時 atomic load 看到 max. Cost
// ~10 instructions/frame (ring update + max scan + atomic store) = 可忽略.
extern std::atomic<double> g_VkFrucDecodeLatencyMs;

// §R2-κ (v1.5.6) — vkfruc chain mean (60-frame), published by hw / sw chain
// finish callbacks. ffmpeg.cpp PASSIVE controller reads this as the accurate
// "client GPU struggling" signal in Vulkan decoder path (where decode timer
// is async / unreliable). 0.0 in warmup or non-VkFruc paths.
extern std::atomic<double> g_VkFrucChainMs;

#endif // HAVE_LIBPLACEBO_VULKAN
