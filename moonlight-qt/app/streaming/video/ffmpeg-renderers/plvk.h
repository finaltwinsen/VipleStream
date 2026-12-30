#pragma once

#include "renderer.h"
#include "plvk_common.h"  // §SF-DMABUF-CACHE：DrmTexCache

#ifdef Q_OS_WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#include <libplacebo/log.h>
#include <libplacebo/renderer.h>
#include <libplacebo/vulkan.h>
#include <libplacebo/shaders/custom.h>  // §UPSCALE-2D：CAS 使用者 shader hook

// 放在 VK_USE_PLATFORM_WIN32_KHR 與 libplacebo 之後，vulkan.h 才會帶平台定義
#include "../pyrowave_decoder_bridge.h"  // §PYROWAVE-ZC：PyroWaveVkInterop

#include <atomic>
#include <vector>

#include "pacer/present_skip.h"  // §FRUC-SESSION：最小化時跳過畫圖與呈現

#include "upscale_auto.h"  // §UPSCALE-AUTO：依實測成本選放大檔位

class PlVkRenderer : public IFFmpegRenderer {
public:
    PlVkRenderer(bool hwaccel = false, IFFmpegRenderer *backendRenderer = nullptr);
    virtual ~PlVkRenderer() override;
    virtual bool initialize(PDECODER_PARAMETERS params) override;
    virtual bool prepareDecoderContext(AVCodecContext* context, AVDictionary** options) override;
    // §J.3.f — allocate AVHWFramesContext at get_format() time so ffmpeg's
    // *_vulkan hwaccels (h264_vulkan / hevc_vulkan / av1_vulkan) can finish
    // init.  Without this override, hwaccel init logs "A hardware frames or
    // device context is required" and falls back to SW decode.
    virtual bool prepareDecoderContextInGetFormat(AVCodecContext* context, AVPixelFormat pixelFormat) override;
    virtual void renderFrame(AVFrame* frame) override;
    virtual bool testRenderFrame(AVFrame* frame) override;
    virtual void waitToRender() override;
    virtual void cleanupRenderContext() override;
    virtual void notifyOverlayUpdated(Overlay::OverlayType) override;
    virtual bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO) override;
    virtual int getRendererAttributes() override;
    virtual int getDecoderColorspace() override;
    virtual int getDecoderColorRange() override;
    virtual int getDecoderCapabilities() override;
    virtual bool isPixelFormatSupported(int videoFormat, enum AVPixelFormat pixelFormat) override;
    virtual AVPixelFormat getPreferredPixelFormat(int videoFormat) override;

    // §UPSCALE-2D／§UPSCALE-AUTO：回傳目前這一幀實際使用的放大方式與量到的成本
    //（效能浮層顯示用）。
    virtual const char* getUpscalerName() const override;

    // §PYROWAVE-ZC：PyroWave 零複製。要在 initialize() 之前呼叫：建 device 時多開 PyroWave
    // 解碼器需要的功能，並建一個 FFmpeg Vulkan device context 給 bridge 配 AVVkFrame。
    void enablePyroWaveInterop() { m_PyroWaveInterop = true; }
    // initialize() 成功後取共用資訊；沒開啟或建立失敗時回 false（呼叫端改走拷貝版）
    bool getPyroWaveInterop(PyroWaveVkInterop* out);

private:
    static void pyroWaveLockQueue(void* opaque, uint32_t queueFamily, uint32_t index);
    static void pyroWaveUnlockQueue(void* opaque, uint32_t queueFamily, uint32_t index);
    bool createPyroWaveHwDeviceCtx();

    static void lockQueue(AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index);
    static void unlockQueue(AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index);
    static void overlayUploadComplete(void* opaque);

    bool mapAvFrameToPlacebo(const AVFrame *frame, pl_frame* mappedFrame);
    bool populateQueues(AVBufferRef* hwDeviceCtx, int videoFormat);
    bool chooseVulkanDevice(PDECODER_PARAMETERS params, bool hdrOutputRequired);
    bool tryInitializeDevice(VkPhysicalDevice device, VkPhysicalDeviceProperties* deviceProps,
                             PDECODER_PARAMETERS decoderParams, bool hdrOutputRequired);
    bool isExtensionSupportedByPhysicalDevice(VkPhysicalDevice device, const char* extensionName);
    bool isPresentModeSupportedByPhysicalDevice(VkPhysicalDevice device, VkPresentModeKHR presentMode);
    bool isColorSpaceSupportedByPhysicalDevice(VkPhysicalDevice device, VkColorSpaceKHR colorSpace);
    bool isSurfacePresentationSupportedByPhysicalDevice(VkPhysicalDevice device);

    // The backend renderer if we're frontend-only
    IFFmpegRenderer* m_Backend;
    bool m_HwAccelBackend;

    // SDL state
    SDL_Window* m_Window = nullptr;

    // The libplacebo rendering state
    pl_log m_Log = nullptr;
    pl_vk_inst m_PlVkInstance = nullptr;
    VkSurfaceKHR m_VkSurface = VK_NULL_HANDLE;
    pl_vulkan m_Vulkan = nullptr;
    pl_swapchain m_Swapchain = nullptr;
    pl_renderer m_Renderer = nullptr;
    pl_tex m_Textures[PL_MAX_PLANES] = {};
    pl_color_space m_LastColorspace = {};
    // §REVIEW-1213 H18：pl_swapchain_start_frame() 成功後一直持有 swapchain 鎖到 submit；
    // colorspace_hint 會再鎖同一把（POSIX 不可重入＝死結），還可能在有 frame 待送時重建 swapchain。
    // renderFrame 只記下來，等下一次 waitToRender() 在 start_frame 之前才套用。
    pl_color_space m_PendingColorspace = {};
    bool m_HasPendingColorspaceHint = false;

    // §UPSCALE-2D／§UPSCALE-AUTO（2026-12-02）：串流解析度 < 顯示解析度時的
    // 空間放大。每個檔位一份 pl_render_params；要不要用、用哪一檔由
    // m_AutoUpscale 依實際量到的 GPU 成本決定。等比或縮小仍走
    // pl_render_fast_params（雙線性），不多花任何 GPU 成本。
    pl_render_params m_TierParams[UpscaleAuto::TIER_COUNT] = {};
    bool m_IsIntegratedGpu = false;  // 只用於初始化 log；選檔位不再看硬體類型
    UpscaleAuto::Selector m_AutoUpscale;
    bool m_AutoConfigured = false;
    int m_StreamFps = 60;
    int m_UpscalingMode = 2;  // StreamingPreferences::UpscalingMode 的數值（0/1/2）
    bool m_LoggedUpscaler = false;
    std::atomic<bool> m_UpscaleActive { false };
    // §UPSCALE-2D：CAS（mpv hook 格式，由 libplacebo 解析）。所有含 CAS 的
    // 檔位共用同一個 hook；hook 必須活得比 render params 久，所以放成員。
    const pl_hook* m_CasHook = nullptr;
    const pl_hook* m_TierHooks[UpscaleAuto::TIER_COUNT] = {};

    // §UPSCALE-AUTO：libplacebo 沒有把 pl_timer 接進 pl_render_image，因此
    // 量測改用 Vulkan timestamp query，在 pl_render_image 前後各送一個
    // 極小的 command buffer；同一條 graphics queue 的提交有順序性，兩個
    // timestamp 之間就是這次 render pass 的 GPU 時間。
    void createUpscaleTimer();
    void destroyUpscaleTimer();
    void beginUpscaleTimer();
    void endUpscaleTimer();
    void pollUpscaleTimer();
    void prepareUpscaleTiers();
    VkQueryPool m_UsQueryPool = VK_NULL_HANDLE;
    VkCommandPool m_UsCmdPool = VK_NULL_HANDLE;
    VkCommandBuffer m_UsBeginCmd[3] = {};
    VkCommandBuffer m_UsEndCmd[3] = {};
    VkFence m_UsFence[3] = {};
    bool m_UsFencePending[3] = {};
    bool m_UsWasActive[3] = {};
    int m_UsTier[3] = { -1, -1, -1 };
    VkQueue m_UsQueue = VK_NULL_HANDLE;
    uint32_t m_UsSlot = 0;
    double m_UsNsPerTick = 1.0;
    bool m_UsReady = false;
    bool m_UsActiveThisFrame = false;
    PFN_vkCmdResetQueryPool m_UsCmdResetQueryPool = nullptr;
    PFN_vkCmdWriteTimestamp m_UsCmdWriteTimestamp = nullptr;
    PFN_vkBeginCommandBuffer m_UsBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer m_UsEndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer m_UsResetCommandBuffer = nullptr;
    PFN_vkResetFences m_UsResetFences = nullptr;
    PFN_vkQueueSubmit m_UsQueueSubmit = nullptr;
    PFN_vkWaitForFences m_UsWaitForFences = nullptr;
    PFN_vkGetQueryPoolResults m_UsGetQueryPoolResults = nullptr;

    // §SF-DRMSPLIT：第一張 DRM_PRIME 幀的描述子版面只記一次
    bool m_LoggedDrmPrimeLayout = false;

    // §SF-DMABUF-CACHE：DRM_PRIME 幀的 dmabuf 匯入快取（避開 SteamOS msm 匯入失敗路徑的 kernel Oops）。
    // 實作與說明在 plvk_common.h，2026-10-03 起和 XrVideo 共用同一份程式。
#ifdef HAVE_DRM
    PlvkCommon::DrmTexCache m_DrmTexCache{"[VIPLE-LNXFE]"};
#endif
    bool m_LoggedDrmCacheFallback = false;

    // §SF-PRESENT-STATS：和 d3d11va 同格式的 [VIPLE-PRESENT-Stats]（analyze_client_log.ps1 解析），
    // 間隔取相鄰兩次 pl_swapchain_submit_frame 成功的時間差。Linux／Steam Frame 原本量不到 stutter。
    std::vector<double> m_PresentIntervalsMs;
    std::vector<double> m_PresentSubmitMs;
    uint64_t m_LastSubmitNs = 0;
    uint64_t m_PresentLastLogNs = 0;
    uint32_t m_PresentLogWindows = 0;  // 已經寫過幾行，決定下一行隔 5 秒還是 30 秒
    uint32_t m_PresentTotal = 0;
    uint32_t m_PresentStatFlushes = 0;  // §LOGHYG-PRESENT-CUMUL
    void recordPresentStats(uint64_t submitBeginNs, uint64_t submitEndNs);

    // Pending swapchain state shared between waitToRender(), renderFrame(), and cleanupRenderContext()
    pl_swapchain_frame m_SwapchainFrame = {};
    bool m_HasPendingSwapchainFrame = false;
    // §FRUC-SESSION：最小化期間跳過畫圖與呈現。submit_frame 成功後、尚未 swap_buffers 收起的標記；
    // 最小化時先收起它，還原時才不會多等舊畫面。
    bool m_SwapchainFrameQueued = false;
    // §FRUC-SESSION：最小化與還原的狀態轉換（和 VkFruc／D3D11VA 同一個 PresentSkip::Gate）。
    PresentSkip::Gate m_PresentSkip;
    bool isWindowMinimized() const;
    void enterHiddenSwapchain();

    // Overlay state
    SDL_SpinLock m_OverlayLock = 0;
    struct {
        // The staging overlay state is copied here under the overlay lock in the render thread.
        //
        // These values can be safely read by the render thread outside of the overlay lock,
        // but the copy from stagingOverlay to overlay must only happen under the overlay
        // lock when hasStagingOverlay is true.
        bool hasOverlay;
        pl_overlay overlay;

        // This state is written by the overlay update thread
        //
        // NB: hasStagingOverlay may be false even if there is a staging overlay texture present,
        // because this is how the overlay update path indicates that the overlay is not currently
        // safe for the render thread to read.
        //
        // It is safe for the overlay update thread to write to stagingOverlay outside of the lock,
        // as long as hasStagingOverlay is false.
        bool hasStagingOverlay;
        pl_overlay stagingOverlay;
    } m_Overlays[Overlay::OverlayMax] = {};

    // Device context used for hwaccel decoders
    AVBufferRef* m_HwDeviceCtx = nullptr;

    // §PYROWAVE-ZC
    bool m_PyroWaveInterop = false;
    AVBufferRef* m_PyroWaveHwDeviceCtx = nullptr;

    // Vulkan functions we call directly
    PFN_vkDestroySurfaceKHR fn_vkDestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 fn_vkGetPhysicalDeviceQueueFamilyProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR fn_vkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR fn_vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkEnumeratePhysicalDevices fn_vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties fn_vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR fn_vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties fn_vkEnumerateDeviceExtensionProperties = nullptr;
};
