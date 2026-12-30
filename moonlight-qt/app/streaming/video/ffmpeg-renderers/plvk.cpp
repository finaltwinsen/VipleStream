#include "plvk.h"
#include "plvk_common.h"  // §VR M3a X2：與 XrRenderer 共用的純函式

#include "streaming/session.h"
#include "streaming/streamutils.h"
#include "settings/streamingpreferences.h"  // §REVIEW-1103：warp 的 edgeMvThreshold


// Implementation in plvk_c.c
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>

#include <SDL_vulkan.h>
#include "vkwindowsurface.h"  // §WIN-RESCUE

extern "C" {
#include <libavutil/hwcontext_vulkan.h>
#ifdef HAVE_DRM
#include <libavutil/hwcontext_drm.h>
#endif
}

#ifdef HAVE_DRM
#include <libdrm/drm_fourcc.h>
#include <sys/stat.h>
#endif

#include <vector>
#include <set>
#include <atomic>
#include <algorithm>
#include <chrono>

#ifndef VK_KHR_video_decode_av1
#define VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME "VK_KHR_video_decode_av1"
#define VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR ((VkVideoCodecOperationFlagBitsKHR)0x00000004)
#endif

#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(60, 26, 100)
static const char *k_OptionalDeviceExtensions[] = {
    /* Misc or required by other extensions */
    //VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
    VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
    VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
    VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
    VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
    VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,

    /* Imports/exports */
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
#ifdef Q_OS_WIN32
    VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#endif

    /* Video encoding/decoding */
    VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
#if LIBAVCODEC_VERSION_MAJOR >= 61
    VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, // FFmpeg 7.0 uses the official Khronos AV1 extension
#else
    "VK_MESA_video_decode_av1", // FFmpeg 6.1 uses the Mesa AV1 extension
#endif
};
#endif


void PlVkRenderer::lockQueue(struct AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index)
{
    auto me = (PlVkRenderer*)dev_ctx->user_opaque;
    me->m_Vulkan->lock_queue(me->m_Vulkan, queue_family, index);
}

void PlVkRenderer::unlockQueue(struct AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index)
{
    auto me = (PlVkRenderer*)dev_ctx->user_opaque;
    me->m_Vulkan->unlock_queue(me->m_Vulkan, queue_family, index);
}

void PlVkRenderer::overlayUploadComplete(void* opaque)
{
    SDL_FreeSurface((SDL_Surface*)opaque);
}

PlVkRenderer::PlVkRenderer(bool hwaccel, IFFmpegRenderer *backendRenderer) :
    IFFmpegRenderer(RendererType::Vulkan),
    m_Backend(backendRenderer),
    m_HwAccelBackend(hwaccel)
{
    bool ok;

    pl_log_params logParams = pl_log_default_params;
    logParams.log_cb = PlvkCommon::logCallback;
    logParams.log_level = (pl_log_level)qEnvironmentVariableIntValue("PLVK_LOG_LEVEL", &ok);
    if (!ok) {
#ifdef QT_DEBUG
        logParams.log_level = PL_LOG_DEBUG;
#else
        logParams.log_level = PL_LOG_WARN;
#endif
    }

    m_Log = pl_log_create(PL_API_VER, &logParams);
}

PlVkRenderer::~PlVkRenderer()
{
    // The render context must have been cleaned up by now
    SDL_assert(!m_HasPendingSwapchainFrame);


    if (m_Vulkan != nullptr) {
        for (int i = 0; i < (int)SDL_arraysize(m_Overlays); i++) {
            pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[i].overlay.tex);
            pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[i].stagingOverlay.tex);
        }

        for (int i = 0; i < (int)SDL_arraysize(m_Textures); i++) {
            pl_tex_destroy(m_Vulkan->gpu, &m_Textures[i]);
        }

#ifdef HAVE_DRM
        m_DrmTexCache.clear(m_Vulkan->gpu, "renderer destroyed");
#endif
    }

    // §UPSCALE-AUTO：timestamp 資源綁在 m_Vulkan 上，必須在 pl_vulkan_destroy 前放掉。
    destroyUpscaleTimer();

    // §UPSCALE-2D：CAS hook 必須在 renderer 與 GPU 之前釋放。
    if (m_CasHook != nullptr) {
        pl_mpv_user_shader_destroy(&m_CasHook);
    }
    pl_renderer_destroy(&m_Renderer);
    pl_swapchain_destroy(&m_Swapchain);
    // §PYROWAVE-ZC：綁同一個 VkDevice 的 FFmpeg device context 在 device 還活著時釋放。
    // 此時 bridge、Pacer 手上的 AVVkFrame 都已經在 FFmpegVideoDecoder::reset() 釋放完。
    av_buffer_unref(&m_PyroWaveHwDeviceCtx);

    pl_vulkan_destroy(&m_Vulkan);

    // This surface was created by SDL, so there's no libplacebo API to destroy it
    if (fn_vkDestroySurfaceKHR && m_VkSurface) {
        fn_vkDestroySurfaceKHR(m_PlVkInstance->instance, m_VkSurface, nullptr);
    }

    if (m_HwDeviceCtx != nullptr) {
        av_buffer_unref(&m_HwDeviceCtx);
    }

    pl_vk_inst_destroy(&m_PlVkInstance);

    // m_Log must always be the last object destroyed
    pl_log_destroy(&m_Log);
}

bool PlVkRenderer::chooseVulkanDevice(PDECODER_PARAMETERS params, bool hdrOutputRequired)
{
    uint32_t physicalDeviceCount = 0;
    fn_vkEnumeratePhysicalDevices(m_PlVkInstance->instance, &physicalDeviceCount, nullptr);
    std::vector<VkPhysicalDevice> physicalDevices(physicalDeviceCount);
    fn_vkEnumeratePhysicalDevices(m_PlVkInstance->instance, &physicalDeviceCount, physicalDevices.data());

    std::set<uint32_t> devicesTried;
    VkPhysicalDeviceProperties deviceProps;

    if (physicalDeviceCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "No Vulkan devices found!");
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    // First, try the first device in the list to support device selection layers
    // that put the user's preferred GPU in the first slot.
    fn_vkGetPhysicalDeviceProperties(physicalDevices[0], &deviceProps);
    if (tryInitializeDevice(physicalDevices[0], &deviceProps, params, hdrOutputRequired)) {
        return true;
    }
    devicesTried.emplace(0);

    // Next, we'll try to match an integrated GPU, since we want to minimize
    // power consumption and inter-GPU copies.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (deviceProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
                return true;
            }
            devicesTried.emplace(i);
        }
    }

    // Next, we'll try to match a discrete GPU.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (deviceProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
                return true;
            }
            devicesTried.emplace(i);
        }
    }

    // Finally, we'll try matching any non-software device.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
            return true;
        }
        devicesTried.emplace(i);
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "No suitable %sVulkan devices found!",
                 hdrOutputRequired ? "HDR-capable " : "");
    return false;
}

bool PlVkRenderer::tryInitializeDevice(VkPhysicalDevice device, VkPhysicalDeviceProperties* deviceProps,
                                       PDECODER_PARAMETERS decoderParams, bool hdrOutputRequired)
{
    // Check the Vulkan API version first to ensure it meets libplacebo's minimum
    if (deviceProps->apiVersion < PL_VK_MIN_VERSION) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not meet minimum Vulkan version",
                    deviceProps->deviceName);
        return false;
    }

#ifdef Q_OS_WIN32
    // Intel's Windows drivers seem to have interoperability issues as of FFmpeg 7.0.1
    // when using Vulkan Video decoding. Since they also expose HEVC REXT profiles using
    // D3D11VA, let's reject them here so we can select a different Vulkan device or
    // just allow D3D11VA to take over.
    if (m_HwAccelBackend && deviceProps->vendorID == 0x8086 && !qEnvironmentVariableIntValue("PLVK_ALLOW_INTEL")) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Skipping Intel GPU for Vulkan Video due to broken drivers");
        return false;
    }
#endif

    // If we're acting as the decoder backend, we need a physical device with Vulkan video support
    if (m_HwAccelBackend) {
        const char* videoDecodeExtension;

        if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_H264) {
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME;
        }
        else if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_H265) {
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME;
        }
        else if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_AV1) {
            // FFmpeg 6.1 implemented an early Mesa extension for Vulkan AV1 decoding.
            // FFmpeg 7.0 replaced that implementation with one based on the official extension.
#if LIBAVCODEC_VERSION_MAJOR >= 61
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME;
#else
            videoDecodeExtension = "VK_MESA_video_decode_av1";
#endif
        }
        else {
            SDL_assert(false);
            return false;
        }

        if (!isExtensionSupportedByPhysicalDevice(device, videoDecodeExtension)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Vulkan device '%s' does not support %s",
                        deviceProps->deviceName,
                        videoDecodeExtension);
            return false;
        }
    }

    if (!isSurfacePresentationSupportedByPhysicalDevice(device)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not support presenting on window surface",
                    deviceProps->deviceName);
        return false;
    }

    if (hdrOutputRequired && !isColorSpaceSupportedByPhysicalDevice(device, VK_COLOR_SPACE_HDR10_ST2084_EXT)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not support HDR10 (ST.2084 PQ)",
                    deviceProps->deviceName);
        return false;
    }

    // Avoid software GPUs
    if (deviceProps->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && qgetenv("PLVK_ALLOW_SOFTWARE") != "1") {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' is a (probably slow) software renderer. Set PLVK_ALLOW_SOFTWARE=1 to allow using this device.",
                    deviceProps->deviceName);
        return false;
    }

    pl_vulkan_params vkParams = pl_vulkan_default_params;
    vkParams.instance = m_PlVkInstance->instance;
    vkParams.get_proc_addr = m_PlVkInstance->get_proc_addr;
    vkParams.surface = m_VkSurface;
    vkParams.device = device;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 26, 100)
    vkParams.opt_extensions = av_vk_get_optional_device_extensions(&vkParams.num_opt_extensions);
#else
    vkParams.opt_extensions = k_OptionalDeviceExtensions;
    vkParams.num_opt_extensions = SDL_arraysize(k_OptionalDeviceExtensions);
#endif
    vkParams.extra_queues = m_HwAccelBackend ? VK_QUEUE_FLAG_BITS_MAX_ENUM : 0;

    // §PYROWAVE-ZC：PyroWave 解碼器（compute path）需要的功能。libplacebo 只在硬體支援時開，
    // 不支援就維持關閉；之後 pyrowave_decoder_create 會失敗、bridge 自動退回拷貝版。
    VkPhysicalDeviceVulkan13Features pwVk13 = {};
    pwVk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    pwVk13.subgroupSizeControl = VK_TRUE;
    pwVk13.computeFullSubgroups = VK_TRUE;
    pwVk13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features pwVk12 = {};
    pwVk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    pwVk12.pNext = &pwVk13;
    pwVk12.storageBuffer8BitAccess = VK_TRUE;
    pwVk12.shaderFloat16 = VK_TRUE;
    pwVk12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan11Features pwVk11 = {};
    pwVk11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    pwVk11.pNext = &pwVk12;
    pwVk11.storageBuffer16BitAccess = VK_TRUE;
    VkPhysicalDeviceFeatures2 pwFeatures = {};
    pwFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    pwFeatures.pNext = &pwVk11;
    pwFeatures.features.shaderInt16 = VK_TRUE;
    pwFeatures.features.shaderStorageImageExtendedFormats = VK_TRUE;
    pwFeatures.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    if (m_PyroWaveInterop) {
        vkParams.features = &pwFeatures;
    }

    m_Vulkan = pl_vulkan_create(m_Log, &vkParams);
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 26, 100)
    av_free((void*)vkParams.opt_extensions);
#endif
    if (m_Vulkan == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_vulkan_create() failed for '%s'",
                     deviceProps->deviceName);
        return false;
    }

    m_IsIntegratedGpu = (deviceProps->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Vulkan rendering device chosen: %s (%s)",
                deviceProps->deviceName,
                m_IsIntegratedGpu ? "integrated GPU" : "discrete/other GPU");
    return true;
}

bool PlVkRenderer::isExtensionSupportedByPhysicalDevice(VkPhysicalDevice device, const char *extensionName)
{
    uint32_t extensionCount = 0;
    fn_vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    fn_vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data());

    for (const VkExtensionProperties& extension : extensions) {
        if (strcmp(extension.extensionName, extensionName) == 0) {
            return true;
        }
    }

    return false;
}

#define POPULATE_FUNCTION(name) \
    fn_##name = (PFN_##name)m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, #name); \
    if (fn_##name == nullptr) { \
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, \
                     "Missing required Vulkan function: " #name); \
        return false; \
    }

bool PlVkRenderer::initialize(PDECODER_PARAMETERS params)
{
    m_Window = params->window;

    unsigned int instanceExtensionCount = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(params->window, &instanceExtensionCount, nullptr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_Vulkan_GetInstanceExtensions() #1 failed: %s",
                     SDL_GetError());
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    std::vector<const char*> instanceExtensions(instanceExtensionCount);
    if (!SDL_Vulkan_GetInstanceExtensions(params->window, &instanceExtensionCount, instanceExtensions.data())) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_Vulkan_GetInstanceExtensions() #2 failed: %s",
                     SDL_GetError());
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    pl_vk_inst_params vkInstParams = pl_vk_inst_default_params;
    {
        vkInstParams.debug_extra = !!qEnvironmentVariableIntValue("PLVK_DEBUG_EXTRA");
        vkInstParams.debug = vkInstParams.debug_extra || !!qEnvironmentVariableIntValue("PLVK_DEBUG");
    }
    vkInstParams.get_proc_addr = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    vkInstParams.extensions = instanceExtensions.data();
    vkInstParams.num_extensions = (int)instanceExtensions.size();
    m_PlVkInstance = pl_vk_inst_create(m_Log, &vkInstParams);
    if (m_PlVkInstance == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_vk_inst_create() failed");
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    // Lookup all Vulkan functions we require
    POPULATE_FUNCTION(vkDestroySurfaceKHR);
    POPULATE_FUNCTION(vkGetPhysicalDeviceQueueFamilyProperties2);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfacePresentModesKHR);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfaceFormatsKHR);
    POPULATE_FUNCTION(vkEnumeratePhysicalDevices);
    POPULATE_FUNCTION(vkGetPhysicalDeviceProperties);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfaceSupportKHR);
    POPULATE_FUNCTION(vkEnumerateDeviceExtensionProperties);

    if (!viple_create_window_surface(params->window, m_PlVkInstance->instance, m_PlVkInstance->get_proc_addr, &m_VkSurface)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_Vulkan_CreateSurface() failed: %s",
                     SDL_GetError());
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    // Enumerate physical devices and choose one that is suitable for our needs.
    //
    // For HDR streaming, we try to find an HDR-capable Vulkan device first then
    // try another search without the HDR requirement if the first attempt fails.
    if (!chooseVulkanDevice(params, params->videoFormat & VIDEO_FORMAT_MASK_10BIT) &&
        (!(params->videoFormat & VIDEO_FORMAT_MASK_10BIT) || !chooseVulkanDevice(params, false))) {
        return false;
    }

    VkPresentModeKHR presentMode;
    if (params->enableVsync) {
        // FIFO mode improves frame pacing compared with Mailbox, especially for
        // platforms like X11 that lack a VSyncSource implementation for Pacer.
        presentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
    else {
        // We want immediate mode for V-Sync disabled if possible
        if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_IMMEDIATE_KHR)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Using Immediate present mode with V-Sync disabled");
            presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Immediate present mode is not supported by the Vulkan driver. Latency may be higher than normal with V-Sync disabled.");

            // FIFO Relaxed can tear if the frame is running late
            if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_FIFO_RELAXED_KHR)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using FIFO Relaxed present mode with V-Sync disabled");
                presentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
            }
            // Mailbox at least provides non-blocking behavior
            else if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_MAILBOX_KHR)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using Mailbox present mode with V-Sync disabled");
                presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            }
            // FIFO is always supported
            else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using FIFO present mode with V-Sync disabled");
                presentMode = VK_PRESENT_MODE_FIFO_KHR;
            }
        }
    }

    pl_vulkan_swapchain_params vkSwapchainParams = {};
    vkSwapchainParams.surface = m_VkSurface;
    vkSwapchainParams.present_mode = presentMode;
    vkSwapchainParams.swapchain_depth = 1; // No queued frames
#if PL_API_VER >= 338
    vkSwapchainParams.disable_10bit_sdr = true; // Some drivers don't dither 10-bit SDR output correctly
#endif
    m_Swapchain = pl_vulkan_create_swapchain(m_Vulkan, &vkSwapchainParams);
    if (m_Swapchain == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_vulkan_create_swapchain() failed");
        return false;
    }

    m_Renderer = pl_renderer_create(m_Log, m_Vulkan->gpu);
    if (m_Renderer == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_renderer_create() failed");
        return false;
    }

    // §UPSCALE-AUTO（2026-12-02）：先準備每個檔位的 render params，實際要用
    // 哪一檔由 renderFrame() 的 Selector 依量到的 GPU 成本決定。這裡不再看
    // 「獨立顯卡／內顯」——那是 U4 的舊做法，違反使用者「依訊號不依硬體類型」
    // 的原則。設定頁只決定上限：品質＝全部、平衡＝Catmull-Rom、關閉＝雙線性。
    m_StreamFps = params->frameRate > 0 ? params->frameRate : 60;
    prepareUpscaleTiers();

    // We only need an hwaccel device context if we're going to act as the backend renderer too
    if (m_HwAccelBackend) {
        m_HwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
        if (m_HwDeviceCtx == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN) failed");
            return false;
        }

        auto hwDeviceContext = ((AVHWDeviceContext *)m_HwDeviceCtx->data);
        hwDeviceContext->user_opaque = this; // Used by lockQueue()/unlockQueue()

        auto vkDeviceContext = (AVVulkanDeviceContext*)((AVHWDeviceContext *)m_HwDeviceCtx->data)->hwctx;
        vkDeviceContext->get_proc_addr = m_PlVkInstance->get_proc_addr;
        vkDeviceContext->inst = m_PlVkInstance->instance;
        vkDeviceContext->phys_dev = m_Vulkan->phys_device;
        vkDeviceContext->act_dev = m_Vulkan->device;
        vkDeviceContext->device_features = *m_Vulkan->features;
        vkDeviceContext->enabled_inst_extensions = m_PlVkInstance->extensions;
        vkDeviceContext->nb_enabled_inst_extensions = m_PlVkInstance->num_extensions;
        vkDeviceContext->enabled_dev_extensions = m_Vulkan->extensions;
        vkDeviceContext->nb_enabled_dev_extensions = m_Vulkan->num_extensions;
#if LIBAVUTIL_VERSION_INT > AV_VERSION_INT(58, 9, 100)
        vkDeviceContext->lock_queue = lockQueue;
        vkDeviceContext->unlock_queue = unlockQueue;
#endif

        // Populate the device queues for decoding this video format
        // §REVIEW-1215 R062：populateQueues 會拒絕超過 qf[64] 的裝置，這裡要把失敗傳出去。
        if (!populateQueues(m_HwDeviceCtx, params->videoFormat)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "populateQueues() failed for the selected Vulkan device");
            return false;
        }

        int err = av_hwdevice_ctx_init(m_HwDeviceCtx);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_init() failed: %d",
                         err);
            return false;
        }
    }

    // §PYROWAVE-ZC：失敗不致命，getPyroWaveInterop() 會回 false、呼叫端改走拷貝版
    if (m_PyroWaveInterop && !createPyroWaveHwDeviceCtx()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PYROWAVE-ZC] FFmpeg Vulkan device context for PyroWave failed; copy path will be used");
    }


    // §UPSCALE-AUTO：建立 GPU timestamp 量測資源並啟動選擇器。
    createUpscaleTimer();
    {
        auto prefs = StreamingPreferences::get();
        const int mode = prefs ? (int)prefs->upscalingMode : (int)StreamingPreferences::US_QUALITY;
        m_UpscalingMode = mode;
        static const UpscaleAuto::Candidate kCands[] = {
            { UpscaleAuto::TIER_EWA_LANCZOS_CAS, "EWA Lanczos + CAS" },
            { UpscaleAuto::TIER_SPLINE36_CAS,    "Spline36 + CAS" },
            { UpscaleAuto::TIER_CATMULL_ROM_CAS, "Catmull-Rom + CAS" },
            { UpscaleAuto::TIER_CATMULL_ROM,     "Catmull-Rom" },
            { UpscaleAuto::TIER_BILINEAR,        "bilinear" },
        };
        // libplacebo 的 render pass 含 tone mapping／dither 等固定成本，
        // 先用雙線性量一次基線，候選成本＝總時間－基線。
        m_AutoUpscale.configure(mode, m_StreamFps, kCands,
                                (int)(sizeof(kCands) / sizeof(kCands[0])),
                                "libplacebo", m_UsReady, true);
        m_AutoConfigured = true;
    }

    return true;
}

// §UPSCALE-AUTO：建立 timestamp query、command pool 與 3 組 command buffer／fence。
// 失敗時 m_UsReady=false，Selector 會退回保守的固定檔位並在 log 說明。
void PlVkRenderer::createUpscaleTimer()
{
    if (m_UsReady || m_Vulkan == nullptr) {
        return;
    }
    auto pfnGetDeviceProcAddr = m_PlVkInstance
        ? (PFN_vkGetDeviceProcAddr)m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetDeviceProcAddr")
        : nullptr;
    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return pfnGetDeviceProcAddr ? pfnGetDeviceProcAddr(m_Vulkan->device, name) : nullptr;
    };
    auto pfnCreateQueryPool   = (PFN_vkCreateQueryPool)getDevProc("vkCreateQueryPool");
    auto pfnCreateCommandPool = (PFN_vkCreateCommandPool)getDevProc("vkCreateCommandPool");
    auto pfnAllocateCmdBufs   = (PFN_vkAllocateCommandBuffers)getDevProc("vkAllocateCommandBuffers");
    auto pfnCreateFence       = (PFN_vkCreateFence)getDevProc("vkCreateFence");
    auto pfnGetQueue          = (PFN_vkGetDeviceQueue)getDevProc("vkGetDeviceQueue");
    m_UsCmdResetQueryPool     = (PFN_vkCmdResetQueryPool)getDevProc("vkCmdResetQueryPool");
    m_UsCmdWriteTimestamp     = (PFN_vkCmdWriteTimestamp)getDevProc("vkCmdWriteTimestamp");
    m_UsBeginCommandBuffer    = (PFN_vkBeginCommandBuffer)getDevProc("vkBeginCommandBuffer");
    m_UsEndCommandBuffer      = (PFN_vkEndCommandBuffer)getDevProc("vkEndCommandBuffer");
    m_UsResetCommandBuffer    = (PFN_vkResetCommandBuffer)getDevProc("vkResetCommandBuffer");
    m_UsResetFences           = (PFN_vkResetFences)getDevProc("vkResetFences");
    m_UsQueueSubmit           = (PFN_vkQueueSubmit)getDevProc("vkQueueSubmit");
    m_UsWaitForFences         = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    m_UsGetQueryPoolResults   = (PFN_vkGetQueryPoolResults)getDevProc("vkGetQueryPoolResults");
    auto pfnGetPhysProps      = (PFN_vkGetPhysicalDeviceProperties)
        (m_PlVkInstance ? m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance,
                                                       "vkGetPhysicalDeviceProperties") : nullptr);
    if (!pfnCreateQueryPool || !pfnCreateCommandPool || !pfnAllocateCmdBufs ||
        !pfnCreateFence || !pfnGetQueue || !pfnGetPhysProps ||
        !m_UsCmdResetQueryPool || !m_UsCmdWriteTimestamp || !m_UsBeginCommandBuffer ||
        !m_UsEndCommandBuffer || !m_UsResetCommandBuffer || !m_UsResetFences ||
        !m_UsQueueSubmit || !m_UsWaitForFences || !m_UsGetQueryPoolResults) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto libplacebo: Vulkan timer entry points missing; "
                    "adaptive probing disabled");
        return;
    }

    VkPhysicalDeviceProperties props = {};
    pfnGetPhysProps(m_Vulkan->phys_device, &props);
    m_UsNsPerTick = (double)props.limits.timestampPeriod;
    if (m_UsNsPerTick <= 0.0) {
        m_UsNsPerTick = 1.0;
    }

    VkQueryPoolCreateInfo qpCi = {};
    qpCi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpCi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpCi.queryCount = 2 * 3;
    if (pfnCreateQueryPool(m_Vulkan->device, &qpCi, nullptr, &m_UsQueryPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto libplacebo: vkCreateQueryPool failed; "
                    "adaptive probing disabled");
        m_UsQueryPool = VK_NULL_HANDLE;
        return;
    }

    VkCommandPoolCreateInfo cpCi = {};
    cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpCi.queueFamilyIndex = m_Vulkan->queue_graphics.index;
    if (pfnCreateCommandPool(m_Vulkan->device, &cpCi, nullptr, &m_UsCmdPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto libplacebo: vkCreateCommandPool failed; "
                    "adaptive probing disabled");
        destroyUpscaleTimer();
        return;
    }

    for (int i = 0; i < 3; i++) {
        VkCommandBufferAllocateInfo cbAi = {};
        cbAi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbAi.commandPool = m_UsCmdPool;
        cbAi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbAi.commandBufferCount = 2;
        VkCommandBuffer cbs[2] = {};
        if (pfnAllocateCmdBufs(m_Vulkan->device, &cbAi, cbs) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto libplacebo: vkAllocateCommandBuffers failed; "
                        "adaptive probing disabled");
            destroyUpscaleTimer();
            return;
        }
        m_UsBeginCmd[i] = cbs[0];
        m_UsEndCmd[i] = cbs[1];

        VkFenceCreateInfo fCi = {};
        fCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (pfnCreateFence(m_Vulkan->device, &fCi, nullptr, &m_UsFence[i]) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto libplacebo: vkCreateFence failed; "
                        "adaptive probing disabled");
            destroyUpscaleTimer();
            return;
        }
        m_UsFencePending[i] = false;
    }

    pfnGetQueue(m_Vulkan->device, m_Vulkan->queue_graphics.index, 0, &m_UsQueue);
    if (m_UsQueue == VK_NULL_HANDLE) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto libplacebo: vkGetDeviceQueue failed; "
                    "adaptive probing disabled");
        destroyUpscaleTimer();
        return;
    }

    m_UsReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-UPSCALE] auto libplacebo: GPU timestamp timer ready (%.2f ns/tick)",
                (double)m_UsNsPerTick);
}

void PlVkRenderer::destroyUpscaleTimer()
{
    if (m_Vulkan == nullptr) {
        return;
    }
    auto pfnGetDeviceProcAddr = m_PlVkInstance
        ? (PFN_vkGetDeviceProcAddr)m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetDeviceProcAddr")
        : nullptr;
    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return pfnGetDeviceProcAddr ? pfnGetDeviceProcAddr(m_Vulkan->device, name) : nullptr;
    };
    auto pfnDestroyQueryPool = (PFN_vkDestroyQueryPool)getDevProc("vkDestroyQueryPool");
    auto pfnDestroyCommandPool = (PFN_vkDestroyCommandPool)getDevProc("vkDestroyCommandPool");
    auto pfnDestroyFence = (PFN_vkDestroyFence)getDevProc("vkDestroyFence");
    auto pfnWaitFences = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    if (pfnWaitFences) {
        for (int i = 0; i < 3; i++) {
            if (m_UsFence[i] && m_UsFencePending[i]) {
                pfnWaitFences(m_Vulkan->device, 1, &m_UsFence[i], VK_TRUE, UINT64_MAX);
                m_UsFencePending[i] = false;
            }
        }
    }
    if (pfnDestroyFence) {
        for (int i = 0; i < 3; i++) {
            if (m_UsFence[i]) {
                pfnDestroyFence(m_Vulkan->device, m_UsFence[i], nullptr);
                m_UsFence[i] = VK_NULL_HANDLE;
            }
        }
    }
    if (pfnDestroyQueryPool && m_UsQueryPool) {
        pfnDestroyQueryPool(m_Vulkan->device, m_UsQueryPool, nullptr);
        m_UsQueryPool = VK_NULL_HANDLE;
    }
    if (pfnDestroyCommandPool && m_UsCmdPool) {
        pfnDestroyCommandPool(m_Vulkan->device, m_UsCmdPool, nullptr);
        m_UsCmdPool = VK_NULL_HANDLE;
    }
    m_UsReady = false;
}

void PlVkRenderer::pollUpscaleTimer()
{
    if (!m_UsReady) {
        return;
    }
    const uint32_t slot = m_UsSlot;
    if (m_UsFencePending[slot]) {
        if (m_UsWaitForFences(m_Vulkan->device, 1, &m_UsFence[slot],
                              VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            return;
        }
        m_UsFencePending[slot] = false;
        m_UsResetFences(m_Vulkan->device, 1, &m_UsFence[slot]);
    }
    if (!m_UsWasActive[slot] || m_UsTier[slot] != m_AutoUpscale.currentTier()) {
        return;
    }
    uint64_t data[2] = {};
    const VkResult vr = m_UsGetQueryPoolResults(
        m_Vulkan->device, m_UsQueryPool, slot * 2, 2,
        sizeof(data), data, sizeof(uint64_t),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (vr == VK_SUCCESS && data[1] > data[0]) {
        m_AutoUpscale.reportCost((uint64_t)((double)(data[1] - data[0]) * m_UsNsPerTick));
    }
}

void PlVkRenderer::beginUpscaleTimer()
{
    m_UsActiveThisFrame = false;
    if (!m_UsReady) {
        return;
    }
    m_UsSlot = (m_UsSlot + 1) % 3;
    pollUpscaleTimer();

    const uint32_t slot = m_UsSlot;
    VkCommandBuffer cmd = m_UsBeginCmd[slot];
    m_UsResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_UsBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
        return;
    }
    m_UsCmdResetQueryPool(cmd, m_UsQueryPool, slot * 2, 2);
    m_UsCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_UsQueryPool, slot * 2);
    if (m_UsEndCommandBuffer(cmd) != VK_SUCCESS) {
        return;
    }

    // 先把 libplacebo 先前排入的命令送出去，後面的 timestamp 才會落在
    // 這一幀 render pass 的前面。
    pl_gpu_flush(m_Vulkan->gpu);
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_graphics.index, 0);
    const VkResult vr = m_UsQueueSubmit(m_UsQueue, 1, &si, VK_NULL_HANDLE);
    m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_graphics.index, 0);
    if (vr != VK_SUCCESS) {
        return;
    }
    m_UsWasActive[slot] = true;
    m_UsTier[slot] = m_AutoUpscale.currentTier();
    m_UsActiveThisFrame = true;
}

void PlVkRenderer::endUpscaleTimer()
{
    if (!m_UsReady || !m_UsActiveThisFrame) {
        return;
    }
    const uint32_t slot = m_UsSlot;
    VkCommandBuffer cmd = m_UsEndCmd[slot];
    m_UsResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_UsBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
        return;
    }
    m_UsCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_UsQueryPool, slot * 2 + 1);
    if (m_UsEndCommandBuffer(cmd) != VK_SUCCESS) {
        return;
    }

    // render pass 的 commands 還在 libplacebo 的 buffer 裡，先 flush 再送
    // 結束 timestamp，兩個 timestamp 之間才會包含這一幀的畫面工作。
    pl_gpu_flush(m_Vulkan->gpu);
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    m_UsResetFences(m_Vulkan->device, 1, &m_UsFence[slot]);
    m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_graphics.index, 0);
    const VkResult vr = m_UsQueueSubmit(m_UsQueue, 1, &si, m_UsFence[slot]);
    m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_graphics.index, 0);
    if (vr == VK_SUCCESS) {
        m_UsFencePending[slot] = true;
    }
    m_UsActiveThisFrame = false;
}

const char* PlVkRenderer::getUpscalerName() const
{
    // 非放大時走雙線性快路徑，浮層照實顯示。
    if (!m_UpscaleActive.load(std::memory_order_relaxed)) {
        return "bilinear";
    }
    return m_AutoUpscale.displayText();
}

void PlVkRenderer::prepareUpscaleTiers()
{
    static const char kCasShader[] = R"(
//!DESC VipleStream CAS 0.5 (contrast adaptive sharpen)
//!HOOK MAIN
//!BIND HOOKED
vec4 hook() {
    vec4 e = HOOKED_texOff(0.0);
    vec4 b = HOOKED_texOff(vec2(0.0, -1.0));
    vec4 d = HOOKED_texOff(vec2(-1.0, 0.0));
    vec4 f = HOOKED_texOff(vec2(1.0, 0.0));
    vec4 h = HOOKED_texOff(vec2(0.0, 1.0));
    vec3 mn = min(min(b.rgb, d.rgb), min(f.rgb, min(h.rgb, e.rgb)));
    vec3 mx = max(max(b.rgb, d.rgb), max(f.rgb, max(h.rgb, e.rgb)));
    vec3 amp = clamp(min(mn, vec3(2.0) - mx) / max(mx, vec3(0.001)), 0.0, 1.0);
    float peak = -1.0 / mix(8.0, 5.0, 0.5);
    vec3 wt = amp * peak;
    vec3 outrgb = (b.rgb * wt + d.rgb * wt + f.rgb * wt + h.rgb * wt + e.rgb) / (1.0 + 4.0 * wt);
    return vec4(clamp(outrgb, 0.0, 1.0), e.a);
}
)";
    m_CasHook = pl_mpv_user_shader_parse(m_Vulkan->gpu, kCasShader, sizeof(kCasShader) - 1);
    if (m_CasHook == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] CAS hook parse failed; CAS tiers fall back to the base upscaler");
    }

    for (int t = 0; t < UpscaleAuto::TIER_COUNT; t++) {
        m_TierParams[t] = pl_render_fast_params;
        m_TierHooks[t] = nullptr;
        const bool cas = (t == UpscaleAuto::TIER_EWA_LANCZOS_CAS ||
                          t == UpscaleAuto::TIER_SPLINE36_CAS ||
                          t == UpscaleAuto::TIER_CATMULL_ROM_CAS) && m_CasHook != nullptr;
        if (cas) {
            m_TierHooks[t] = m_CasHook;
            m_TierParams[t].hooks = &m_TierHooks[t];
            m_TierParams[t].num_hooks = 1;
        }
        switch (t) {
        case UpscaleAuto::TIER_EWA_LANCZOS_CAS:
            m_TierParams[t].upscaler = &pl_filter_ewa_lanczos;
            m_TierParams[t].antiringing_strength = 0.8f;
            break;
        case UpscaleAuto::TIER_SPLINE36_CAS:
            m_TierParams[t].upscaler = &pl_filter_spline36;
            m_TierParams[t].antiringing_strength = 0.8f;
            break;
        case UpscaleAuto::TIER_CATMULL_ROM_CAS:
        case UpscaleAuto::TIER_CATMULL_ROM:
            m_TierParams[t].upscaler = &pl_filter_catmull_rom;
            m_TierParams[t].antiringing_strength = 0.8f;
            break;
        default:
            break;  // 雙線性：維持 pl_render_fast_params
        }
    }
}

bool PlVkRenderer::prepareDecoderContext(AVCodecContext *context, AVDictionary **)
{
    if (m_HwAccelBackend) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Using Vulkan video decoding");

        context->hw_device_ctx = av_buffer_ref(m_HwDeviceCtx);
        if (context->hw_device_ctx == nullptr) {  // §REVIEW-1215 SV-R058：配置失敗要回 false，不能當成功
            return false;
        }
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Using Vulkan renderer");
    }

    return true;
}

bool PlVkRenderer::prepareDecoderContextInGetFormat(AVCodecContext *context,
                                                   AVPixelFormat pixelFormat)
{
    // Only relevant for the hwaccel-backend mode; passthrough/render-only
    // mode doesn't pick AV_PIX_FMT_VULKAN at get_format() time.
    if (!m_HwAccelBackend) {
        return true;
    }

    // §J.3.f — mirrors D3D11VARenderer::prepareDecoderContextInGetFormat.
    // ffmpeg 8.1's *_vulkan hwaccels need AVCodecContext::hw_frames_ctx
    // populated by the time get_format() returns AV_PIX_FMT_VULKAN; otherwise
    // the per-codec hwaccel init logs "A hardware frames or device context is
    // required for hardware accelerated decoding" and the decoder falls back
    // to SW.  ffmpeg-CLI's `-hwaccel_output_format vulkan` does this same
    // dance internally; we replicate it here for the moonlight pipeline.
    av_buffer_unref(&context->hw_frames_ctx);

    int err = avcodec_get_hw_frames_parameters(context, m_HwDeviceCtx,
                                                pixelFormat, &context->hw_frames_ctx);
    if (err < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VK-VIDEO] §J.3.f avcodec_get_hw_frames_parameters() failed: %d",
                     err);
        return false;
    }

    auto framesContext = (AVHWFramesContext*)context->hw_frames_ctx->data;
    // Mirror ff_decode_get_hw_frames_ctx() default — extra 3 frames headroom.
    if (framesContext->initial_pool_size) {
        framesContext->initial_pool_size += 3;
    }

    err = av_hwframe_ctx_init(context->hw_frames_ctx);
    if (err < 0) {
        av_buffer_unref(&context->hw_frames_ctx);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-VK-VIDEO] §J.3.f av_hwframe_ctx_init() failed: %d",
                     err);
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-VIDEO] §J.3.f hw_frames_ctx initialised "
                "(format=%d, sw_format=%d, %dx%d, pool=%d) — vulkan hwaccel ready",
                framesContext->format, framesContext->sw_format,
                framesContext->width, framesContext->height,
                framesContext->initial_pool_size);
    return true;
}

// §SF-DRMSPLIT：DRM_PRIME 單 layer 兩平面的改寫移到 plvk_common（XrRenderer 共用）。
// §SF-DMABUF-CACHE：dmabuf 匯入快取 2026-10-03 移到 plvk_common 的 DrmTexCache（XrVideo 共用）。

bool PlVkRenderer::mapAvFrameToPlacebo(const AVFrame *frame, pl_frame* mappedFrame)
{
    const AVFrame* mapSource = frame;
#ifdef HAVE_DRM
    AVFrame* splitFrame = nullptr;
    if (frame->format == AV_PIX_FMT_DRM_PRIME) {
        const char* outcome;
        splitFrame = PlvkCommon::splitDrmPrimeLayers(frame, &outcome);
        if (!m_LoggedDrmPrimeLayout) {
            // layers[0]、objects[0] 是描述子裡的固定陣列，nb_* 為 0 時讀它們也不會越界
            auto drm = (const AVDRMFrameDescriptor*)frame->data[0];
            if (drm != nullptr) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-LNXFE] DRM_PRIME layout: layers=%d planes0=%d fourcc=0x%08x "
                            "objects=%d mod=0x%llx -> %s",
                            drm->nb_layers, drm->layers[0].nb_planes, drm->layers[0].format,
                            drm->nb_objects, (unsigned long long)drm->objects[0].format_modifier,
                            outcome);
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-LNXFE] DRM_PRIME frame without descriptor");
            }
            m_LoggedDrmPrimeLayout = true;
        }
        if (splitFrame != nullptr) {
            mapSource = splitFrame;
        }
    }
#endif

    bool mapped = false;
#ifdef HAVE_DRM
    if (frame->format == AV_PIX_FMT_DRM_PRIME) {
        mapped = m_DrmTexCache.map(m_Vulkan->gpu, mapSource, mappedFrame);
        if (!mapped && !m_LoggedDrmCacheFallback) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-LNXFE] dmabuf cache not applicable, using pl_map_avframe_ex");
            m_LoggedDrmCacheFallback = true;
        }
    }
#endif
    if (!mapped) {
        pl_avframe_params mapParams = {};
        mapParams.frame = mapSource;
        mapParams.tex = m_Textures;
        mapped = pl_map_avframe_ex(m_Vulkan->gpu, mappedFrame, &mapParams);
    }
#ifdef HAVE_DRM
    // libplacebo 已經 clone 自己的一份（成功時持有到 pl_unmap_avframe、失敗時已釋放）
    av_frame_free(&splitFrame);
#endif
    if (!mapped) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_map_avframe_ex() failed");
        // 同上：崩潰追查期間同步留一行（非同步 log 可能來不及寫出）
        fprintf(stderr, "[VIPLE-LNXFE] mapAvFrameToPlacebo failed (format=%d)\n", frame->format);
        fflush(stderr);
        return false;
    }

    PlvkCommon::fixupMappedFrame(frame, mappedFrame);

    return true;
}

void PlVkRenderer::pyroWaveLockQueue(void* opaque, uint32_t queueFamily, uint32_t index)
{
    auto me = (PlVkRenderer*)opaque;
    me->m_Vulkan->lock_queue(me->m_Vulkan, queueFamily, index);
}

void PlVkRenderer::pyroWaveUnlockQueue(void* opaque, uint32_t queueFamily, uint32_t index)
{
    auto me = (PlVkRenderer*)opaque;
    me->m_Vulkan->unlock_queue(me->m_Vulkan, queueFamily, index);
}

bool PlVkRenderer::createPyroWaveHwDeviceCtx()
{
    if (m_HwAccelBackend) {
        // 已經有給硬體解碼用的 device context，共用它就好
        m_PyroWaveHwDeviceCtx = av_buffer_ref(m_HwDeviceCtx);
        return m_PyroWaveHwDeviceCtx != nullptr;
    }

    m_PyroWaveHwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (m_PyroWaveHwDeviceCtx == nullptr) {
        return false;
    }

    auto hwDeviceContext = (AVHWDeviceContext *)m_PyroWaveHwDeviceCtx->data;
    hwDeviceContext->user_opaque = this; // Used by lockQueue()/unlockQueue()

    auto vkDeviceContext = (AVVulkanDeviceContext*)hwDeviceContext->hwctx;
    vkDeviceContext->get_proc_addr = m_PlVkInstance->get_proc_addr;
    vkDeviceContext->inst = m_PlVkInstance->instance;
    vkDeviceContext->phys_dev = m_Vulkan->phys_device;
    vkDeviceContext->act_dev = m_Vulkan->device;
    vkDeviceContext->device_features = *m_Vulkan->features;
    vkDeviceContext->enabled_inst_extensions = m_PlVkInstance->extensions;
    vkDeviceContext->nb_enabled_inst_extensions = m_PlVkInstance->num_extensions;
    vkDeviceContext->enabled_dev_extensions = m_Vulkan->extensions;
    vkDeviceContext->nb_enabled_dev_extensions = m_Vulkan->num_extensions;
#if LIBAVUTIL_VERSION_INT > AV_VERSION_INT(58, 9, 100)
    vkDeviceContext->lock_queue = lockQueue;
    vkDeviceContext->unlock_queue = unlockQueue;
#endif

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
    // §REVIEW-1215 R062：populateQueues 失敗（>64 family）時不要繼續初始化這個 device context。
    if (!populateQueues(m_PyroWaveHwDeviceCtx, 0)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-PYROWAVE-ZC] populateQueues() failed");
        av_buffer_unref(&m_PyroWaveHwDeviceCtx);
        return false;
    }
#else
    // 舊版 FFmpeg 的 populateQueues 一定要找 video decode queue，PyroWave 不需要
    vkDeviceContext->queue_family_index = m_Vulkan->queue_graphics.index;
    vkDeviceContext->nb_graphics_queues = m_Vulkan->queue_graphics.count;
    vkDeviceContext->queue_family_tx_index = m_Vulkan->queue_transfer.index;
    vkDeviceContext->nb_tx_queues = m_Vulkan->queue_transfer.count;
    vkDeviceContext->queue_family_comp_index = m_Vulkan->queue_compute.index;
    vkDeviceContext->nb_comp_queues = m_Vulkan->queue_compute.count;
#endif

    int err = av_hwdevice_ctx_init(m_PyroWaveHwDeviceCtx);
    if (err < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-PYROWAVE-ZC] av_hwdevice_ctx_init() failed: %d", err);
        av_buffer_unref(&m_PyroWaveHwDeviceCtx);
        return false;
    }
    return true;
}

bool PlVkRenderer::getPyroWaveInterop(PyroWaveVkInterop* out)
{
    if (!m_PyroWaveInterop || m_Vulkan == nullptr || m_PyroWaveHwDeviceCtx == nullptr) {
        return false;
    }

    PyroWaveVkInterop info;
    info.getInstanceProcAddr = m_PlVkInstance->get_proc_addr;
    info.instance = m_PlVkInstance->instance;
    info.physicalDevice = m_Vulkan->phys_device;
    info.device = m_Vulkan->device;
    info.apiVersion = m_Vulkan->api_version;
    info.instanceExtensions = m_PlVkInstance->extensions;
    info.numInstanceExtensions = m_PlVkInstance->num_extensions;
    info.deviceExtensions = m_Vulkan->extensions;
    info.numDeviceExtensions = m_Vulkan->num_extensions;
    info.features = m_Vulkan->features;
    info.graphics = { (uint32_t)m_Vulkan->queue_graphics.index, (uint32_t)m_Vulkan->queue_graphics.count };
    info.compute = { (uint32_t)m_Vulkan->queue_compute.index, (uint32_t)m_Vulkan->queue_compute.count };
    info.transfer = { (uint32_t)m_Vulkan->queue_transfer.index, (uint32_t)m_Vulkan->queue_transfer.count };
    info.lockQueue = pyroWaveLockQueue;
    info.unlockQueue = pyroWaveUnlockQueue;
    info.lockOpaque = this;
    info.hwDeviceCtx = m_PyroWaveHwDeviceCtx;
    *out = info;
    return true;
}

bool PlVkRenderer::populateQueues(AVBufferRef* hwDeviceCtx, int videoFormat)
{
    auto vkDeviceContext = (AVVulkanDeviceContext*)((AVHWDeviceContext *)hwDeviceCtx->data)->hwctx;

    uint32_t queueFamilyCount = 0;
    fn_vkGetPhysicalDeviceQueueFamilyProperties2(m_Vulkan->phys_device, &queueFamilyCount, nullptr);

    std::vector<VkQueueFamilyProperties2> queueFamilies(queueFamilyCount);
    std::vector<VkQueueFamilyVideoPropertiesKHR> queueFamilyVideoProps(queueFamilyCount);
    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        queueFamilyVideoProps[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        queueFamilies[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        queueFamilies[i].pNext = &queueFamilyVideoProps[i];
    }

    fn_vkGetPhysicalDeviceQueueFamilyProperties2(m_Vulkan->phys_device, &queueFamilyCount, queueFamilies.data());

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
    Q_UNUSED(videoFormat);

    // §REVIEW-1215 R062：AVVulkanDeviceContext::qf 固定 64 格，超過會寫出邊界；直接拒絕這個 device。
    if (queueFamilyCount > (uint32_t)SDL_arraysize(vkDeviceContext->qf)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Vulkan device reports %u queue families, exceeding AVVulkanDeviceContext::qf[%zu]",
                     (unsigned)queueFamilyCount, SDL_arraysize(vkDeviceContext->qf));
        return false;
    }

    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        vkDeviceContext->qf[i].idx = i;
        // §REVIEW-1215 R062：不修——num 填的是裝置回報的 queueCount，未必等於 libplacebo 實際建立的數量；
        // 這是上游寫法，改了會影響 FFmpeg 挑佇列（所有 Vulkan 解碼路徑），要對照 libplacebo 與 FFmpeg 原始碼並實測才能動
        vkDeviceContext->qf[i].num = queueFamilies[i].queueFamilyProperties.queueCount;
        vkDeviceContext->qf[i].flags = (VkQueueFlagBits)queueFamilies[i].queueFamilyProperties.queueFlags;
        vkDeviceContext->qf[i].video_caps = (VkVideoCodecOperationFlagBitsKHR)queueFamilyVideoProps[i].videoCodecOperations;
    }
    vkDeviceContext->nb_qf = queueFamilyCount;
#else
    vkDeviceContext->queue_family_index = m_Vulkan->queue_graphics.index;
    vkDeviceContext->nb_graphics_queues = m_Vulkan->queue_graphics.count;
    vkDeviceContext->queue_family_tx_index = m_Vulkan->queue_transfer.index;
    vkDeviceContext->nb_tx_queues = m_Vulkan->queue_transfer.count;
    vkDeviceContext->queue_family_comp_index = m_Vulkan->queue_compute.index;
    vkDeviceContext->nb_comp_queues = m_Vulkan->queue_compute.count;

    // Select a video decode queue that is capable of decoding our chosen format
    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        if (queueFamilies[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) {
            if (videoFormat & VIDEO_FORMAT_MASK_H264) {
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else if (videoFormat & VIDEO_FORMAT_MASK_H265) {
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
#if LIBAVCODEC_VERSION_MAJOR >= 61
                // VK_KHR_video_decode_av1 added VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR to check for AV1
                // decoding support on this queue. Since FFmpeg 6.1 used the older Mesa-specific AV1 extension,
                // we'll just assume all video decode queues on this device support AV1 (since we checked that
                // the physical device supports it earlier.
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
#endif
                {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else {
                SDL_assert(false);
            }
        }
    }

    if (vkDeviceContext->queue_family_decode_index < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to find compatible video decode queue!");
        return false;
    }
#endif

    return true;
}

bool PlVkRenderer::isPresentModeSupportedByPhysicalDevice(VkPhysicalDevice device, VkPresentModeKHR presentMode)
{
    uint32_t presentModeCount = 0;
    fn_vkGetPhysicalDeviceSurfacePresentModesKHR(device, m_VkSurface, &presentModeCount, nullptr);

    std::vector<VkPresentModeKHR> presentModes(presentModeCount);
    fn_vkGetPhysicalDeviceSurfacePresentModesKHR(device, m_VkSurface, &presentModeCount, presentModes.data());

    for (uint32_t i = 0; i < presentModeCount; i++) {
        if (presentModes[i] == presentMode) {
            return true;
        }
    }

    return false;
}

bool PlVkRenderer::isColorSpaceSupportedByPhysicalDevice(VkPhysicalDevice device, VkColorSpaceKHR colorSpace)
{
    uint32_t formatCount = 0;
    fn_vkGetPhysicalDeviceSurfaceFormatsKHR(device, m_VkSurface, &formatCount, nullptr);

    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    fn_vkGetPhysicalDeviceSurfaceFormatsKHR(device, m_VkSurface, &formatCount, formats.data());

    for (uint32_t i = 0; i < formatCount; i++) {
        if (formats[i].colorSpace == colorSpace) {
            return true;
        }
    }

    return false;
}

bool PlVkRenderer::isSurfacePresentationSupportedByPhysicalDevice(VkPhysicalDevice device)
{
    uint32_t queueFamilyCount = 0;
    fn_vkGetPhysicalDeviceQueueFamilyProperties2(device, &queueFamilyCount, nullptr);

    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        VkBool32 supported = VK_FALSE;
        if (fn_vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_VkSurface, &supported) == VK_SUCCESS && supported == VK_TRUE) {
            return true;
        }
    }

    return false;
}

bool PlVkRenderer::isWindowMinimized() const
{
    return m_Window != nullptr && (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) != 0;
}

// §FRUC-SESSION：最小化時收掉 swapchain 的殘留：已經 start 的 frame 交出但不畫，已 submit
// 還沒 swap_buffers 的 frame 收完。還原後 waitToRender 才能 resize 再 start 一張新的畫面。
// 呈現統計的時間基準一併清掉，不把最小化那段算進還原後第一張。
void PlVkRenderer::enterHiddenSwapchain()
{
    if (m_HasPendingSwapchainFrame) {
        if (pl_swapchain_submit_frame(m_Swapchain)) {
            m_SwapchainFrameQueued = true;
        }
        m_HasPendingSwapchainFrame = false;
    }
    if (m_SwapchainFrameQueued) {
        pl_swapchain_swap_buffers(m_Swapchain);
        m_SwapchainFrameQueued = false;
    }
    m_PresentIntervalsMs.clear();
    m_PresentSubmitMs.clear();
    m_LastSubmitNs = 0;
    m_PresentLastLogNs = 0;
}

void PlVkRenderer::waitToRender()
{
    // Check if the GPU has failed before doing anything else
    if (pl_gpu_is_failed(m_Vulkan->gpu)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "GPU is in failed state. Recreating renderer.");
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return;
    }

    // §FRUC-SESSION：最小化期間不做 swap_buffers／resize／start_frame，
    // 還原時先照新的尺寸重新取一張。
    const PresentSkip::Change visibility = m_PresentSkip.observe(isWindowMinimized());
    if (m_PresentSkip.hidden()) {
        if (visibility == PresentSkip::Change::Hidden) {
            enterHiddenSwapchain();
        }
        return;
    }

    // §REVIEW-1213 H18：上一幀 renderFrame 映射失敗時沒有 submit，swapchain image 與鎖都還在。
    // 直接沿用這張，下面的 swap_buffers／resize／start_frame 都會再鎖同一把鎖（POSIX 死結）。
    if (m_HasPendingSwapchainFrame) {
        return;
    }

    // §REVIEW-1213 H18：renderFrame 記下的 colorspace 變更在這裡套用——此時沒有 frame 待送、鎖沒被持有。
    if (m_HasPendingColorspaceHint) {
        m_HasPendingColorspaceHint = false;
        pl_swapchain_colorspace_hint(m_Swapchain, &m_PendingColorspace);
    }

#ifndef Q_OS_WIN32
    // With libplacebo's Vulkan backend, all swap_buffers does is wait for queued
    // presents to finish. This happens to be exactly what we want to do here, since
    // it lets us wait to select a queued frame for rendering until we know that we
    // can present without blocking in renderFrame().
    //
    // NB: This seems to cause performance problems with the Windows display stack
    // (particularly on Nvidia) so we will only do this for non-Windows platforms.
    pl_swapchain_swap_buffers(m_Swapchain);
#endif
    m_SwapchainFrameQueued = false;

    // Handle the swapchain being resized
    int vkDrawableW, vkDrawableH;
    SDL_Vulkan_GetDrawableSize(m_Window, &vkDrawableW, &vkDrawableH);
    if (!pl_swapchain_resize(m_Swapchain, &vkDrawableW, &vkDrawableH)) {
        // Swapchain (re)creation can fail if the window is occluded
        return;
    }

    // Get the next swapchain buffer for rendering. If this fails, renderFrame()
    // will try again.
    //
    // NB: After calling this successfully, we *MUST* call pl_swapchain_submit_frame(),
    // hence the implementation of cleanupRenderContext() which does just this in case
    // renderFrame() wasn't called after waitToRender().
    if (pl_swapchain_start_frame(m_Swapchain, &m_SwapchainFrame)) {
        m_HasPendingSwapchainFrame = true;
    }
}

static uint64_t presentStatsNowNs()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// §SF-PRESENT-STATS：每次 submit 成功後呼叫。每 5 秒印一行與 d3d11va 相同格式的
// [VIPLE-PRESENT-Stats] real …（ft = 相鄰兩次 submit 的間隔，call = submit 本身花的時間），
// 再印累計 cumul；analyze_client_log.ps1 以 real 行的 p99 > 33.3 ms 算 stutter。
void PlVkRenderer::recordPresentStats(uint64_t submitBeginNs, uint64_t submitEndNs)
{
    m_PresentSubmitMs.push_back((submitEndNs - submitBeginNs) / 1e6);
    if (m_LastSubmitNs != 0) {
        m_PresentIntervalsMs.push_back((submitEndNs - m_LastSubmitNs) / 1e6);
    }
    m_LastSubmitNs = submitEndNs;
    m_PresentTotal++;

    if (m_PresentLastLogNs == 0) {
        m_PresentLastLogNs = submitEndNs;
        return;
    }
    // 開場 2 分鐘每 5 秒一行，之後 30 秒一行（同 d3d11va）
    if (submitEndNs - m_PresentLastLogNs < (m_PresentLogWindows < 24 ? 5000000000ULL : 30000000000ULL)) {
        return;
    }
    m_PresentLogWindows++;
    m_PresentLastLogNs = submitEndNs;

    if (m_PresentIntervalsMs.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PRESENT-Stats] real n=0");
    }
    else {
        std::sort(m_PresentIntervalsMs.begin(), m_PresentIntervalsMs.end());
        std::sort(m_PresentSubmitMs.begin(), m_PresentSubmitMs.end());
        auto pct = [](const std::vector<double>& s, double p) {
            if (s.empty()) {
                return 0.0;
            }
            size_t idx = (size_t)(p * s.size());
            if (idx >= s.size()) {
                idx = s.size() - 1;
            }
            return s[idx];
        };
        double intSum = 0;
        for (double v : m_PresentIntervalsMs) {
            intSum += v;
        }
        double callSum = 0;
        for (double v : m_PresentSubmitMs) {
            callSum += v;
        }
        const size_t n = m_PresentIntervalsMs.size();
        const double intMean = intSum / n;
        const double callMean = m_PresentSubmitMs.empty() ? 0.0 : callSum / m_PresentSubmitMs.size();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PRESENT-Stats] real n=%zu fps=%.2f "
                    "ft_mean=%.3fms p50=%.3f p95=%.3f p99=%.3f p99.9=%.3f "
                    "call_mean=%.3fms p95=%.3f",
                    n, intMean > 0 ? 1000.0 / intMean : 0.0, intMean,
                    pct(m_PresentIntervalsMs, 0.50), pct(m_PresentIntervalsMs, 0.95),
                    pct(m_PresentIntervalsMs, 0.99), pct(m_PresentIntervalsMs, 0.999),
                    callMean, pct(m_PresentSubmitMs, 0.95));
    }
    // §LOGHYG-PRESENT-CUMUL：第一次印、之後每 60 秒一次
    if (m_PresentStatFlushes++ % 12 == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PRESENT-Stats] cumul real=%u", m_PresentTotal);
    }
    m_PresentIntervalsMs.clear();
    m_PresentSubmitMs.clear();
}

void PlVkRenderer::cleanupRenderContext()
{
    // We have to submit a pending swapchain frame before shutting down
    // in order to release a mutex that pl_swapchain_start_frame() acquires.
    if (m_HasPendingSwapchainFrame) {
        pl_swapchain_submit_frame(m_Swapchain);
        m_HasPendingSwapchainFrame = false;
    }
}

void PlVkRenderer::renderFrame(AVFrame *frame)
{
    pl_frame mappedFrame, targetFrame;

    // §FRUC-SESSION：視窗最小化時不畫也不呈現；已 start 的 swapchain frame 在進入
    // 最小化那一次收掉，還原後第一張從 waitToRender 重新取得，不沿用最小化前的畫面。
    const PresentSkip::Change visibility = m_PresentSkip.observe(isWindowMinimized());
    if (m_PresentSkip.hidden()) {
        if (visibility == PresentSkip::Change::Hidden) {
            enterHiddenSwapchain();
        }
        return;
    }

    // If waitToRender() failed to get the next swapchain frame, skip
    // rendering this frame. It probably means the window is occluded.
    if (!m_HasPendingSwapchainFrame) {
        return;
    }

    if (!mapAvFrameToPlacebo(frame, &mappedFrame)) {
        // This function logs internally
        // §REVIEW-1213 H18：start_frame 拿到的 image 還沒畫、鎖也還在。不在這裡 submit（沒畫過的 image
        // 內容未定義，會閃垃圾）；保留 m_HasPendingSwapchainFrame，下一次 waitToRender() 看到就直接沿用
        // 這張 image，不再 swap_buffers／resize／start_frame（那幾個都會再鎖同一把 swapchain 鎖）。
        return;
    }

    // Adjust the swapchain if the colorspace of incoming frames has changed
    if (!pl_color_space_equal(&mappedFrame.color, &m_LastColorspace)) {
        m_LastColorspace = mappedFrame.color;
        SDL_assert(pl_color_space_equal(&mappedFrame.color, &m_LastColorspace));
        // §REVIEW-1213 H18：這裡還在 start_frame 持有的 swapchain 鎖裡，不能呼叫 colorspace_hint
        // （POSIX 上會自我死結）。先記下來，下一次 waitToRender() 在 start_frame 前套用；
        // hint 本來就只在下一次 start_frame 重建 swapchain 時生效，時序與原本相同。
        m_PendingColorspace = mappedFrame.color;
        m_HasPendingColorspaceHint = true;
    }

    // Reserve enough space to avoid allocating under the overlay lock
    pl_overlay_part overlayParts[Overlay::OverlayMax] = {};
    // §PERF-R3（2026-11-26）：原本是兩條 std::vector＋reserve，每幀兩次堆積配置／釋放（沒有 overlay 也一樣）。
    // 上限固定且很小，改用堆疊陣列。每個槽同一幀最多丟兩張紋理（舊的被 staging 取代＋剛換上的又被關掉），
    // 原本 reserve(OverlayMax) 遇到這種情況還會在 overlay 鎖裡重新配置，這裡直接留 2 倍
    pl_tex texturesToDestroy[Overlay::OverlayMax * 2] = {};
    int texturesToDestroyCount = 0;
    pl_overlay overlays[Overlay::OverlayMax] = {};
    int overlayCount = 0;

    pl_frame_from_swapchain(&targetFrame, &m_SwapchainFrame);

    // We perform minimal processing under the overlay lock to avoid blocking threads updating the overlay
    SDL_AtomicLock(&m_OverlayLock);
    for (int i = 0; i < Overlay::OverlayMax; i++) {
        // If we have a staging overlay, we need to transfer ownership to us
        if (m_Overlays[i].hasStagingOverlay) {
            if (m_Overlays[i].hasOverlay) {
                texturesToDestroy[texturesToDestroyCount++] = m_Overlays[i].overlay.tex;
            }

            // Copy the overlay fields from the staging area
            m_Overlays[i].overlay = m_Overlays[i].stagingOverlay;

            // We now own the staging overlay
            m_Overlays[i].hasStagingOverlay = false;
            SDL_zero(m_Overlays[i].stagingOverlay);
            m_Overlays[i].hasOverlay = true;
        }

        // If we have an overlay but it's been disabled, free the overlay texture
        if (m_Overlays[i].hasOverlay && !Session::get()->getOverlayManager().isOverlayEnabled((Overlay::OverlayType)i)) {
            texturesToDestroy[texturesToDestroyCount++] = m_Overlays[i].overlay.tex;
            SDL_zero(m_Overlays[i].overlay);
            m_Overlays[i].hasOverlay = false;
        }

        // We have an overlay to draw
        if (m_Overlays[i].hasOverlay) {
            // Position the overlay
            overlayParts[i].src = { 0, 0, (float)m_Overlays[i].overlay.tex->params.w, (float)m_Overlays[i].overlay.tex->params.h };
            if (i == Overlay::OverlayStatusUpdate) {
                // Bottom Left
                overlayParts[i].dst.x0 = 0;
                overlayParts[i].dst.y0 = SDL_max(0, targetFrame.crop.y1 - overlayParts[i].src.y1);
            }
            else if (i == Overlay::OverlayDebug) {
                // Top left
                overlayParts[i].dst.x0 = 0;
                overlayParts[i].dst.y0 = 0;
            }
            overlayParts[i].dst.x1 = overlayParts[i].dst.x0 + overlayParts[i].src.x1;
            overlayParts[i].dst.y1 = overlayParts[i].dst.y0 + overlayParts[i].src.y1;

            m_Overlays[i].overlay.parts = &overlayParts[i];
            m_Overlays[i].overlay.num_parts = 1;

            overlays[overlayCount++] = m_Overlays[i].overlay;
        }
    }
    SDL_AtomicUnlock(&m_OverlayLock);

    SDL_Rect src;
    src.x = mappedFrame.crop.x0;
    src.y = mappedFrame.crop.y0;
    src.w = mappedFrame.crop.x1 - mappedFrame.crop.x0;
    src.h = mappedFrame.crop.y1 - mappedFrame.crop.y0;

    SDL_Rect dst;
    dst.x = targetFrame.crop.x0;
    dst.y = targetFrame.crop.y0;
    dst.w = targetFrame.crop.x1 - targetFrame.crop.x0;
    dst.h = targetFrame.crop.y1 - targetFrame.crop.y0;

    // Scale the video to the surface size while preserving the aspect ratio
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    targetFrame.crop.x0 = dst.x;
    targetFrame.crop.y0 = dst.y;
    targetFrame.crop.x1 = dst.x + dst.w;
    targetFrame.crop.y1 = dst.y + dst.h;

    // Render the video image and overlays into the swapchain buffer
    targetFrame.num_overlays = overlayCount;
    targetFrame.overlays = overlays;  // §PERF-R3：num_overlays 為 0 時 libplacebo 不讀這個指標


    const pl_frame* renderSrc = &mappedFrame;

    // §UPSCALE-2D／§UPSCALE-AUTO：只有「來源比目標小」才需要放大檔位；
    // 等比／縮小維持原本的快速雙線性路徑，不增加成本。維度以實際 pl_tex
    // 與目標裁切框為準，視窗拉大／縮小或黑邊比例改變時也能即時切換。
    bool useQualityUpscaler = false;
    int usSrcW = 0, usSrcH = 0, usDstW = 0, usDstH = 0;
    if (m_UpscalingMode != StreamingPreferences::US_OFF &&
        renderSrc->num_planes > 0 && renderSrc->planes[0].texture != nullptr) {
        usSrcW = (int)renderSrc->planes[0].texture->params.w;
        usSrcH = (int)renderSrc->planes[0].texture->params.h;
        usDstW = (int)(targetFrame.crop.x1 - targetFrame.crop.x0);
        usDstH = (int)(targetFrame.crop.y1 - targetFrame.crop.y0);
        useQualityUpscaler = (usSrcW < usDstW || usSrcH < usDstH);
    }
    m_UpscaleActive.store(useQualityUpscaler, std::memory_order_relaxed);

    const pl_render_params* renderParams = &pl_render_fast_params;
    if (useQualityUpscaler) {
        m_AutoUpscale.notifyGeometry(usSrcW, usSrcH, usDstW, usDstH);
        const int tier = m_AutoUpscale.currentTier();
        if (tier >= 0 && tier < UpscaleAuto::TIER_COUNT && tier != UpscaleAuto::TIER_BILINEAR) {
            renderParams = &m_TierParams[tier];
        }
        beginUpscaleTimer();
        if (!m_LoggedUpscaler) {
            m_LoggedUpscaler = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] Vulkan/libplacebo: mode=%d auto tier=%s "
                        "(only when stream < display)",
                        m_UpscalingMode, UpscaleAuto::tierName(tier));
        }
    }

    if (!pl_render_image(m_Renderer, renderSrc, &targetFrame, renderParams)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_render_image() failed");
        // NB: We must fallthrough to call pl_swapchain_submit_frame()
    }
    if (useQualityUpscaler) {
        endUpscaleTimer();
    }

    // Submit the frame for display and swap buffers
    m_HasPendingSwapchainFrame = false;
    {
        const uint64_t submitBeginNs = presentStatsNowNs();
        if (!pl_swapchain_submit_frame(m_Swapchain)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_swapchain_submit_frame() failed");

            // Recreate the renderer
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
            goto UnmapExit;
        }
        m_SwapchainFrameQueued = true;
        recordPresentStats(submitBeginNs, presentStatsNowNs());
    }

#ifdef Q_OS_WIN32
    // On Windows, we swap buffers here instead of waitToRender()
    // to avoid some performance problems on Nvidia GPUs.
    pl_swapchain_swap_buffers(m_Swapchain);
    m_SwapchainFrameQueued = false;
#endif

UnmapExit:
    // Delete any textures that need to be destroyed
    for (int t = 0; t < texturesToDestroyCount; t++) {
        pl_tex_destroy(m_Vulkan->gpu, &texturesToDestroy[t]);
    }

    pl_unmap_avframe(m_Vulkan->gpu, &mappedFrame);
}

bool PlVkRenderer::testRenderFrame(AVFrame *frame)
{
    // Test if the frame can be mapped to libplacebo
    pl_frame mappedFrame;
    if (!mapAvFrameToPlacebo(frame, &mappedFrame)) {
        return false;
    }

    pl_unmap_avframe(m_Vulkan->gpu, &mappedFrame);
    return true;
}

void PlVkRenderer::notifyOverlayUpdated(Overlay::OverlayType type)
{
    SDL_Surface* newSurface = Session::get()->getOverlayManager().getUpdatedOverlaySurface(type);
    if (newSurface == nullptr && Session::get()->getOverlayManager().isOverlayEnabled(type)) {
        // The overlay is enabled and there is no new surface. Leave the old texture alone.
        return;
    }

    SDL_AtomicLock(&m_OverlayLock);
    // We want to clear the staging overlay flag even if a staging overlay is still present,
    // since this ensures the render thread will not read from a partially initialized pl_tex
    // as we modify or recreate the staging overlay texture outside the overlay lock.
    m_Overlays[type].hasStagingOverlay = false;
    SDL_AtomicUnlock(&m_OverlayLock);

    // If there's no new staging overlay, free the old staging overlay texture.
    // NB: This is safe to do outside the overlay lock because we're guaranteed
    // to not have racing readers/writers if hasStagingOverlay is false.
    if (newSurface == nullptr) {
        pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[type].stagingOverlay.tex);
        SDL_zero(m_Overlays[type].stagingOverlay);
        return;
    }

    // Find a compatible texture format
    SDL_assert(newSurface->format->format == SDL_PIXELFORMAT_ARGB8888);
    pl_fmt texFormat = pl_find_named_fmt(m_Vulkan->gpu, "bgra8");
    if (!texFormat) {
        SDL_FreeSurface(newSurface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_find_named_fmt(bgra8) failed");
        return;
    }

    // Create a new texture for this overlay if necessary, otherwise reuse the existing texture.
    // NB: We're guaranteed that the render thread won't be reading this concurrently because
    // we set hasStagingOverlay to false above.
    pl_tex_params texParams = {};
    texParams.w = newSurface->w;
    texParams.h = newSurface->h;
    texParams.format = texFormat;
    texParams.sampleable = true;
    texParams.host_writable = true;
    texParams.blit_src = !!(texFormat->caps & PL_FMT_CAP_BLITTABLE);
    texParams.debug_tag = PL_DEBUG_TAG;
    if (!pl_tex_recreate(m_Vulkan->gpu, &m_Overlays[type].stagingOverlay.tex, &texParams)) {
        pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[type].stagingOverlay.tex);
        SDL_zero(m_Overlays[type].stagingOverlay);
        SDL_FreeSurface(newSurface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_tex_recreate() failed");
        return;
    }

    // Upload the surface data to the new texture
    SDL_assert(!SDL_MUSTLOCK(newSurface));
    pl_tex_transfer_params xferParams = {};
    xferParams.tex = m_Overlays[type].stagingOverlay.tex;
    xferParams.row_pitch = (size_t)newSurface->pitch;
    xferParams.ptr = newSurface->pixels;
    xferParams.callback = overlayUploadComplete;
    xferParams.priv = newSurface;
    if (!pl_tex_upload(m_Vulkan->gpu, &xferParams)) {
        pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[type].stagingOverlay.tex);
        SDL_zero(m_Overlays[type].stagingOverlay);
        SDL_FreeSurface(newSurface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_tex_upload() failed");
        return;
    }

    // newSurface is now owned by the texture upload process. It will be freed in overlayUploadComplete()
    newSurface = nullptr;

    // Initialize the rest of the overlay params
    m_Overlays[type].stagingOverlay.mode = PL_OVERLAY_NORMAL;
    m_Overlays[type].stagingOverlay.coords = PL_OVERLAY_COORDS_DST_FRAME;
    m_Overlays[type].stagingOverlay.repr = pl_color_repr_rgb;
    m_Overlays[type].stagingOverlay.color = pl_color_space_srgb;

    // Make this staging overlay visible to the render thread
    SDL_AtomicLock(&m_OverlayLock);
    SDL_assert(!m_Overlays[type].hasStagingOverlay);
    m_Overlays[type].hasStagingOverlay = true;
    SDL_AtomicUnlock(&m_OverlayLock);
}

bool PlVkRenderer::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    // We can transparently handle size and display changes
    return !(info->stateChangeFlags & ~(WINDOW_STATE_CHANGE_SIZE | WINDOW_STATE_CHANGE_DISPLAY));
}

int PlVkRenderer::getRendererAttributes()
{
    // This renderer supports HDR (including tone mapping to SDR displays)
    return RENDERER_ATTRIBUTE_HDR_SUPPORT;
}

int PlVkRenderer::getDecoderColorspace()
{
    // We rely on libplacebo for color conversion, pick colorspace with the same primaries as sRGB
    return COLORSPACE_REC_709;
}

int PlVkRenderer::getDecoderColorRange()
{
    // Explicitly set the color range to full to fix raised black levels on OLED displays,
    // should also reduce banding artifacts in all situations
    return COLOR_RANGE_FULL;
}

int PlVkRenderer::getDecoderCapabilities()
{
    return CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC |
           CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
}

bool PlVkRenderer::isPixelFormatSupported(int videoFormat, AVPixelFormat pixelFormat)
{
    if (m_HwAccelBackend) {
        return pixelFormat == AV_PIX_FMT_VULKAN;
    }
    else if (m_Backend) {
        return m_Backend->isPixelFormatSupported(videoFormat, pixelFormat);
    }
    else {
        if (pixelFormat == AV_PIX_FMT_VULKAN) {
            // Vulkan frames are always supported
            return true;
        }
        else if (videoFormat & VIDEO_FORMAT_MASK_YUV444) {
            if (videoFormat & VIDEO_FORMAT_MASK_10BIT) {
                switch (pixelFormat) {
                case AV_PIX_FMT_P410:
                case AV_PIX_FMT_YUV444P10:
                    return true;
                default:
                    return false;
                }
            }
            else {
                switch (pixelFormat) {
                case AV_PIX_FMT_NV24:
                case AV_PIX_FMT_NV42:
                case AV_PIX_FMT_YUV444P:
                case AV_PIX_FMT_YUVJ444P:
                    return true;
                default:
                    return false;
                }
            }
        }
        else if (videoFormat & VIDEO_FORMAT_MASK_10BIT) {
            switch (pixelFormat) {
            case AV_PIX_FMT_P010:
            case AV_PIX_FMT_YUV420P10:
                return true;
            default:
                return false;
            }
        }
        else {
            switch (pixelFormat) {
            case AV_PIX_FMT_NV12:
            case AV_PIX_FMT_NV21:
            case AV_PIX_FMT_YUV420P:
            case AV_PIX_FMT_YUVJ420P:
                return true;
            default:
                return false;
            }
        }
    }
}

AVPixelFormat PlVkRenderer::getPreferredPixelFormat(int videoFormat)
{
    if (m_Backend) {
        return m_Backend->getPreferredPixelFormat(videoFormat);
    }
    else {
        return AV_PIX_FMT_VULKAN;
    }
}
