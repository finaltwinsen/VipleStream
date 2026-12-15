#include "plvk.h"
#include "plvk_common.h"  // §VR M3a X2：與 XrRenderer 共用的純函式

#include "streaming/session.h"
#include "streaming/streamutils.h"
#include "settings/streamingpreferences.h"  // §REVIEW-1103：warp 的 edgeMvThreshold

// §J.3.e.1.d — handoff to ncnn via the new external VkDevice API.
#include <ncnn/gpu.h>
// §J.3.e.2.c — pipeline + shader compilation for NV12 → planar fp32 RGB.
#include <ncnn/pipeline.h>
#include <ncnn/option.h>
// §J.3.e.2.e2a — RIFE forward integration.
#include <ncnn/net.h>
#include <ncnn/command.h>
#include "ncnn_rife_warp.h"
#include "path.h"
#include "rife_native_vk.h"
#include <QDir>

// Implementation in plvk_c.c
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>

#include <SDL_vulkan.h>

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

    // §J.3.e.2.e2a — RIFE model + VkMats live on the external ncnn instance;
    // release before teardownNcnnExternalHandoff or ncnn::destroy_gpu_instance
    // tears down the device-side allocator.
    destroyRifeModel();
    // §J.3.e.2.h — Generic FRUC port resources reference §J.3.e.2.c
    // bufRGB via descriptor set (currRGB binding); tear down before
    // bufRGB is destroyed.
    destroyFrucGenericResources();
    // §J.3.e.2.d — reverse pipeline references §J.3.e.2.c bufRGB via descriptor
    // set; tear down BEFORE §J.3.e.2.c cleanup destroys bufRGB.
    destroyFrucRgbImgResources();
    // §J.3.e.2.c — VkPipeline / DSL / VkShaderModule live on m_Vulkan->device.
    // Tear down before pl_vulkan_destroy.
    destroyFrucNv12RgbResources();

    // §J.3.e.1.d — ncnn::destroy_gpu_instance must run BEFORE
    // pl_vulkan_destroy: ncnn-allocated VkPipeline/VkBuffer ride
    // libplacebo's VkDevice; tearing down the device first makes the
    // subsequent vkDestroy* in ncnn fail.
    teardownNcnnExternalHandoff();

    // §J.3.e.2.a — same lifetime constraint: probe resources are owned
    // on m_Vulkan->device; destroy before pl_vulkan_destroy.
    destroyFrucProbeResources();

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

    if (!SDL_Vulkan_CreateSurface(params->window, m_PlVkInstance->instance, &m_VkSurface)) {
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

    // §J.3.e.1.d — opt-in: hand libplacebo's VkInstance/PhysDev/Device to
    // ncnn so the future §J.3.e FRUC integration can run on the same VkDevice
    // as the decoder + renderer (no cross-device shared-memory dance).
    if (qEnvironmentVariableIntValue("VIPLE_PLVK_NCNN_HANDOFF") != 0) {
        if (!initializeNcnnExternalHandoff()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLVK-NCNN] §J.3.e.1.d handoff failed — "
                        "PlVkRenderer continues without ncnn integration");
            // Non-fatal: PlVkRenderer still works, just no NCNN backend
            // available on this VkDevice for §J.3.e to wire up.
        }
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

bool PlVkRenderer::initializeNcnnExternalHandoff()
{
    if (m_NcnnExternalReady) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PLVK-NCNN] §J.3.e.1.d handoff: already initialised");
        return true;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-PLVK-NCNN] §J.3.e.1.d handoff: starting "
                "(libplacebo VkInstance=%p, VkPhysDev=%p, VkDevice=%p)",
                (void*)m_PlVkInstance->instance,
                (void*)m_Vulkan->phys_device,
                (void*)m_Vulkan->device);

    // libplacebo's queue_compute / queue_graphics / queue_transfer expose
    // .index (queue family idx) and .count (queue count from VkDeviceQueueCreateInfo).
    //
    // VipleStream §K.1: external_handoff is the custom API in our patched
    // libs/windows/ncnn DLL; Linux stock ncnn (built from upstream) doesn't
    // have it.  Fall back to stock create_gpu_instance() — ncnn manages its
    // own VkInstance/Device on Linux which means RIFE Phase B runs on a
    // separate VkDevice from libplacebo (Path B works, Path A doesn't).
#ifdef VIPLE_NCNN_HAS_EXTERNAL_HANDOFF
    int rc = ncnn::create_gpu_instance_external(
        m_PlVkInstance->instance,
        m_Vulkan->phys_device,
        m_Vulkan->device,
        m_Vulkan->queue_compute.index,  m_Vulkan->queue_compute.count,
        m_Vulkan->queue_graphics.index, m_Vulkan->queue_graphics.count,
        m_Vulkan->queue_transfer.index, m_Vulkan->queue_transfer.count);
#else
    int rc = ncnn::create_gpu_instance();
#endif
    if (rc != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PLVK-NCNN] §J.3.e.1.d ncnn::create_gpu_instance_external failed rc=%d "
                    "(ncnn singleton may already be claimed by another caller)",
                    rc);
        return false;
    }

    // Verify the API contract: ncnn's internal d->device must be exactly the
    // VkDevice we handed in.  This is the load-bearing assertion of §J.3.e.1.
    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(0);
    if (!vkdev) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-PLVK-NCNN] §J.3.e.1.d ncnn::get_gpu_device(0) returned nullptr");
        ncnn::destroy_gpu_instance();
        return false;
    }
    VkDevice ncnnDevice = vkdev->vkdevice();
    if (ncnnDevice != m_Vulkan->device) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-PLVK-NCNN] §J.3.e.1.d VkDevice mismatch — "
                     "ncnn d->device=%p, libplacebo m_Vulkan->device=%p",
                     (void*)ncnnDevice, (void*)m_Vulkan->device);
        ncnn::destroy_gpu_instance();
        return false;
    }

    const ncnn::GpuInfo& gi = ncnn::get_gpu_info(0);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-PLVK-NCNN] §J.3.e.1.d handoff: PASS — "
                "ncnn d->device=%p == m_Vulkan->device=%p; "
                "GpuInfo.name='%s' subgroup=%u fp16-arith=%d "
                "queueC=%u/%u queueG=%u/%u queueT=%u/%u",
                (void*)ncnnDevice, (void*)m_Vulkan->device,
                gi.device_name(), gi.subgroup_size(),
                gi.support_fp16_arithmetic() ? 1 : 0,
                gi.compute_queue_family_index(), gi.compute_queue_count(),
                gi.graphics_queue_family_index(), gi.graphics_queue_count(),
                gi.transfer_queue_family_index(), gi.transfer_queue_count());

    m_NcnnExternalReady = true;

    // §J.3.e.2.h.a — forward decls for the GLSL string literals defined
    // further down in this file (alongside the existing NV12-RGB / RGB-img
    // shaders, ~line 1180).  Defined as extern-linkage const char* with
    // C++ guaranteed initialization order within a single TU.
    extern const char* kFrucMotionEstShaderGlsl;
    extern const char* kFrucMvMedianShaderGlsl;
    extern const char* kFrucWarpShaderGlsl;

    // §J.3.e.2.h.a — compile-time probe of the three Generic FRUC GLSL
    // ports (motionest, mv_median, warp).  Just exercises
    // ncnn::compile_spirv_module on each source so we know the GLSL
    // is valid before the next sub-phase wires them into VkPipelines.
    // Gated behind VIPLE_VK_FRUC_GENERIC_PROBE=1 so it doesn't slow
    // production init.  spv sizes logged for sanity.
    if (qEnvironmentVariableIntValue("VIPLE_VK_FRUC_GENERIC_PROBE") != 0) {
        struct ShaderProbe { const char* tag; const char* src; };
        const ShaderProbe probes[] = {
            { "motionest",  kFrucMotionEstShaderGlsl },
            { "mv_median",  kFrucMvMedianShaderGlsl  },
            { "warp",       kFrucWarpShaderGlsl      },
        };
        for (const auto& pr : probes) {
            std::vector<uint32_t> spv;
            ncnn::Option opt;
            int rc = ncnn::compile_spirv_module(pr.src, opt, spv);
            if (rc == 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.h.a probe: %s GLSL compiled — "
                            "spv_size=%zu words (%zu bytes)",
                            pr.tag, spv.size(), spv.size() * sizeof(uint32_t));
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.h.a probe: %s GLSL FAILED rc=%d",
                            pr.tag, rc);
            }
        }
    }

    return true;
}

void PlVkRenderer::teardownNcnnExternalHandoff()
{
    if (!m_NcnnExternalReady) return;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-PLVK-NCNN] §J.3.e.1.d teardown: ncnn::destroy_gpu_instance "
                "(BEFORE pl_vulkan_destroy)");
    ncnn::destroy_gpu_instance();
    m_NcnnExternalReady = false;
}

// §J.3.e.2.a — layout transition + 1-pixel readback probe.
//
// Probe goal: prove cross-queue-family ownership transfer
// (decode_qf → compute_qf) and VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR →
// VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL transition work on production
// drivers.  This is the load-bearing primitive for §J.3.e.2.b/c —
// the NV12→RGB compute shader needs the source image readable from a
// compute-queue command buffer.
//
// Sync model: ffmpeg's hwcontext_vulkan exposes per-frame timeline
// VkSemaphores on AVVkFrame.sem[i] / sem_value[i].  Consumers must wait on
// sem_value[i] before any submit, and signal sem_value[i]+1 after, then
// store the new value back so ffmpeg knows to wait when reusing the slot.
//
// Queue ownership: we use VK_QUEUE_FAMILY_IGNORED for both sides of the
// barrier — ffmpeg's hwcontext_vulkan creates AVVkFrames with sharing
// flags that allow consumption across queue families it knows about
// (compute / transfer / video).  If validation layers complain on a
// future driver, we'll revisit with explicit release-on-decode-queue +
// acquire-on-compute-queue barriers.

#include <vulkan/vulkan.h>

bool PlVkRenderer::frucFrameSupported(const AVFrame* frame, const AVVkFrame* vkFrame) const
{
    // §REVIEW-1215 R062：10-bit Vulkan 幀（P010/R16）用這條固定 8-bit NV12 大小的路徑會越界，先擋掉回退。
    if (!frame || frame->format != AV_PIX_FMT_VULKAN || !vkFrame || !vkFrame->img[0]) return false;
    const AVHWFramesContext* frames = frame->hw_frames_ctx
        ? (const AVHWFramesContext*)frame->hw_frames_ctx->data : nullptr;
    if (!frames || frames->sw_format != AV_PIX_FMT_NV12) return false;
    // §REVIEW-1215 R062：來源映像若是跨 family 的 exclusive 擁有，這裡的 IGNORED barrier 沒做 ownership 轉移，停用。
    if (!m_Vulkan) return false;
    if (vkFrame->queue_family[0] != VK_QUEUE_FAMILY_IGNORED
        && vkFrame->queue_family[0] != m_Vulkan->queue_compute.index) return false;
    return true;
}

bool PlVkRenderer::initFrucProbeResources()
{
    if (m_FrucProbeInitialised || m_FrucProbeDisabled) return m_FrucProbeInitialised;
    if (!m_Vulkan || !m_PlVkInstance) {
        m_FrucProbeDisabled = true;
        return false;
    }

    // Dynamically load Vulkan device entries via libplacebo's instance proc addr.
    // (moonlight-qt doesn't link vulkan-1.lib directly.)
    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        // §REVIEW-1215 R062：不要用函式內 static 快取，renderer 重建後 VkInstance/VkDevice 已換。
        // vkGetDeviceProcAddr is itself an instance-level entry; load via
        // libplacebo's get_proc_addr (= vkGetInstanceProcAddr).
        PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)
            m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetDeviceProcAddr");
        return pfnGetDeviceProcAddr ? pfnGetDeviceProcAddr(m_Vulkan->device, name) : nullptr;
    };

    auto pfnCreateCommandPool = (PFN_vkCreateCommandPool)getDevProc("vkCreateCommandPool");
    auto pfnAllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)getDevProc("vkAllocateCommandBuffers");
    auto pfnCreateBuffer = (PFN_vkCreateBuffer)getDevProc("vkCreateBuffer");
    auto pfnGetBufferMemoryRequirements = (PFN_vkGetBufferMemoryRequirements)getDevProc("vkGetBufferMemoryRequirements");
    auto pfnAllocateMemory = (PFN_vkAllocateMemory)getDevProc("vkAllocateMemory");
    auto pfnBindBufferMemory = (PFN_vkBindBufferMemory)getDevProc("vkBindBufferMemory");
    auto pfnCreateFence = (PFN_vkCreateFence)getDevProc("vkCreateFence");

    auto pfnGetPhysProps = (PFN_vkGetPhysicalDeviceMemoryProperties)
        m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetPhysicalDeviceMemoryProperties");

    if (!pfnCreateCommandPool || !pfnAllocateCommandBuffers || !pfnCreateBuffer
        || !pfnGetBufferMemoryRequirements || !pfnAllocateMemory || !pfnBindBufferMemory
        || !pfnCreateFence || !pfnGetPhysProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: missing Vulkan PFN");
        m_FrucProbeDisabled = true;
        return false;
    }

    // Command pool on compute queue family — we'll submit on libplacebo's
    // compute queue via lock_queue/unlock_queue.
    VkCommandPoolCreateInfo poolCi = {};
    poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolCi.queueFamilyIndex = m_Vulkan->queue_compute.index;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (pfnCreateCommandPool(m_Vulkan->device, &poolCi, nullptr, &pool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: vkCreateCommandPool failed");
        m_FrucProbeDisabled = true;
        return false;
    }
    m_FrucProbeCmdPool = pool;

    VkCommandBufferAllocateInfo cbAlloc = {};
    cbAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAlloc.commandPool = pool;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (pfnAllocateCommandBuffers(m_Vulkan->device, &cbAlloc, &cb) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: vkAllocateCommandBuffers failed");
        m_FrucProbeDisabled = true;
        return false;
    }
    m_FrucProbeCmdBuf = cb;

    // Tiny host-visible buffer for plane-0 (Y, 1 byte) + plane-1 (UV pair, 2 bytes)
    // readback.  Layout: [Y at offset 0][UV pair at offset 16, 16-byte aligned].
    VkBufferCreateInfo bufCi = {};
    bufCi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufCi.size = 32;  // §J.3.e.2.b: enlarged from 16 → 32 to fit dual-plane samples.
    bufCi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf = VK_NULL_HANDLE;
    if (pfnCreateBuffer(m_Vulkan->device, &bufCi, nullptr, &buf) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: vkCreateBuffer failed");
        m_FrucProbeDisabled = true;
        return false;
    }
    m_FrucProbeBuffer = buf;

    VkMemoryRequirements memReq = {};
    pfnGetBufferMemoryRequirements(m_Vulkan->device, buf, &memReq);

    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPhysProps(m_Vulkan->phys_device, &memProps);

    uint32_t memTypeIdx = UINT32_MAX;
    const VkMemoryPropertyFlags wantFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReq.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & wantFlags) == wantFlags) {
            memTypeIdx = i;
            break;
        }
    }
    if (memTypeIdx == UINT32_MAX) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: no host-coherent memory type");
        m_FrucProbeDisabled = true;
        return false;
    }

    VkMemoryAllocateInfo memAlloc = {};
    memAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    memAlloc.allocationSize = memReq.size;
    memAlloc.memoryTypeIndex = memTypeIdx;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (pfnAllocateMemory(m_Vulkan->device, &memAlloc, nullptr, &mem) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: vkAllocateMemory failed");
        m_FrucProbeDisabled = true;
        return false;
    }
    m_FrucProbeBufferMem = mem;

    if (pfnBindBufferMemory(m_Vulkan->device, buf, mem, 0) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: vkBindBufferMemory failed");
        m_FrucProbeDisabled = true;
        return false;
    }

    VkFenceCreateInfo fenceCi = {};
    fenceCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (pfnCreateFence(m_Vulkan->device, &fenceCi, nullptr, &fence) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: vkCreateFence failed");
        m_FrucProbeDisabled = true;
        return false;
    }
    m_FrucProbeFence = fence;

    m_FrucProbeInitialised = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.a probe init: ready (compute_qf=%u)",
                m_Vulkan->queue_compute.index);
    return true;
}

void PlVkRenderer::destroyFrucProbeResources()
{
    if (!m_FrucProbeInitialised && !m_FrucProbeCmdPool && !m_FrucProbeBuffer
        && !m_FrucProbeBufferMem && !m_FrucProbeFence) return;
    if (!m_Vulkan || !m_PlVkInstance) return;

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        // §REVIEW-1215 R062：不要用函式內 static 快取，renderer 重建後 VkInstance/VkDevice 已換。
        PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)
            m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetDeviceProcAddr");
        return pfnGetDeviceProcAddr ? pfnGetDeviceProcAddr(m_Vulkan->device, name) : nullptr;
    };

    auto pfnDestroyCommandPool = (PFN_vkDestroyCommandPool)getDevProc("vkDestroyCommandPool");
    auto pfnDestroyBuffer = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
    auto pfnFreeMemory = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");
    auto pfnDestroyFence = (PFN_vkDestroyFence)getDevProc("vkDestroyFence");

    if (m_FrucProbeFence && pfnDestroyFence) {
        pfnDestroyFence(m_Vulkan->device, (VkFence)m_FrucProbeFence, nullptr);
    }
    if (m_FrucProbeBuffer && pfnDestroyBuffer) {
        pfnDestroyBuffer(m_Vulkan->device, (VkBuffer)m_FrucProbeBuffer, nullptr);
    }
    if (m_FrucProbeBufferMem && pfnFreeMemory) {
        pfnFreeMemory(m_Vulkan->device, (VkDeviceMemory)m_FrucProbeBufferMem, nullptr);
    }
    if (m_FrucProbeCmdPool && pfnDestroyCommandPool) {
        // Frees command buffers allocated from the pool too.
        pfnDestroyCommandPool(m_Vulkan->device, (VkCommandPool)m_FrucProbeCmdPool, nullptr);
    }

    m_FrucProbeFence = nullptr;
    m_FrucProbeBuffer = nullptr;
    m_FrucProbeBufferMem = nullptr;
    m_FrucProbeCmdBuf = nullptr;
    m_FrucProbeCmdPool = nullptr;
    m_FrucProbeInitialised = false;
}

bool PlVkRenderer::runLayoutTransitionProbe(AVVkFrame* vkFrame, AVFrame* frame)
{
    if (m_FrucProbeDisabled) return false;
    // §REVIEW-1215 R062：探測路徑只支援 NV12 且需避免跨 family exclusive ownership。
    if (!frucFrameSupported(frame, vkFrame)) return false;
    if (!m_FrucProbeInitialised && !initFrucProbeResources()) return false;
    if (!vkFrame || !vkFrame->img[0]) return false;

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        // §REVIEW-1215 R062：不要用函式內 static 快取，renderer 重建後 VkInstance/VkDevice 已換。
        PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)
            m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetDeviceProcAddr");
        return pfnGetDeviceProcAddr ? pfnGetDeviceProcAddr(m_Vulkan->device, name) : nullptr;
    };

    auto pfnBegin = (PFN_vkBeginCommandBuffer)getDevProc("vkBeginCommandBuffer");
    auto pfnEnd = (PFN_vkEndCommandBuffer)getDevProc("vkEndCommandBuffer");
    auto pfnReset = (PFN_vkResetCommandBuffer)getDevProc("vkResetCommandBuffer");
    auto pfnBarrier = (PFN_vkCmdPipelineBarrier)getDevProc("vkCmdPipelineBarrier");
    auto pfnCopyImgBuf = (PFN_vkCmdCopyImageToBuffer)getDevProc("vkCmdCopyImageToBuffer");
    auto pfnGetQueue = (PFN_vkGetDeviceQueue)getDevProc("vkGetDeviceQueue");
    auto pfnSubmit = (PFN_vkQueueSubmit)getDevProc("vkQueueSubmit");
    auto pfnWaitFences = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    auto pfnResetFences = (PFN_vkResetFences)getDevProc("vkResetFences");
    auto pfnMap = (PFN_vkMapMemory)getDevProc("vkMapMemory");
    auto pfnUnmap = (PFN_vkUnmapMemory)getDevProc("vkUnmapMemory");

    if (!pfnBegin || !pfnEnd || !pfnReset || !pfnBarrier || !pfnCopyImgBuf
        || !pfnGetQueue || !pfnSubmit || !pfnWaitFences || !pfnResetFences
        || !pfnMap || !pfnUnmap) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe: missing PFN — disabling");
        m_FrucProbeDisabled = true;
        return false;
    }

    VkCommandBuffer cb = (VkCommandBuffer)m_FrucProbeCmdBuf;
    VkImage srcImg = (VkImage)vkFrame->img[0];
    VkImageLayout origLayout = vkFrame->layout[0];

    pfnReset(cb, 0);

    VkCommandBufferBeginInfo bbi = {};
    bbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfnBegin(cb, &bbi);

    // Barrier 1: origLayout (probably VIDEO_DECODE_DPB_KHR) → TRANSFER_SRC_OPTIMAL.
    // §J.3.e.2.b: cover BOTH plane 0 (Y) and plane 1 (UV) so we can copy from
    // each below.  NV12 multi-planar VkImage exposes plane aspects separately;
    // each plane needs its own barrier (subresourceRange.aspectMask is bitwise).
    // Use VK_QUEUE_FAMILY_IGNORED — trust the AVVkFrame timeline semaphore for
    // cross-queue sync.
    auto buildBarrier = [&](VkImageAspectFlags aspect, VkImageLayout oldL, VkImageLayout newL,
                             VkAccessFlags srcA, VkAccessFlags dstA) -> VkImageMemoryBarrier {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcA;
        b.dstAccessMask = dstA;
        b.oldLayout = oldL;
        b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = srcImg;
        b.subresourceRange.aspectMask = aspect;
        b.subresourceRange.baseMipLevel = 0;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.baseArrayLayer = 0;
        b.subresourceRange.layerCount = 1;
        return b;
    };

    VkImageMemoryBarrier toSrcBarriers[2] = {
        buildBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, origLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        buildBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, origLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
    };

    pfnBarrier(cb,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, toSrcBarriers);

    // Copy 1 luma byte (plane 0) from CENTER of frame → buffer offset 0.
    // Copy 1 UV pair (plane 1, R8G8) from chroma center (W/2, H/2 in chroma
    // coordinates = W/4, H/4 in luma coords for 4:2:0) → buffer offset 16.
    // §J.3.e.2.b: dual-plane access lets us do BT.709 on host below.
    const int32_t cx = frame->width  / 2;
    const int32_t cy = frame->height / 2;
    const int32_t ccx = cx / 2;  // chroma plane is half-res for NV12 (4:2:0)
    const int32_t ccy = cy / 2;

    VkBufferImageCopy regions[2] = {};
    // plane 0 Y, R8 format
    regions[0].bufferOffset = 0;
    regions[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    regions[0].imageSubresource.layerCount = 1;
    regions[0].imageOffset = {cx, cy, 0};
    regions[0].imageExtent = {1, 1, 1};
    // plane 1 UV, R8G8 format (2 bytes per texel)
    regions[1].bufferOffset = 16;
    regions[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    regions[1].imageSubresource.layerCount = 1;
    regions[1].imageOffset = {ccx, ccy, 0};
    regions[1].imageExtent = {1, 1, 1};

    pfnCopyImgBuf(cb, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  (VkBuffer)m_FrucProbeBuffer, 2, regions);

    // Barrier 2: restore both planes to origLayout for ffmpeg's next access.
    VkImageMemoryBarrier toOrigBarriers[2] = {
        buildBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, origLayout,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
        buildBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, origLayout,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
    };
    pfnBarrier(cb,
               VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               0, 0, nullptr, 0, nullptr, 2, toOrigBarriers);

    pfnEnd(cb);

    // Submit on compute queue (libplacebo lock).  Wait on AVVkFrame.sem[0]
    // timeline = sem_value[0]; signal sem_value[0]+1.  Also signal local fence
    // for synchronous host wait.
    VkQueue computeQueue = VK_NULL_HANDLE;
    pfnGetQueue(m_Vulkan->device, m_Vulkan->queue_compute.index, 0, &computeQueue);

    uint64_t waitVal = vkFrame->sem_value[0];
    uint64_t signalVal = waitVal + 1;
    VkSemaphore sem = vkFrame->sem[0];
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    VkTimelineSemaphoreSubmitInfo tlInfo = {};
    tlInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tlInfo.waitSemaphoreValueCount = 1;
    tlInfo.pWaitSemaphoreValues = &waitVal;
    tlInfo.signalSemaphoreValueCount = 1;
    tlInfo.pSignalSemaphoreValues = &signalVal;

    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tlInfo;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &sem;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &sem;

    m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
    VkResult subRes = pfnSubmit(computeQueue, 1, &si, (VkFence)m_FrucProbeFence);
    m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);

    if (subRes != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe: vkQueueSubmit rc=%d — disabling",
                    (int)subRes);
        m_FrucProbeDisabled = true;
        return false;
    }
    // Bump the AVVkFrame timeline so subsequent ffmpeg / consumer waits
    // pick up our signal.
    vkFrame->sem_value[0] = signalVal;

    VkFence fence = (VkFence)m_FrucProbeFence;
    VkResult waitRes = pfnWaitFences(m_Vulkan->device, 1, &fence, VK_TRUE,
                                      /* timeout: 1 sec */ 1000ULL * 1000 * 1000);
    if (waitRes != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.a probe: vkWaitForFences rc=%d — disabling",
                    (int)waitRes);
        m_FrucProbeDisabled = true;
        return false;
    }
    pfnResetFences(m_Vulkan->device, 1, &fence);

    // Read one luma byte (plane 0, offset 0) + one UV pair (plane 1, offset 16),
    // do BT.709 full-range conversion on host, log Y/U/V/R/G/B together.
    // §J.3.e.2.b: this proves dual-plane access works AND validates that the
    // BT.709 conversion math we'll bake into §J.3.e.2.c's compute shader gives
    // sensible results on real decoded frames.
    void* mapped = nullptr;
    pfnMap(m_Vulkan->device, (VkDeviceMemory)m_FrucProbeBufferMem, 0, VK_WHOLE_SIZE, 0, &mapped);
    uint8_t y_raw = 0, cb_raw = 0, cr_raw = 0;
    if (mapped) {
        const uint8_t* p = (const uint8_t*)mapped;
        y_raw  = p[0];
        cb_raw = p[16];
        cr_raw = p[17];
        pfnUnmap(m_Vulkan->device, (VkDeviceMemory)m_FrucProbeBufferMem);
    }

    // §REVIEW-1215 R062：renderer 向主機協商的是 full range（getDecoderColorRange 回 COLOR_RANGE_FULL），
    // 這裡與 §J.3.e.2.c shader 都改用 BT.709 full-range 公式（原本套 limited-range 會壓死黑白位準）。
    // BT.709 full-range YUV (Y/Cb/Cr∈[0,255], UV 中心 128) → linear sRGB [0,1].
    auto u8tof = [](uint8_t v) { return (float)v / 255.0f; };
    float Y_n  = u8tof(y_raw);
    float Cb_n = u8tof(cb_raw) - 128.0f / 255.0f;
    float Cr_n = u8tof(cr_raw) - 128.0f / 255.0f;
    float r = Y_n + 1.5748f * Cr_n;
    float g = Y_n - 0.1873f * Cb_n - 0.4681f * Cr_n;
    float b = Y_n + 1.8556f * Cb_n;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    r = clamp01(r); g = clamp01(g); b = clamp01(b);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.b probe: PASS  size=%dx%d  origLayout=%d  "
                "center NV12 raw Y=%u Cb=%u Cr=%u → BT.709 full-range linear RGB (%.3f, %.3f, %.3f)",
                frame->width, frame->height, (int)origLayout,
                (unsigned)y_raw, (unsigned)cb_raw, (unsigned)cr_raw,
                r, g, b);
    return true;
}

// §J.3.e.2.d — reverse converter: planar fp32 RGB buffer → RGBA8 VkImage.
// Reads bufRGB (output from §J.3.e.2.c shader, layout R-plane / G-plane /
// B-plane each W*H floats), writes RGBA8 image with alpha=1.0.  Storage-image
// output binding (rgba8 format inferred from the layout qualifier).  GENERAL
// layout for the image so we don't need transitions between dispatch and
// libplacebo sampling (§J.3.e.2.e wraps this image as pl_tex).
static const char* kRgbImgShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) readonly  buffer RGB_in { float data[]; } rgbIn;
layout(binding = 1, rgba8) writeonly uniform image2D outImg;
layout(push_constant) uniform Params { int w; int h; } p;

void main() {
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= p.w || y >= p.h) return;
    int idx = y * p.w + x;
    int planeSize = p.w * p.h;
    float r = clamp(rgbIn.data[idx + 0 * planeSize], 0.0, 1.0);
    float g = clamp(rgbIn.data[idx + 1 * planeSize], 0.0, 1.0);
    float b = clamp(rgbIn.data[idx + 2 * planeSize], 0.0, 1.0);
    imageStore(outImg, ivec2(x, y), vec4(r, g, b, 1.0));
}
)GLSL";

// §J.3.e.2.c — NV12 → planar fp32 RGB compute shader.  Reads NV12 plane-0
// (Y) and plane-1 (UV interleaved at half-res) from raw byte storage buffers,
// applies BT.709 full-range YCbCr → linear sRGB conversion (same matrix as
// §J.3.e.2.b CPU sanity check), writes planar fp32 RGB to output storage
// buffer in (R-plane, G-plane, B-plane) layout — the format ncnn::VkMat
// expects for c=3 mats fed to RIFE.
//
// Caller pipeline (§J.3.e.2.c2 will wire it up):
//   1. vkCmdCopyImageToBuffer NV12 plane-0 → bufY (W*H bytes)
//   2. vkCmdCopyImageToBuffer NV12 plane-1 → bufUV (W*H/2 bytes)
//   3. buffer barrier (TRANSFER_WRITE → SHADER_READ)
//   4. vkCmdDispatch(ceilDiv(W,8), ceilDiv(H,8), 1) of THIS shader
//   5. result lands in bufRGB (W*H*3 floats, planar)
static const char* kNv12RgbShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) readonly  buffer Y_in   { uint  data[]; } yIn;
layout(binding = 1) readonly  buffer UV_in  { uint  data[]; } uvIn;
layout(binding = 2) writeonly buffer RGB_out{ float data[]; } rgbOut;
layout(push_constant) uniform Params { int w; int h; } p;

void main() {
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= p.w || y >= p.h) return;

    int yIdx   = y * p.w + x;
    uint yWord = yIn.data[yIdx >> 2];
    uint yByte = (yWord >> ((yIdx & 3) * 8)) & 0xFFu;
    float Y_raw = float(yByte) * (1.0 / 255.0);

    int chromaX  = x >> 1;
    int chromaY  = y >> 1;
    int uvByteI  = (chromaY * (p.w >> 1) + chromaX) * 2;
    uint uvWord0 = uvIn.data[uvByteI >> 2];
    uint uvWord1 = uvIn.data[(uvByteI + 1) >> 2];
    uint cbByte  = (uvWord0 >> ((uvByteI       & 3) * 8)) & 0xFFu;
    uint crByte  = (uvWord1 >> (((uvByteI + 1) & 3) * 8)) & 0xFFu;
    float Cb_raw = float(cbByte) * (1.0 / 255.0);
    float Cr_raw = float(crByte) * (1.0 / 255.0);

    // §REVIEW-1215 R062：renderer 協商 full range，原本套 limited-range 公式會再把黑白位準展開一次。
    float Y_n  = Y_raw;
    float Cb_n = Cb_raw - 128.0 / 255.0;
    float Cr_n = Cr_raw - 128.0 / 255.0;
    float r = clamp(Y_n + 1.5748   * Cr_n, 0.0, 1.0);
    float g = clamp(Y_n - 0.1873   * Cb_n - 0.4681 * Cr_n, 0.0, 1.0);
    float b = clamp(Y_n + 1.8556   * Cb_n, 0.0, 1.0);

    int outIdx    = y * p.w + x;
    int planeSize = p.w * p.h;
    rgbOut.data[outIdx + 0 * planeSize] = r;
    rgbOut.data[outIdx + 1 * planeSize] = g;
    rgbOut.data[outIdx + 2 * planeSize] = b;
}
)GLSL";

// =====================================================================
// §J.3.e.2.h — Generic FRUC port: HLSL → GLSL compute shaders.
//
// Three shaders matching D3D11 GenericFRUC's pipeline 1:1.  Algorithm
// preserved bit-for-bit (so quality should match D3D11 baseline);
// resource layout adapted to our planar fp32 RGB buffer format
// (§J.3.e.2.c output) instead of D3D11's RGBA8 textures.
//
// Pipeline (per real frame N from server):
//   1. NV12 → bufRGB compute (already shipped, §J.3.e.2.c forward)
//   2. memcpy bufRGB → prevRGB[ring slot N-1] for next frame's ME
//   3. If N >= 1:
//      a. ME compute: (prevRGB[ring N-2], currRGB=bufRGB) → mvField
//      b. MV median: mvField → mvFieldFiltered
//      c. Warp compute: (prevRGB, currRGB, mvFieldFiltered, t=0.5)
//         → interpRGB
//   4. interpRGB → VkImage (reverse compute, §J.3.e.2.d)
//   5. wrap as disposable pl_tex, pl_render_image at +8ms (interp slot)
//   6. pl_render_image(real AVVkFrame) at +16ms (real slot)
//
// Quality variants: only "balanced" (Q=1) implemented in first cut.
// Q=0 (Quality, +subpixel +adaptive) and Q=2 (Performance, -temporal)
// can be added later by prepending #define QUALITY_LEVEL N at compile.
//
// Push constants kept ≤ 32 bytes (well within Vulkan's 128-byte minimum
// guaranteed limit) — frameW/H, blockSize, mvW/H, blendFactor packed.
//
// MV field format: storage buffer of int packed pairs.  Each MV slot
// is 2 consecutive int32 (x, y) in Q1 fixed-point pixels (×2 actual px,
// matching D3D11 shader's bestMV_Q1 convention).  Index =
// (blockY * mvW + blockX) * 2.

// §J.3.e.2.i.23 (v1.4.85) — Pyramid 第 1 階 RGB ½ res downscale.
//
// 2×2 box-average 砍 1×res RGB 到 ½ res. Output planar fp32 RGB (same layout).
// Dispatch grid = (W/2 + 7) / 8 × (H/2 + 7) / 8, local_size = 8×8.
// Cost ~50us.
const char* kFrucRgbDownscaleHalfShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) readonly  buffer InRGB  { float data[]; } inFrame;
layout(binding = 1) writeonly buffer OutRGB { float data[]; } outFrame;

layout(push_constant) uniform Params {
    uint inWidth;
    uint inHeight;
    uint outWidth;
    uint outHeight;
} p;

float fetchInPlane(uint plane, int x, int y) {
    int xx = clamp(x, 0, int(p.inWidth)  - 1);
    int yy = clamp(y, 0, int(p.inHeight) - 1);
    uint planeSize = p.inWidth * p.inHeight;
    return inFrame.data[plane * planeSize + uint(yy) * p.inWidth + uint(xx)];
}
void storeOutPlane(uint plane, uint x, uint y, float v) {
    uint planeSize = p.outWidth * p.outHeight;
    outFrame.data[plane * planeSize + y * p.outWidth + x] = v;
}

void main() {
    uint ox = gl_GlobalInvocationID.x;
    uint oy = gl_GlobalInvocationID.y;
    if (ox >= p.outWidth || oy >= p.outHeight) return;

    int srcX = int(ox) * 2;
    int srcY = int(oy) * 2;
    for (uint plane = 0u; plane < 3u; plane++) {
        float v = (fetchInPlane(plane, srcX,     srcY    ) +
                   fetchInPlane(plane, srcX + 1, srcY    ) +
                   fetchInPlane(plane, srcX,     srcY + 1) +
                   fetchInPlane(plane, srcX + 1, srcY + 1)) * 0.25;
        storeOutPlane(plane, ox, oy, v);
    }
}
)GLSL";

// §J.3.e.2.i.23 (v1.4.85) — Pyramid 第 2 階 ½ res forward ME.
//
// 跟 1× res forward ME 同 census Hamming diamond search，但跑在 ½ res RGB
// + 8×8 block in ½ res (= 16×16 effective in 1× res).  Output MV 之後會被
// 1× res forward ME 用作 initial guess.
//
// Diamond 步階 [16, 8, 4, 2, 1] = cumulative reach ±31 in ½ res = ±62 in 1×
// res effective.  比 1× 的 [32,16,8,4,2,1] 少 1 step，但因 ½ res census
// 評估成本是 ¼ (image bytes 1/4) — 整體 ½ res ME ≈ 1× res ME 的 25-35% time.
const char* kFrucMotionEstHalfResShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#define SAMPLE_COUNT     3
#define SAMPLE_STRIDE    2  // ½ res 用較短 stride (1× res 是 4)
#define CENSUS_RADIUS    1

layout(binding = 0) readonly  buffer PrevRGB { float data[]; } prevFrame;
layout(binding = 1) readonly  buffer CurrRGB { float data[]; } currFrame;
layout(binding = 2) writeonly buffer OutMV   { int   data[]; } outMV;
// §J.3.e.2.i.24 (v1.4.86) — 3-stage pyramid 第 3 階 ¼ res MV predictor.
// hasCoarserMvPredictor=1 啟用 — 此 shader 跑 ½ res 時讀 ¼ MV; 跑 ¼ res 時
// 此 buffer stub-綁 (不讀).
layout(binding = 3) readonly  buffer CoarserMV { int data[]; } coarserMV;

layout(push_constant) uniform Params {
    uint halfFrameWidth;
    uint halfFrameHeight;
    uint blockSize;
    uint halfMvWidth;
    uint halfMvHeight;
    uint hasCoarserMvPredictor;  // §J.3.e.2.i.24 (v1.4.86) — 1 用 ¼ MV 當猜測
} p;

float loadPrevY(int x, int y) {
    int xx = clamp(x, 0, int(p.halfFrameWidth) - 1);
    int yy = clamp(y, 0, int(p.halfFrameHeight) - 1);
    int idx = yy * int(p.halfFrameWidth) + xx;
    int planeSize = int(p.halfFrameWidth) * int(p.halfFrameHeight);
    float r = prevFrame.data[idx];
    float g = prevFrame.data[idx + planeSize];
    float b = prevFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}
float loadCurrY(int x, int y) {
    int xx = clamp(x, 0, int(p.halfFrameWidth) - 1);
    int yy = clamp(y, 0, int(p.halfFrameHeight) - 1);
    int idx = yy * int(p.halfFrameWidth) + xx;
    int planeSize = int(p.halfFrameWidth) * int(p.halfFrameHeight);
    float r = currFrame.data[idx];
    float g = currFrame.data[idx + planeSize];
    float b = currFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}

uint censusDescriptorPrev(ivec2 pos) {
    float center = loadPrevY(pos.x, pos.y);
    uint bits = 0u; int bit = 0;
    for (int dy = -CENSUS_RADIUS; dy <= CENSUS_RADIUS; dy++) {
        for (int dx = -CENSUS_RADIUS; dx <= CENSUS_RADIUS; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = loadPrevY(pos.x + dx, pos.y + dy);
            bits |= ((nb < center) ? 1u : 0u) << bit;
            bit++;
        }
    }
    return bits;
}
uint censusDescriptorCurr(ivec2 pos) {
    float center = loadCurrY(pos.x, pos.y);
    uint bits = 0u; int bit = 0;
    for (int dy = -CENSUS_RADIUS; dy <= CENSUS_RADIUS; dy++) {
        for (int dx = -CENSUS_RADIUS; dx <= CENSUS_RADIUS; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = loadCurrY(pos.x + dx, pos.y + dy);
            bits |= ((nb < center) ? 1u : 0u) << bit;
            bit++;
        }
    }
    return bits;
}

uint hammingDist(uint a, uint b) { return bitCount(a ^ b); }

uint currCensusCache[SAMPLE_COUNT * SAMPLE_COUNT];

void buildCurrCensusCache(ivec2 curCenter) {
    int half_s = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_s, y * SAMPLE_STRIDE - half_s);
            ivec2 cp = clamp(curCenter + offset,
                             ivec2(0, 0),
                             ivec2(int(p.halfFrameWidth) - 1, int(p.halfFrameHeight) - 1));
            currCensusCache[y * SAMPLE_COUNT + x] = censusDescriptorCurr(cp);
        }
    }
}

float computeCensusCost(ivec2 refCenter, ivec2 curCenter, float abortAbove) {
    float cost = 0.0;
    int half_s = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_s, y * SAMPLE_STRIDE - half_s);
            ivec2 rp = clamp(refCenter + offset,
                             ivec2(0, 0),
                             ivec2(int(p.halfFrameWidth) - 1, int(p.halfFrameHeight) - 1));
            cost += float(hammingDist(censusDescriptorPrev(rp),
                                      currCensusCache[y * SAMPLE_COUNT + x]));
        }
        if (cost >= abortAbove) return cost;
    }
    return cost;
}

const ivec2 searchPattern[8] = ivec2[8](
    ivec2(0,-1), ivec2(0,1), ivec2(-1,0), ivec2(1,0),
    ivec2(-1,-1), ivec2(1,-1), ivec2(-1,1), ivec2(1,1)
);

void storeOutMV(int bx, int by, ivec2 v) {
    int idx = (by * int(p.halfMvWidth) + bx) * 2;
    outMV.data[idx]     = v.x;
    outMV.data[idx + 1] = v.y;
}

void main() {
    uint blockX = gl_GlobalInvocationID.x;
    uint blockY = gl_GlobalInvocationID.y;
    if (blockX >= p.halfMvWidth || blockY >= p.halfMvHeight) return;

    int halfSample = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    ivec2 blockCenter = ivec2(int(blockX * p.blockSize + p.blockSize / 2u),
                              int(blockY * p.blockSize + p.blockSize / 2u));
    blockCenter = clamp(blockCenter,
                        ivec2(halfSample, halfSample),
                        ivec2(int(p.halfFrameWidth)  - halfSample - 1,
                              int(p.halfFrameHeight) - halfSample - 1));

    buildCurrCensusCache(blockCenter);

    ivec2 bestMV = ivec2(0, 0);
    float bestCost = computeCensusCost(blockCenter, blockCenter, 1e9);
    if (bestCost < float(SAMPLE_COUNT * SAMPLE_COUNT) * 0.5) {
        storeOutMV(int(blockX), int(blockY), ivec2(0, 0));
        return;
    }

    // §J.3.e.2.i.24 (v1.4.86) Pyramid 3-stage — ¼ MV as predictor for ½ res ME.
    // ¼ MV unit = 2 ¼ res pixel = 2 ½ res pixel.  Scale ×2 → ½ res integer.
    if (p.hasCoarserMvPredictor != 0u) {
        int coarserMvW = int(p.halfMvWidth) / 2;
        // §REVIEW-1215 SV-R062：½ 階的 block 維度是奇數時（例如 1080p 的 67 列），最後一列／欄除以 2 會超出
        // ¼ 階 MV 緩衝區（以整數除法 (w/2)*(h/2) 配置）；夾在上一階範圍內
        int qBx = min(int(blockX) / 2, max(coarserMvW - 1, 0));
        int qBy = min(int(blockY) / 2, max(int(p.halfMvHeight) / 2 - 1, 0));
        int qIdx = (qBy * coarserMvW + qBx) * 2;
        ivec2 quarterMV_Q1 = ivec2(coarserMV.data[qIdx], coarserMV.data[qIdx + 1]);
        ivec2 quarterMV_int = ivec2(
            (quarterMV_Q1.x >= 0 ? quarterMV_Q1.x + 1 : quarterMV_Q1.x - 1) / 2,
            (quarterMV_Q1.y >= 0 ? quarterMV_Q1.y + 1 : quarterMV_Q1.y - 1) / 2
        );
        ivec2 predMV = quarterMV_int * 2;
        ivec2 refCenterPred = blockCenter + predMV;
        if (all(greaterThanEqual(refCenterPred, ivec2(halfSample, halfSample))) &&
            all(lessThan(refCenterPred,
                         ivec2(int(p.halfFrameWidth)  - halfSample,
                               int(p.halfFrameHeight) - halfSample)))) {
            float predCost = computeCensusCost(refCenterPred, blockCenter, bestCost);
            if (predCost < bestCost) { bestCost = predCost; bestMV = predMV; }
        }
    }

    // Diamond steps: 有 predictor 時縮 [4,2,1] (predictor 已抓 big motion),
    // 無 predictor 時用 [16,8,4,2,1] = ±31 in res-space.
    const int DIAMOND_STEPS_FULL[5] = int[5](16, 8, 4, 2, 1);
    const int DIAMOND_STEPS_FINE[3] = int[3](4, 2, 1);
    int DIAMOND_STEPS[5];
    int STEP_COUNT;
    if (p.hasCoarserMvPredictor != 0u) {
        STEP_COUNT = 3;
        DIAMOND_STEPS[0] = DIAMOND_STEPS_FINE[0];
        DIAMOND_STEPS[1] = DIAMOND_STEPS_FINE[1];
        DIAMOND_STEPS[2] = DIAMOND_STEPS_FINE[2];
    } else {
        STEP_COUNT = 5;
        for (int k = 0; k < 5; k++) DIAMOND_STEPS[k] = DIAMOND_STEPS_FULL[k];
    }
    float prevStepBestCost = bestCost;
    for (int si = 0; si < STEP_COUNT; si++) {
        int step = DIAMOND_STEPS[si];
        ivec2 prevBestMV = bestMV;
        for (int i = 0; i < 8; i++) {
            ivec2 candidate = prevBestMV + searchPattern[i] * step;
            ivec2 refCenter = blockCenter + candidate;
            if (any(lessThan(refCenter, ivec2(halfSample, halfSample))) ||
                any(greaterThanEqual(refCenter,
                                      ivec2(int(p.halfFrameWidth)  - halfSample,
                                            int(p.halfFrameHeight) - halfSample))))
                continue;
            float cost = computeCensusCost(refCenter, blockCenter, bestCost);
            if (cost < bestCost) { bestCost = cost; bestMV = candidate; }
        }
        if (bestCost >= prevStepBestCost) break;
        prevStepBestCost = bestCost;
    }

    // Output as Q1 (×2) in ½ res 座標.  之後 1× res ME scale 2× 進 1× space.
    ivec2 bestMV_Q1;
    if (bestCost > float(SAMPLE_COUNT * SAMPLE_COUNT) * 3.0) {
        bestMV_Q1 = ivec2(0, 0);
    } else {
        bestMV_Q1 = bestMV * 2;
        bestMV_Q1 = clamp(bestMV_Q1, ivec2(-64, -64), ivec2(64, 64));  // ½ res ±32 = 1× ±64
    }
    storeOutMV(int(blockX), int(blockY), bestMV_Q1);
}
)GLSL";

// Motion estimation shader — Balanced (Q=1) variant.
// Source: d3d11_motionest_compute.hlsl @ QUALITY_LEVEL=1.
// 8-neighbor diamond, 3×3 sample (9 census points), no sub-pixel,
// with temporal predictor.
// External linkage so initializeNcnnExternalHandoff (much earlier in TU)
// can forward-declare and reference these via extern.
const char* kFrucMotionEstShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#define QUALITY_LEVEL 1
#define SEARCH_NEIGHBORS 8
#define SAMPLE_COUNT     3
#define ENABLE_SUBPIXEL  0
#define ENABLE_TEMPORAL  1
#define SAMPLE_STRIDE    4
#define CENSUS_RADIUS    1

layout(binding = 0) readonly  buffer PrevRGB { float data[]; } prevFrame;
layout(binding = 1) readonly  buffer CurrRGB { float data[]; } currFrame;
layout(binding = 2) readonly  buffer PrevMV  { int   data[]; } prevMV;
layout(binding = 3) writeonly buffer OutMV   { int   data[]; } outMV;
// §J.3.e.2.i.23 (v1.4.85) Pyramid — ½ res MV predictor (optional).
// hasHalfMvPredictor=1 啟用; 跳過寬範圍 diamond [32,16,8,4] 只跑 [4,2,1].
// hasHalfMvPredictor=0 binding 4 仍綁定 stub buffer 但不讀.
layout(binding = 4) readonly  buffer HalfMV  { int   data[]; } halfMV;

layout(push_constant) uniform Params {
    uint frameWidth;
    uint frameHeight;
    uint blockSize;
    uint mvWidth;
    uint mvHeight;
    uint hasHalfMvPredictor;  // §J.3.e.2.i.23 (v1.4.85) Pyramid
} p;

// §B-DUMP A'.1 2026-05-07 — luma instead of R-channel-only census.
//
// Why: testufo + most game content has subjects whose R-channel contrast
// vs background is weak (UFO purple-blue on starry backdrop, mouse cursor
// red-on-black, projectile yellow-on-grass).  Census-on-R then computes a
// 9-bit pattern from R variation, which is noise on these subjects → all
// candidate offsets give similar census distance → ME picks MV=0 (cost
// rejection).  Luma (Y = 0.299R + 0.587G + 0.114B) reflects perceived
// brightness which is what humans + ME need; UFO-on-stars has strong Y
// contrast even when R is similar.
//
// Performance: extra 2 reads per loadR call (G + B planes), so per-pixel
// ~3× cost.  Census descriptor is ~9 reads per query, ME does ~3-9 census
// queries per block.  At 240×135 blocks, ME currently <1 ms/frame on RTX
// 3060; 3× → ~3 ms which is still well under the 16 ms budget.
//
// Buffer layout: prevFrame and currFrame are planar fp32 RGB —
//   plane 0 (R): offset 0
//   plane 1 (G): offset W*H
//   plane 2 (B): offset 2*W*H

float loadPrevY(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth) - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    float r = prevFrame.data[idx];
    float g = prevFrame.data[idx + planeSize];
    float b = prevFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}
float loadCurrY(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth) - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    float r = currFrame.data[idx];
    float g = currFrame.data[idx + planeSize];
    float b = currFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}

uint censusDescriptorPrev(ivec2 pos) {
    float center = loadPrevY(pos.x, pos.y);
    uint bits = 0u; int bit = 0;
    for (int dy = -CENSUS_RADIUS; dy <= CENSUS_RADIUS; dy++) {
        for (int dx = -CENSUS_RADIUS; dx <= CENSUS_RADIUS; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = loadPrevY(pos.x + dx, pos.y + dy);
            bits |= ((nb < center) ? 1u : 0u) << bit;
            bit++;
        }
    }
    return bits;
}
uint censusDescriptorCurr(ivec2 pos) {
    float center = loadCurrY(pos.x, pos.y);
    uint bits = 0u; int bit = 0;
    for (int dy = -CENSUS_RADIUS; dy <= CENSUS_RADIUS; dy++) {
        for (int dx = -CENSUS_RADIUS; dx <= CENSUS_RADIUS; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = loadCurrY(pos.x + dx, pos.y + dy);
            bits |= ((nb < center) ? 1u : 0u) << bit;
            bit++;
        }
    }
    return bits;
}

uint hammingDist(uint a, uint b) {
    return bitCount(a ^ b);
}

uint currCensusCache[SAMPLE_COUNT * SAMPLE_COUNT];

void buildCurrCensusCache(ivec2 curCenter) {
    int half_s = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_s, y * SAMPLE_STRIDE - half_s);
            ivec2 cp = clamp(curCenter + offset,
                             ivec2(0, 0),
                             ivec2(int(p.frameWidth) - 1, int(p.frameHeight) - 1));
            currCensusCache[y * SAMPLE_COUNT + x] = censusDescriptorCurr(cp);
        }
    }
}

float computeCensusCost(ivec2 refCenter, ivec2 curCenter, float abortAbove) {
    float cost = 0.0;
    int half_s = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_s, y * SAMPLE_STRIDE - half_s);
            ivec2 rp = clamp(refCenter + offset,
                             ivec2(0, 0),
                             ivec2(int(p.frameWidth) - 1, int(p.frameHeight) - 1));
            cost += float(hammingDist(censusDescriptorPrev(rp),
                                      currCensusCache[y * SAMPLE_COUNT + x]));
        }
        if (cost >= abortAbove) return cost;
    }
    return cost;
}

const ivec2 searchPattern[8] = ivec2[8](
    ivec2(0,-1), ivec2(0,1), ivec2(-1,0), ivec2(1,0),
    ivec2(-1,-1), ivec2(1,-1), ivec2(-1,1), ivec2(1,1)
);

ivec2 loadPrevMV(int bx, int by) {
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(prevMV.data[idx], prevMV.data[idx + 1]);
}
void storeOutMV(int bx, int by, ivec2 v) {
    int idx = (by * int(p.mvWidth) + bx) * 2;
    outMV.data[idx]     = v.x;
    outMV.data[idx + 1] = v.y;
}

void main() {
    uint blockX = gl_GlobalInvocationID.x;
    uint blockY = gl_GlobalInvocationID.y;
    if (blockX >= p.mvWidth || blockY >= p.mvHeight) return;

    int halfSample = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    ivec2 blockCenter = ivec2(int(blockX * p.blockSize + p.blockSize / 2u),
                              int(blockY * p.blockSize + p.blockSize / 2u));
    blockCenter = clamp(blockCenter,
                        ivec2(halfSample, halfSample),
                        ivec2(int(p.frameWidth) - halfSample - 1,
                              int(p.frameHeight) - halfSample - 1));

    buildCurrCensusCache(blockCenter);

    ivec2 bestMV   = ivec2(0, 0);
    float bestCost = computeCensusCost(blockCenter, blockCenter, 1e9);

    if (bestCost < float(SAMPLE_COUNT * SAMPLE_COUNT) * 0.5) {
        storeOutMV(int(blockX), int(blockY), ivec2(0, 0));
        return;
    }

    // Temporal predictor (Balanced/Quality)
    ivec2 prevMV_Q1 = loadPrevMV(int(blockX), int(blockY));
    prevMV_Q1 = clamp(prevMV_Q1, ivec2(-96, -96), ivec2(96, 96));
    ivec2 temporalMV = ivec2(
        (prevMV_Q1.x >= 0 ? prevMV_Q1.x + 1 : prevMV_Q1.x - 1) / 2,
        (prevMV_Q1.y >= 0 ? prevMV_Q1.y + 1 : prevMV_Q1.y - 1) / 2
    );
    {
        ivec2 refCenterTmp = blockCenter + temporalMV;
        if (all(greaterThanEqual(refCenterTmp, ivec2(halfSample, halfSample))) &&
            all(lessThan(refCenterTmp,
                         ivec2(int(p.frameWidth) - halfSample,
                               int(p.frameHeight) - halfSample)))) {
            float tmpCost = computeCensusCost(refCenterTmp, blockCenter, bestCost);
            if (tmpCost < bestCost) { bestCost = tmpCost; bestMV = temporalMV; }
        }
    }
    bool temporalConverged = (bestCost < float(SAMPLE_COUNT * SAMPLE_COUNT));

    // §B-DUMP A'.1 2026-05-07 — DIAMOND_STEPS actually expanded now.
    //
    // Previous: comment claimed [16, 4, 1] but code was [3, 1] (±4 px range).
    // §B-DUMP-MV log on testufo confirmed: max|MV| only 5 LSB Q1 = 2.5 px
    // even though UFO moves 30+ px/frame between server frames at 30fps.
    //
    // Now: [32, 16, 8, 4, 2, 1] with cumulative reach ±63 px (covers 60fps
    // server pan motion 15-25 px/frame, 30fps server pan motion 30-50 px/
    // frame, and most worst-case game-camera-snap up to 60 px/frame).
    //
    // Cost: 6 steps × 8 candidates max = 48 cost evaluations per block in
    // worst case (vs original 16).  ME currently <1 ms/frame on RTX 3060
    // → ~3 ms expected, still under 16 ms budget.  MAX_CANDIDATES bumped
    // to 48 to allow full 6-step diamond.
    //
    // Early-out preserved: if cost stops improving step-to-step, break out.
    // Most blocks converge within 2-3 steps when motion is small/zero.
    // §J.3.e.2.i.23 (v1.4.85) Pyramid — 用 ½ res MV 當 initial guess.
    // halfMV buffer 是 ½ res mvWidth/2 × mvHeight/2 個 block (8×8 在 ½ res = 16×16
    // effective in 1× res).  每 4 個 1× res 8×8 block 共享 1 個 ½ res block.
    // ½ res MV unit Q1 = 1× res 1 pixel; scale ×2 取得 1× res Q1 → integer.
    if (p.hasHalfMvPredictor != 0u) {
        int halfMvW = int(p.mvWidth) / 2;
        // §REVIEW-1215 SV-R062：block 維度是奇數時（例如 1080p 的 135 列），最後一列／欄除以 2 會超出
        // ½ 階 MV 緩衝區（以整數除法 (w/2)*(h/2) 配置）；夾在上一階範圍內
        int halfBx = min(int(blockX) / 2, max(halfMvW - 1, 0));
        int halfBy = min(int(blockY) / 2, max(int(p.mvHeight) / 2 - 1, 0));
        int halfIdx = (halfBy * halfMvW + halfBx) * 2;
        ivec2 halfMV_Q1 = ivec2(halfMV.data[halfIdx], halfMV.data[halfIdx + 1]);
        ivec2 halfMV_int = ivec2(
            (halfMV_Q1.x >= 0 ? halfMV_Q1.x + 1 : halfMV_Q1.x - 1) / 2,
            (halfMV_Q1.y >= 0 ? halfMV_Q1.y + 1 : halfMV_Q1.y - 1) / 2
        );
        ivec2 pyramidMV = halfMV_int * 2;  // ½ res integer → 1× res integer
        ivec2 refCenterPyr = blockCenter + pyramidMV;
        if (all(greaterThanEqual(refCenterPyr, ivec2(halfSample, halfSample))) &&
            all(lessThan(refCenterPyr,
                         ivec2(int(p.frameWidth) - halfSample,
                               int(p.frameHeight) - halfSample)))) {
            float pyrCost = computeCensusCost(refCenterPyr, blockCenter, bestCost);
            if (pyrCost < bestCost) { bestCost = pyrCost; bestMV = pyramidMV; }
        }
    }

    if (!temporalConverged) {
        const int MAX_CANDIDATES = 48;
        int candidateCount = 0;
        float prevStepBestCost = bestCost;
        // §J.3.e.2.i.23 (v1.4.85) Pyramid — 有 half-res predictor 跳過寬 diamond
        // [32,16,8] 直接 fine refine [4,2,1].  predictor 已抓 big motion.
        const int DIAMOND_STEPS_FULL[6] = int[6](32, 16, 8, 4, 2, 1);
        const int DIAMOND_STEPS_FINE[3] = int[3](4, 2, 1);
        int DIAMOND_STEP_COUNT = (p.hasHalfMvPredictor != 0u) ? 3 : 6;
        int DIAMOND_STEPS[6];
        if (p.hasHalfMvPredictor != 0u) {
            DIAMOND_STEPS[0] = DIAMOND_STEPS_FINE[0];
            DIAMOND_STEPS[1] = DIAMOND_STEPS_FINE[1];
            DIAMOND_STEPS[2] = DIAMOND_STEPS_FINE[2];
        } else {
            for (int k = 0; k < 6; k++) DIAMOND_STEPS[k] = DIAMOND_STEPS_FULL[k];
        }
        for (int si = 0; si < DIAMOND_STEP_COUNT; si++) {
            int step = DIAMOND_STEPS[si];
            ivec2 prevBestMV = bestMV;
            for (int i = 0; i < SEARCH_NEIGHBORS; i++) {
                if (candidateCount >= MAX_CANDIDATES) break;
                ivec2 candidate = prevBestMV + searchPattern[i] * step;
                ivec2 refCenter = blockCenter + candidate;
                if (any(lessThan(refCenter, ivec2(halfSample, halfSample))) ||
                    any(greaterThanEqual(refCenter,
                                          ivec2(int(p.frameWidth) - halfSample,
                                                int(p.frameHeight) - halfSample))))
                    continue;
                float cost = computeCensusCost(refCenter, blockCenter, bestCost);
                candidateCount++;
                if (cost < bestCost) { bestCost = cost; bestMV = candidate; }
            }
            if (candidateCount >= MAX_CANDIDATES) break;
            if (bestCost >= prevStepBestCost) break;
            prevStepBestCost = bestCost;
        }
    }

    // §J.3.e.2.i.21 (v1.4.83) — Phase C 半像素精修撤回。
    // 視覺改善存在但 +350us 計算成本造成 decode latency 從 0.5ms 飆 35-50ms
    // (FFmpeg vkQueueSubmit2 跟我們 compute chain 共用 graphics queue + s_VkFrucQueueLock
    // 互斥; 我們 hold lock 越久 decoder 等越久).  邊際收益不值得這個延遲代價.
    ivec2 bestMV_Q1 = bestMV * 2;

    // High-cost rejection → fallback to MV=0
    if (bestCost > float(SAMPLE_COUNT * SAMPLE_COUNT) * 3.0) {
        storeOutMV(int(blockX), int(blockY), ivec2(0, 0));
        return;
    }

    // Temporal smoothing: 60/40 current/prev
    ivec2 smoothedMV_Q1;
    if (all(equal(bestMV_Q1, ivec2(0, 0))) && all(equal(prevMV_Q1, ivec2(0, 0)))) {
        smoothedMV_Q1 = ivec2(0, 0);
    } else {
        smoothedMV_Q1 = ivec2(
            (bestMV_Q1.x * 6 + prevMV_Q1.x * 4 + 5) / 10,
            (bestMV_Q1.y * 6 + prevMV_Q1.y * 4 + 5) / 10
        );
        smoothedMV_Q1 = clamp(smoothedMV_Q1, ivec2(-96, -96), ivec2(96, 96));
    }
    storeOutMV(int(blockX), int(blockY), smoothedMV_Q1);
}
)GLSL";

// §J.3.e.2.i.17 (v1.4.82) — Backward ME shader (bidirectional Phase A).
//
// 之前 v1.4.76 嘗試 Phase A bidirectional 撞 vkQueueSubmit2 thread race
// (FFmpeg 7.x bypass lock_queue) 導致 fps→1.  v1.4.78 sync fix 修補 race
// 後重試 Phase A，加上 Explore agent 三個 fast-path 修補避免 SIMD divergence:
//   1. foundGood threshold 9 → 4.5 (匹配 forward ME fast-exit)
//   2. 刪 wide-fallback, local steps 改 [8,4,2,1] 32 candidates 一個 tight loop
//   3. high-cost rejection threshold 9 → 100 (避免有效搜尋被拒絕)
// 預期 backward ME ≈ 1000us (vs original 6000us 因為 fast-paths + 無 divergence).
//
// 跑 curr→prev backward search，用 forward MV 鏡像 -fwdMV 當 initial guess.
// Output: bwd MV at prev-coordinate blocks, stored as +motion_direction
// (對比 forward 存 -motion_direction). Warp shader 比較 |fwd_flipped - bwd|
// 作 occlusion mask trigger.
const char* kFrucMotionEstBackwardShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#define SAMPLE_COUNT     3
#define SAMPLE_STRIDE    4
#define CENSUS_RADIUS    1

layout(binding = 0) readonly  buffer PrevRGB { float data[]; } prevFrame;
layout(binding = 1) readonly  buffer CurrRGB { float data[]; } currFrame;
layout(binding = 2) readonly  buffer FwdMV   { int   data[]; } fwdMV;
layout(binding = 3) writeonly buffer OutMV   { int   data[]; } outMV;

layout(push_constant) uniform Params {
    uint frameWidth;
    uint frameHeight;
    uint blockSize;
    uint mvWidth;
    uint mvHeight;
    uint _pad0;
} p;

float loadPrevY(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth) - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    float r = prevFrame.data[idx];
    float g = prevFrame.data[idx + planeSize];
    float b = prevFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}
float loadCurrY(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth) - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    float r = currFrame.data[idx];
    float g = currFrame.data[idx + planeSize];
    float b = currFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}

uint censusDescriptorPrev(ivec2 pos) {
    float center = loadPrevY(pos.x, pos.y);
    uint bits = 0u; int bit = 0;
    for (int dy = -CENSUS_RADIUS; dy <= CENSUS_RADIUS; dy++) {
        for (int dx = -CENSUS_RADIUS; dx <= CENSUS_RADIUS; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = loadPrevY(pos.x + dx, pos.y + dy);
            bits |= ((nb < center) ? 1u : 0u) << bit;
            bit++;
        }
    }
    return bits;
}
uint censusDescriptorCurr(ivec2 pos) {
    float center = loadCurrY(pos.x, pos.y);
    uint bits = 0u; int bit = 0;
    for (int dy = -CENSUS_RADIUS; dy <= CENSUS_RADIUS; dy++) {
        for (int dx = -CENSUS_RADIUS; dx <= CENSUS_RADIUS; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = loadCurrY(pos.x + dx, pos.y + dy);
            bits |= ((nb < center) ? 1u : 0u) << bit;
            bit++;
        }
    }
    return bits;
}

uint hammingDist(uint a, uint b) { return bitCount(a ^ b); }

uint prevCensusCache[SAMPLE_COUNT * SAMPLE_COUNT];

void buildPrevCensusCache(ivec2 blockCenter) {
    int half_s = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_s, y * SAMPLE_STRIDE - half_s);
            ivec2 cp = clamp(blockCenter + offset,
                             ivec2(0, 0),
                             ivec2(int(p.frameWidth) - 1, int(p.frameHeight) - 1));
            prevCensusCache[y * SAMPLE_COUNT + x] = censusDescriptorPrev(cp);
        }
    }
}

float computeCensusCost(ivec2 refCenterCurr, ivec2 blockCenterPrev, float abortAbove) {
    float cost = 0.0;
    int half_s = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_s, y * SAMPLE_STRIDE - half_s);
            ivec2 rp = clamp(refCenterCurr + offset,
                             ivec2(0, 0),
                             ivec2(int(p.frameWidth) - 1, int(p.frameHeight) - 1));
            cost += float(hammingDist(censusDescriptorCurr(rp),
                                      prevCensusCache[y * SAMPLE_COUNT + x]));
        }
        if (cost >= abortAbove) return cost;
    }
    return cost;
}

const ivec2 searchPattern[8] = ivec2[8](
    ivec2(0,-1), ivec2(0,1), ivec2(-1,0), ivec2(1,0),
    ivec2(-1,-1), ivec2(1,-1), ivec2(-1,1), ivec2(1,1)
);

ivec2 loadFwdMV(int bx, int by) {
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(fwdMV.data[idx], fwdMV.data[idx + 1]);
}
void storeOutMV(int bx, int by, ivec2 v) {
    int idx = (by * int(p.mvWidth) + bx) * 2;
    outMV.data[idx]     = v.x;
    outMV.data[idx + 1] = v.y;
}

void main() {
    uint blockX = gl_GlobalInvocationID.x;
    uint blockY = gl_GlobalInvocationID.y;
    if (blockX >= p.mvWidth || blockY >= p.mvHeight) return;

    int halfSample = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    ivec2 blockCenter = ivec2(int(blockX * p.blockSize + p.blockSize / 2u),
                              int(blockY * p.blockSize + p.blockSize / 2u));
    blockCenter = clamp(blockCenter,
                        ivec2(halfSample, halfSample),
                        ivec2(int(p.frameWidth) - halfSample - 1,
                              int(p.frameHeight) - halfSample - 1));

    buildPrevCensusCache(blockCenter);

    // Initial guess = mirror of forward MV at same block index.
    ivec2 fwdMV_Q1 = loadFwdMV(int(blockX), int(blockY));
    fwdMV_Q1 = clamp(fwdMV_Q1, ivec2(-96, -96), ivec2(96, 96));
    ivec2 fwdMV_int = ivec2(
        (fwdMV_Q1.x >= 0 ? fwdMV_Q1.x + 1 : fwdMV_Q1.x - 1) / 2,
        (fwdMV_Q1.y >= 0 ? fwdMV_Q1.y + 1 : fwdMV_Q1.y - 1) / 2
    );
    ivec2 bestMV = -fwdMV_int;

    // Cost at mirror guess + zero — pick the smaller.
    float bestCost = 1e9;
    {
        ivec2 refCenterCurr = blockCenter + bestMV;
        if (all(greaterThanEqual(refCenterCurr, ivec2(halfSample, halfSample))) &&
            all(lessThan(refCenterCurr,
                         ivec2(int(p.frameWidth) - halfSample,
                               int(p.frameHeight) - halfSample)))) {
            bestCost = computeCensusCost(refCenterCurr, blockCenter, bestCost);
        }
    }
    {
        float zeroCost = computeCensusCost(blockCenter, blockCenter, bestCost);
        if (zeroCost < bestCost) { bestCost = zeroCost; bestMV = ivec2(0, 0); }
    }

    // §J.3.e.2.i.17 (v1.4.82) FIX 1: forward-matching fast-exit at 4.5.
    // 對應 forward ME line 1433-1436 的早退；低紋理 / 靜止 block 一個 cost
    // eval 就完事，省整個 diamond search.
    if (bestCost < float(SAMPLE_COUNT * SAMPLE_COUNT) * 0.5) {
        // Mirror guess 或 zero cost 已經夠低 ⟶ 直接用，跳所有 diamond.
        ivec2 finalMV_Q1 = bestMV * 2;
        finalMV_Q1 = clamp(finalMV_Q1, ivec2(-96, -96), ivec2(96, 96));
        storeOutMV(int(blockX), int(blockY), finalMV_Q1);
        return;
    }

    // §J.3.e.2.i.17 (v1.4.82) FIX 2: single tight diamond [8,4,2,1] = 32 cand.
    // 取代原本 [4,2,1] local + [16,8,4] wide 雙階 fallback (24 + 24 = 48 worst
    // case, 但 SIMD divergence stall 嚴重).  Tight loop 跨 4 個 step size 一條
    // path，所有 thread 走相同分支，divergence 最小化.
    const int LOCAL_STEPS[4] = int[4](8, 4, 2, 1);
    const int STEP_COUNT = 4;
    float prevStepBestCost = bestCost;
    for (int si = 0; si < STEP_COUNT; si++) {
        int step = LOCAL_STEPS[si];
        ivec2 prevBestMV = bestMV;
        for (int i = 0; i < 8; i++) {
            ivec2 candidate = prevBestMV + searchPattern[i] * step;
            ivec2 refCenterCurr = blockCenter + candidate;
            if (any(lessThan(refCenterCurr, ivec2(halfSample, halfSample))) ||
                any(greaterThanEqual(refCenterCurr,
                                      ivec2(int(p.frameWidth) - halfSample,
                                            int(p.frameHeight) - halfSample))))
                continue;
            float cost = computeCensusCost(refCenterCurr, blockCenter, bestCost);
            if (cost < bestCost) { bestCost = cost; bestMV = candidate; }
        }
        if (bestCost >= prevStepBestCost) break;
        prevStepBestCost = bestCost;
    }

    // §J.3.e.2.i.17 (v1.4.82) FIX 3: high-cost rejection 9 → 100.
    // 原本 cost > 9 就拒絕回傳 MV=0 太嚴格 — 紋理豐富區 hamming 即使對齊也
    // 可能是 20-50 (census 9-bit × 9 samples).  100 = ~一半比特錯算 reasonable
    // upper bound, 真的 garbage MV 才會踩過.
    // §J.3.e.2.i.21 (v1.4.83) — Phase C 半像素精修撤回（同 forward ME）.
    ivec2 bestMV_Q1;
    if (bestCost > 100.0) {
        bestMV_Q1 = ivec2(0, 0);
    } else {
        bestMV_Q1 = bestMV * 2;
        bestMV_Q1 = clamp(bestMV_Q1, ivec2(-96, -96), ivec2(96, 96));
    }
    storeOutMV(int(blockX), int(blockY), bestMV_Q1);
}
)GLSL";

// §J.3.e.2.i.19 (v1.4.83) — Phase B uncertainty flag pre-pass.
//
// 對每個 8×8 forward MV block 計算 (fwd + bwd) consistency error + 4-neighbor
// MV gradient max.  高於 threshold 標 needRefine=1 (1 byte/block, 240×135 ≈
// 32KB at 1080p mvW×mvH = 240×135).  下一階 4×4 fine ME shader 只對 flagged
// blocks 跑 refinement,其他直接 copy parent 8×8 MV.
//
// Conservative threshold tuning: refine ratio 5-15% expected; over-refine
// 會把 chain 推爆 TRIPLE slot.
const char* kFrucMvUncertaintyFlagShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) readonly  buffer FwdMV     { int data[];  } fwdMV;
layout(binding = 1) readonly  buffer BwdMV     { int data[];  } bwdMV;
layout(binding = 2) writeonly buffer FlagBuf   { uint data[]; } flagBuf;

layout(push_constant) uniform Params {
    uint mvWidth;
    uint mvHeight;
    uint _pad0;
    uint _pad1;
} p;

ivec2 loadFwdMV(int bx, int by) {
    bx = clamp(bx, 0, int(p.mvWidth)  - 1);
    by = clamp(by, 0, int(p.mvHeight) - 1);
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(fwdMV.data[idx], fwdMV.data[idx + 1]);
}
ivec2 loadBwdMV(int bx, int by) {
    bx = clamp(bx, 0, int(p.mvWidth)  - 1);
    by = clamp(by, 0, int(p.mvHeight) - 1);
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(bwdMV.data[idx], bwdMV.data[idx + 1]);
}

void main() {
    uint bx = gl_GlobalInvocationID.x;
    uint by = gl_GlobalInvocationID.y;
    if (bx >= p.mvWidth || by >= p.mvHeight) return;

    // (1) fwd + bwd consistency.  Stored convention: fwd = -motion, bwd = +motion,
    // consistent: fwd + bwd ≈ 0.  Larger = ME failed (occlusion).
    vec2 fwd = vec2(loadFwdMV(int(bx), int(by))) * 0.5;
    vec2 bwdv = vec2(loadBwdMV(int(bx), int(by))) * 0.5;
    vec2 consistDiff = fwd + bwdv;
    float consistSq = dot(consistDiff, consistDiff);

    // (2) 4-neighbor MV gradient max (forward only).
    vec2 mvL = vec2(loadFwdMV(int(bx) - 1, int(by)    )) * 0.5;
    vec2 mvR = vec2(loadFwdMV(int(bx) + 1, int(by)    )) * 0.5;
    vec2 mvU = vec2(loadFwdMV(int(bx),     int(by) - 1)) * 0.5;
    vec2 mvD = vec2(loadFwdMV(int(bx),     int(by) + 1)) * 0.5;
    vec2 dL = fwd - mvL;
    vec2 dR = fwd - mvR;
    vec2 dU = fwd - mvU;
    vec2 dD = fwd - mvD;
    float gradSqMax = max(max(dot(dL, dL), dot(dR, dR)),
                          max(dot(dU, dU), dot(dD, dD)));

    // §J.3.e.2.i.21 (v1.4.83) — Threshold tuning bumped (8→32 / 16→64).
    // 之前 5-15% refine ratio 造成 4×4 fine dispatch +500us 計算鏈時間, 觸發
    // decode latency 連鎖反應 (graphics queue 跟 FFmpeg 共用 + s_VkFrucQueueLock).
    // 提高到 consist_sq > 32 (≈5.7 px err) OR grad_sq > 64 (≈8 px MV jump) ⟶
    // refine ratio 預期 1-5%, 省 ~150us, 同時保留真正嚴重 occlusion / boundary
    // 區塊的 4×4 refinement.
    uint needRefine = (consistSq > 32.0 || gradSqMax > 64.0) ? 1u : 0u;

    uint idx = by * p.mvWidth + bx;
    flagBuf.data[idx] = needRefine;
}
)GLSL";

// §J.3.e.2.i.19 (v1.4.83) — Phase B 4×4 fine ME shader.
//
// Dispatch grid = (mvW × 2, mvH × 2) — one thread per 4×4 fine block.
// Parent 8×8 block index = fine_idx / 2.  讀 needRefineFlag at parent: if 0,
// 直接 copy parent fwdMV (4 個 fine block 共 parent MV).  Else, 以 parent
// fwdMV 為 initial guess, search ±2 px local diamond [2,1] = 16 candidates.
//
// 用 4×4 block center sampling (smaller window than 8×8) — census still 3×3
// stride 4.  Output: fineMV buffer (size = mvW*2 * mvH*2 * 2 * sizeof(int)).
const char* kFrucMotionEstFine4x4ShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#define SAMPLE_COUNT     3
#define SAMPLE_STRIDE    2   // 4×4 block: tighter sample stride than 8×8

layout(binding = 0) readonly  buffer PrevRGB    { float data[]; } prevFrame;
layout(binding = 1) readonly  buffer CurrRGB    { float data[]; } currFrame;
layout(binding = 2) readonly  buffer FwdMV      { int   data[]; } fwdMV;
layout(binding = 3) readonly  buffer FlagBuf    { uint  data[]; } flagBuf;
layout(binding = 4) writeonly buffer FineMV     { int   data[]; } outFineMV;

layout(push_constant) uniform Params {
    uint frameWidth;
    uint frameHeight;
    uint coarseBlockSize;  // 8
    uint coarseMvWidth;
    uint coarseMvHeight;
    uint _pad0;
} p;

float loadPrevY(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth) - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    float r = prevFrame.data[idx];
    float g = prevFrame.data[idx + planeSize];
    float b = prevFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}
float loadCurrY(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth) - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    float r = currFrame.data[idx];
    float g = currFrame.data[idx + planeSize];
    float b = currFrame.data[idx + 2 * planeSize];
    return 0.299 * r + 0.587 * g + 0.114 * b;
}

uint censusDescriptor3x3(float center, int x, int y, bool fromCurr) {
    uint bits = 0u; int bit = 0;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = fromCurr ? loadCurrY(x + dx, y + dy) : loadPrevY(x + dx, y + dy);
            bits |= ((nb < center) ? 1u : 0u) << bit;
            bit++;
        }
    }
    return bits;
}

uint hammingDist(uint a, uint b) { return bitCount(a ^ b); }

ivec2 loadFwdMV(int bx, int by) {
    bx = clamp(bx, 0, int(p.coarseMvWidth)  - 1);
    by = clamp(by, 0, int(p.coarseMvHeight) - 1);
    int idx = (by * int(p.coarseMvWidth) + bx) * 2;
    return ivec2(fwdMV.data[idx], fwdMV.data[idx + 1]);
}

uint loadFlag(int bx, int by) {
    bx = clamp(bx, 0, int(p.coarseMvWidth)  - 1);
    by = clamp(by, 0, int(p.coarseMvHeight) - 1);
    return flagBuf.data[by * int(p.coarseMvWidth) + bx];
}

void storeFineMV(int fbx, int fby, ivec2 v) {
    uint fineW = p.coarseMvWidth * 2u;
    int idx = (fby * int(fineW) + fbx) * 2;
    outFineMV.data[idx]     = v.x;
    outFineMV.data[idx + 1] = v.y;
}

void main() {
    uint fineBx = gl_GlobalInvocationID.x;
    uint fineBy = gl_GlobalInvocationID.y;
    uint fineW = p.coarseMvWidth  * 2u;
    uint fineH = p.coarseMvHeight * 2u;
    if (fineBx >= fineW || fineBy >= fineH) return;

    // Parent 8×8 block.
    int parentBx = int(fineBx) / 2;
    int parentBy = int(fineBy) / 2;
    ivec2 parentMV_Q1 = loadFwdMV(parentBx, parentBy);

    // Early-out: if parent not flagged, just copy parent MV.
    uint needRefine = loadFlag(parentBx, parentBy);
    if (needRefine == 0u) {
        storeFineMV(int(fineBx), int(fineBy), parentMV_Q1);
        return;
    }

    // 4×4 block center: half of coarse blockSize (= 4) shift inside parent.
    int fineBlockSize = int(p.coarseBlockSize) / 2;  // 4
    ivec2 fineCenter = ivec2(int(fineBx) * fineBlockSize + fineBlockSize / 2,
                             int(fineBy) * fineBlockSize + fineBlockSize / 2);
    int halfSample = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;  // 3
    fineCenter = clamp(fineCenter,
                       ivec2(halfSample + 4, halfSample + 4),
                       ivec2(int(p.frameWidth) - halfSample - 5,
                             int(p.frameHeight) - halfSample - 5));

    // Build curr census cache.
    uint currCensusCache[SAMPLE_COUNT * SAMPLE_COUNT];
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            int sx = fineCenter.x + (x * SAMPLE_STRIDE - halfSample);
            int sy = fineCenter.y + (y * SAMPLE_STRIDE - halfSample);
            sx = clamp(sx, 0, int(p.frameWidth)  - 1);
            sy = clamp(sy, 0, int(p.frameHeight) - 1);
            float c = loadCurrY(sx, sy);
            currCensusCache[y * SAMPLE_COUNT + x] = censusDescriptor3x3(c, sx, sy, true);
        }
    }

    // Initial guess = parent integer MV.
    ivec2 fwdMV_int = ivec2(
        (parentMV_Q1.x >= 0 ? parentMV_Q1.x + 1 : parentMV_Q1.x - 1) / 2,
        (parentMV_Q1.y >= 0 ? parentMV_Q1.y + 1 : parentMV_Q1.y - 1) / 2
    );
    ivec2 bestMV = fwdMV_int;
    float bestCost = 1e9;

    // Cost helper at given mv offset (in prev frame, refCenter = fineCenter + mv).
    // (NB: forward ME convention — search in prev for curr.)
    const ivec2 searchPattern[8] = ivec2[8](
        ivec2(0,-1), ivec2(0,1), ivec2(-1,0), ivec2(1,0),
        ivec2(-1,-1), ivec2(1,-1), ivec2(-1,1), ivec2(1,1)
    );

    // Initial cost at parent's guess.
    {
        ivec2 refCenter = fineCenter + bestMV;
        if (all(greaterThanEqual(refCenter, ivec2(halfSample, halfSample))) &&
            all(lessThan(refCenter,
                         ivec2(int(p.frameWidth)  - halfSample,
                               int(p.frameHeight) - halfSample)))) {
            float cost = 0.0;
            for (int y = 0; y < SAMPLE_COUNT; y++) {
                for (int x = 0; x < SAMPLE_COUNT; x++) {
                    int sx = refCenter.x + (x * SAMPLE_STRIDE - halfSample);
                    int sy = refCenter.y + (y * SAMPLE_STRIDE - halfSample);
                    sx = clamp(sx, 0, int(p.frameWidth)  - 1);
                    sy = clamp(sy, 0, int(p.frameHeight) - 1);
                    float c = loadPrevY(sx, sy);
                    uint d = censusDescriptor3x3(c, sx, sy, false);
                    cost += float(hammingDist(d, currCensusCache[y * SAMPLE_COUNT + x]));
                }
            }
            bestCost = cost;
        }
    }

    // ±2 px diamond [2,1] = 16 candidates max.
    const int LOCAL_STEPS[2] = int[2](2, 1);
    float prevStepBest = bestCost;
    for (int si = 0; si < 2; si++) {
        int step = LOCAL_STEPS[si];
        ivec2 prevBestMV = bestMV;
        for (int i = 0; i < 8; i++) {
            ivec2 candidate = prevBestMV + searchPattern[i] * step;
            ivec2 refCenter = fineCenter + candidate;
            if (any(lessThan(refCenter, ivec2(halfSample, halfSample))) ||
                any(greaterThanEqual(refCenter,
                                      ivec2(int(p.frameWidth)  - halfSample,
                                            int(p.frameHeight) - halfSample))))
                continue;
            float cost = 0.0;
            bool aborted = false;
            for (int y = 0; y < SAMPLE_COUNT && !aborted; y++) {
                for (int x = 0; x < SAMPLE_COUNT; x++) {
                    int sx = refCenter.x + (x * SAMPLE_STRIDE - halfSample);
                    int sy = refCenter.y + (y * SAMPLE_STRIDE - halfSample);
                    sx = clamp(sx, 0, int(p.frameWidth)  - 1);
                    sy = clamp(sy, 0, int(p.frameHeight) - 1);
                    float c = loadPrevY(sx, sy);
                    uint d = censusDescriptor3x3(c, sx, sy, false);
                    cost += float(hammingDist(d, currCensusCache[y * SAMPLE_COUNT + x]));
                }
                if (cost >= bestCost) { aborted = true; break; }
            }
            if (!aborted && cost < bestCost) {
                bestCost = cost;
                bestMV = candidate;
            }
        }
        if (bestCost >= prevStepBest) break;
        prevStepBest = bestCost;
    }

    // Store Q1 (×2 integer).
    ivec2 bestMV_Q1 = clamp(bestMV * 2, ivec2(-96, -96), ivec2(96, 96));
    storeFineMV(int(fineBx), int(fineBy), bestMV_Q1);
}
)GLSL";

// MV median 3×3 filter shader.
// Source: d3d11_mv_median.hlsl (no quality variants).
const char* kFrucMvMedianShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) readonly  buffer MvIn  { int data[]; } mvIn;
layout(binding = 1) writeonly buffer MvOut { int data[]; } mvOut;

layout(push_constant) uniform Params {
    uint mvWidth;
    uint mvHeight;
    uint _pad0;
    uint _pad1;
} p;

#define S9(a, i, j) { int _m = min(a[i], a[j]); int _M = max(a[i], a[j]); a[i] = _m; a[j] = _M; }

void sort9(inout int a[9]) {
    S9(a, 0, 3) S9(a, 1, 7) S9(a, 2, 5) S9(a, 4, 8)
    S9(a, 0, 7) S9(a, 2, 4) S9(a, 3, 8) S9(a, 5, 6)
    S9(a, 0, 2) S9(a, 1, 3) S9(a, 4, 5) S9(a, 7, 8)
    S9(a, 1, 4) S9(a, 3, 6) S9(a, 5, 7)
    S9(a, 0, 1) S9(a, 2, 4) S9(a, 3, 5) S9(a, 6, 8)
    S9(a, 2, 3) S9(a, 4, 5) S9(a, 6, 7)
    S9(a, 1, 2) S9(a, 3, 4) S9(a, 5, 6)
}

ivec2 loadMV(int bx, int by) {
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(mvIn.data[idx], mvIn.data[idx + 1]);
}
void storeMV(int bx, int by, ivec2 v) {
    int idx = (by * int(p.mvWidth) + bx) * 2;
    mvOut.data[idx]     = v.x;
    mvOut.data[idx + 1] = v.y;
}

// §J.3.e.2.i.12 (v1.4.71) — range-bilateral MV median for edge-preserving
// outlier rejection.  v1.4.65 之前用 component-wise median (sort sx + sort sy
// 各自取 median) 在物體邊緣會把 foreground / background MV 盲目混合，
// warp 結果出現方塊狀馬賽克.  本版改成「以 center MV 為 reference 的
// trimmed mean」: 算 ||MV_i - MV_center||²，遠於 EDGE_DIST_SQ_THRESHOLD
// (8 MV-units = 4 px in Q1 storage) 的 neighbor 不參與平均.  好處：
//   - 邊界 block (center 是 foreground，背景 neighbor 不會混入): 邊界 MV 銳利
//   - smooth 區 (center + 鄰居 MV 相近): 退化成 mean(9), 跟原 median 等價
//   - outlier block (single noisy MV in smooth region): 自己被剔除，回歸鄰居均值
// 工程量: 拿掉 sort9() (sx/sy 各 21 inline pair compare-swap)，換 single
// pass distance-test loop.  GPU cost 跟原版相近 (~0.3ms on RTX 3060).
const int EDGE_DIST_SQ_THRESHOLD = 64;  // 8² in MV-units (Q1 = ½ pixel)

void main() {
    uint x = gl_GlobalInvocationID.x;
    uint y = gl_GlobalInvocationID.y;
    if (x >= p.mvWidth || y >= p.mvHeight) return;

    int sx[9]; int sy[9];
    int n = 0;
    int minX =  0x7FFF, maxX = -0x7FFF;
    int minY =  0x7FFF, maxY = -0x7FFF;
    int centerX = 0, centerY = 0;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            ivec2 q = clamp(ivec2(int(x) + dx, int(y) + dy),
                            ivec2(0, 0),
                            ivec2(int(p.mvWidth) - 1, int(p.mvHeight) - 1));
            ivec2 v = loadMV(q.x, q.y);
            sx[n] = v.x; sy[n] = v.y;
            if (n == 4) { centerX = v.x; centerY = v.y; }  // 3×3 中心 (dx=0,dy=0)
            minX = min(minX, v.x); maxX = max(maxX, v.x);
            minY = min(minY, v.y); maxY = max(maxY, v.y);
            n++;
        }
    }

    // Fast paths (跟 v1.4.70 一致).
    if (maxX == 0 && minX == 0 && maxY == 0 && minY == 0) {
        storeMV(int(x), int(y), ivec2(0, 0));
        return;
    }
    if (maxX - minX <= 1 && maxY - minY <= 1) {
        storeMV(int(x), int(y), ivec2(centerX, centerY));
        return;
    }

    // §J.3.e.2.i.12 (v1.4.71) — Range-bilateral trimmed mean.
    // For high-disparity neighborhoods (likely object edges)，center MV
    // 作為 reference，剔除離 center 太遠的 neighbor MVs，剩下 inlier
    // 做 mean.  Center 永遠 in (distance 0 < threshold).
    int kept = 0;
    int sumX = 0;
    int sumY = 0;
    for (int i = 0; i < 9; i++) {
        int dx = sx[i] - centerX;
        int dy = sy[i] - centerY;
        int dist2 = dx * dx + dy * dy;
        if (dist2 <= EDGE_DIST_SQ_THRESHOLD) {
            sumX += sx[i];
            sumY += sy[i];
            kept++;
        }
    }
    // kept >= 1 guaranteed (center always in).
    storeMV(int(x), int(y), ivec2(sumX / kept, sumY / kept));
}
)GLSL";

// Warp+blend shader — Balanced (Q=1) variant.
// Source: d3d11_warp_compute.hlsl @ QUALITY_LEVEL=1.
// Cheap adaptive (MV-magnitude weight, no extra texture reads),
// luma-gap catastrophic check, manual bilinear from planar buffers.
// Outputs to a planar fp32 RGB buffer (same layout as input bufRGB so
// §J.3.e.2.d reverse converter can consume it directly).
const char* kFrucWarpShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#define QUALITY_LEVEL 1
#define ENABLE_ADAPTIVE_BLEND 0
#define ENABLE_CHEAP_ADAPTIVE 1
// §β.11 (2026-05-10) — TRIPLE+ME 動態邊緣馬賽克 hypothesis fix.
// 閾值含義（L2 squared diff 單位）：
//   太低 (< 4, = <2px L2)：幾乎所有邊緣 block 觸發 pick → 方塊馬賽克
//   基準 8.0 (= 2.83px L2)：過濾 noise，大邊界仍 pick 保 edge 銳利度
//   太高 (> 16, = >4px L2)：pick 幾乎不觸發 → 邊緣 bilinear 糊
// §β.11.b (v1.4.193) — 改為 push constant runtime tunable：從 C++ 傳入
// p.edgeMvThreshold，預設 8.0f；日後 UI slider 直接改，不須重新編譯。
// 同一個閾值同步套用到 sampleMV pick 切換 + warp crossfade smoothstep。

layout(binding = 0) readonly  buffer PrevRGB { float data[]; } prevFrame;
layout(binding = 1) readonly  buffer CurrRGB { float data[]; } currFrame;
layout(binding = 2) readonly  buffer MV      { int   data[]; } motionField;
layout(binding = 3) writeonly buffer InterpRGB { float data[]; } interpFrame;
// §J.3.e.2.i.15 (v1.4.80) — Temporal MV field (前一幀的 forward MV).
// 在 hasTemporalMv=1 時用作 occlusion proxy (motion 對時間 gradient).
// hasTemporalMv=0 時 binding 4 仍須綁定 (descriptor consistency) 但
// shader 不讀 — 通常綁同一個 prevMV buffer 當 stub.
layout(binding = 4) readonly  buffer PrevMV  { int   data[]; } prevMotionField;
// §J.3.e.2.i.17 (v1.4.82) — Current-frame Backward MV (curr→prev direction,
// stored = +motion). 用於真 bidirectional consistency check (occlusion mask).
// hasBackwardMv=1 啟用; hasBackwardMv=0 stub-綁同 PrevMV buffer.
layout(binding = 5) readonly  buffer BwdMV   { int   data[]; } backwardMotionField;
// §J.3.e.2.i.19 (v1.4.83) Phase B — 4×4 fine MV (mvW*2 × mvH*2). 只在
// flagged block 有 refined MV;其餘 block fine buf 含 parent 8×8 MV (從 fine
// shader 直接 copy).  hasFineMv=1 啟用; =0 stub-綁同 fwdMV (binding 2).
layout(binding = 6) readonly  buffer FineMV     { int  data[]; } fineMotionField;
// §J.3.e.2.i.19 (v1.4.83) Phase B — needRefine flag (1 uint per 8×8 block).
layout(binding = 7) readonly  buffer FlagBuf    { uint data[]; } refineFlagBuf;

layout(push_constant) uniform Params {
    uint  frameWidth;
    uint  frameHeight;
    uint  mvBlockSize;
    uint  mvWidth;
    uint  mvHeight;
    float blendFactor;
    // §B2 2026-05-06 — TRIPLE 60→180 sample-offset 控制.
    // tFraction in [0,1] = interp 在 prev↔curr 時間軸上的位置.
    //   DUAL midpoint:   tFraction = 0.5
    //   TRIPLE 1/3 點:   tFraction = 0.3333...
    //   TRIPLE 2/3 點:   tFraction = 0.6666...
    // 用法：prevPos = pp - mv*tFraction, currPos = pp + mv*(1-tFraction).
    // blend default weight = tFraction （越接近 curr 給 curr 越多權重）.
    float tFraction;
    // §J.3.e.2.i.15 (v1.4.80) — 1 = prev-frame MV buffer (binding 4) 真實有效,
    // 啟用 temporal-coherence fade.
    uint  hasTemporalMv;
    // §J.3.e.2.i.17 (v1.4.82) — 1 = backward MV buffer (binding 5) 真實有效,
    // 啟用 occlusion-mask fade.
    uint  hasBackwardMv;
    // §J.3.e.2.i.19 (v1.4.83) Phase B — 1 = fine MV + flag buffer 真實有效,
    // sampleMV 在 flagged block 走 4×4 fine 路徑.
    uint  hasFineMv;
    // §β.11.b — edge-aware MV 閾值（L2 squared diff 單位）。
    // 預設 8.0（= 2.83px L2）；套用至 sampleMV pick 切換 + warp crossfade。
    // push const 44 byte total（前版 40 byte）。
    float edgeMvThreshold;
} p;

vec3 fetchPrevRGB(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth)  - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    return vec3(prevFrame.data[idx],
                prevFrame.data[idx + planeSize],
                prevFrame.data[idx + 2 * planeSize]);
}
vec3 fetchCurrRGB(int x, int y) {
    int xx = clamp(x, 0, int(p.frameWidth)  - 1);
    int yy = clamp(y, 0, int(p.frameHeight) - 1);
    int idx = yy * int(p.frameWidth) + xx;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    return vec3(currFrame.data[idx],
                currFrame.data[idx + planeSize],
                currFrame.data[idx + 2 * planeSize]);
}

// Bilinear sample of the planar fp32 RGB buffer at sub-pixel UV
// coordinates (0..1).  CLAMP edge handling.
vec3 sampleBilinearPrev(vec2 uv) {
    vec2 fp = uv * vec2(p.frameWidth, p.frameHeight) - 0.5;
    int x0 = int(floor(fp.x));
    int y0 = int(floor(fp.y));
    vec2 f = fp - vec2(x0, y0);
    vec3 c00 = fetchPrevRGB(x0,     y0);
    vec3 c10 = fetchPrevRGB(x0 + 1, y0);
    vec3 c01 = fetchPrevRGB(x0,     y0 + 1);
    vec3 c11 = fetchPrevRGB(x0 + 1, y0 + 1);
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}
vec3 sampleBilinearCurr(vec2 uv) {
    vec2 fp = uv * vec2(p.frameWidth, p.frameHeight) - 0.5;
    int x0 = int(floor(fp.x));
    int y0 = int(floor(fp.y));
    vec2 f = fp - vec2(x0, y0);
    vec3 c00 = fetchCurrRGB(x0,     y0);
    vec3 c10 = fetchCurrRGB(x0 + 1, y0);
    vec3 c01 = fetchCurrRGB(x0,     y0 + 1);
    vec3 c11 = fetchCurrRGB(x0 + 1, y0 + 1);
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}

ivec2 loadMVRaw(int bx, int by) {
    bx = clamp(bx, 0, int(p.mvWidth)  - 1);
    by = clamp(by, 0, int(p.mvHeight) - 1);
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(motionField.data[idx], motionField.data[idx + 1]);
}
// §J.3.e.2.i.15 (v1.4.80) — Prev-frame MV raw load.
// Same layout as loadMVRaw, reads from binding 4 (prevMotionField).
ivec2 loadPrevMVRaw(int bx, int by) {
    bx = clamp(bx, 0, int(p.mvWidth)  - 1);
    by = clamp(by, 0, int(p.mvHeight) - 1);
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(prevMotionField.data[idx], prevMotionField.data[idx + 1]);
}
// Block-level sample of prev-frame MV (no bilinear — temporal coherence is
// block-level coarse).  Stored convention is the same as forward MV
// (Q1, -motion_direction).  Returned in pixel units (Q1→float / 2).
// Caller compares with current-frame mv AFTER its `mv = -mv;` flip — so caller
// should also flip this with `-` to match +motion_direction convention.
vec2 samplePrevMV(vec2 pixelPos) {
    float bs = float(p.mvBlockSize);
    ivec2 bp = ivec2(floor(pixelPos / bs));
    return vec2(loadPrevMVRaw(bp.x, bp.y)) * 0.5;
}
// §J.3.e.2.i.17 (v1.4.82) — Current-frame Backward MV raw load.
// stored = +motion_direction (對比 forward 的 -motion_direction).
ivec2 loadBwdMVRaw(int bx, int by) {
    bx = clamp(bx, 0, int(p.mvWidth)  - 1);
    by = clamp(by, 0, int(p.mvHeight) - 1);
    int idx = (by * int(p.mvWidth) + bx) * 2;
    return ivec2(backwardMotionField.data[idx], backwardMotionField.data[idx + 1]);
}
// Block-level sample of backward MV. Returns +motion_direction in pixel units.
// Caller compares with `mv` (already flipped to +motion_direction in main).
vec2 sampleBwdMV(vec2 pixelPos) {
    float bs = float(p.mvBlockSize);
    ivec2 bp = ivec2(floor(pixelPos / bs));
    return vec2(loadBwdMVRaw(bp.x, bp.y)) * 0.5;
}

// §J.3.e.2.i.19 (v1.4.83) Phase B — Fine 4×4 MV sample (nearest, no bilinear
// since fine block 已是 4×4 already half coarse).  Caller checks needRefine
// flag at parent 8×8 first.  Returned in pixel units (Q1→float / 2).
vec2 sampleFineMV(vec2 pixelPos) {
    float fineBs = float(p.mvBlockSize) * 0.5;  // 4
    ivec2 fineIdx = ivec2(floor(pixelPos / fineBs));
    int fineW = int(p.mvWidth)  * 2;
    int fineH = int(p.mvHeight) * 2;
    fineIdx = clamp(fineIdx, ivec2(0, 0), ivec2(fineW - 1, fineH - 1));
    int idx = (fineIdx.y * fineW + fineIdx.x) * 2;
    return vec2(fineMotionField.data[idx], fineMotionField.data[idx + 1]) * 0.5;
}
uint loadRefineFlag(int bx, int by) {
    bx = clamp(bx, 0, int(p.mvWidth)  - 1);
    by = clamp(by, 0, int(p.mvHeight) - 1);
    return refineFlagBuf.data[by * int(p.mvWidth) + bx];
}

vec2 sampleMV(vec2 pixelPos) {
    // §J.3.e.2.i.19 (v1.4.83) Phase B — fine path on flagged blocks.
    // Trade-off: nearest-neighbor fine sample loses bilinear smoothness, but
    // 4-pixel granularity reduces edge mosaic substantially in flagged regions.
    if (p.hasFineMv != 0u) {
        float bs = float(p.mvBlockSize);
        ivec2 parentIdx = ivec2(floor(pixelPos / bs));
        parentIdx = clamp(parentIdx, ivec2(0, 0),
                          ivec2(int(p.mvWidth) - 1, int(p.mvHeight) - 1));
        if (loadRefineFlag(parentIdx.x, parentIdx.y) != 0u) {
            return sampleFineMV(pixelPos);
        }
    }
    // Coarse 8×8 bilinear path (existing v1.4.74 logic).
    float bs = float(p.mvBlockSize);
    vec2 mvPos = pixelPos / bs - 0.5;
    ivec2 mv00 = ivec2(floor(mvPos));
    ivec2 mv10 = mv00 + ivec2(1, 0);
    ivec2 mv01 = mv00 + ivec2(0, 1);
    ivec2 mv11 = mv00 + ivec2(1, 1);

    vec2 frac_v = mvPos - floor(mvPos);

    vec2 v00 = vec2(loadMVRaw(mv00.x, mv00.y)) * 0.5;
    vec2 v10 = vec2(loadMVRaw(mv10.x, mv10.y)) * 0.5;
    vec2 v01 = vec2(loadMVRaw(mv01.x, mv01.y)) * 0.5;
    vec2 v11 = vec2(loadMVRaw(mv11.x, mv11.y)) * 0.5;

    vec2 d01 = v00 - v10; vec2 d02 = v00 - v01;
    vec2 d13 = v10 - v11; vec2 d23 = v01 - v11;
    float maxDiffSq = max(max(dot(d01, d01), dot(d02, d02)),
                          max(dot(d13, d13), dot(d23, d23)));

    vec2 avgMv = 0.25 * (v00 + v10 + v01 + v11);
    float avgMagSq = dot(avgMv, avgMv);

    vec2 top = mix(v00, v10, frac_v.x);
    vec2 bot = mix(v01, v11, frac_v.x);
    vec2 bilinear = mix(top, bot, frac_v.y);

    vec2 pick = (frac_v.x < 0.5)
        ? ((frac_v.y < 0.5) ? v00 : v01)
        : ((frac_v.y < 0.5) ? v10 : v11);
    float threshSq = p.edgeMvThreshold * p.edgeMvThreshold;
    float isBoundary = step(threshSq, maxDiffSq)
                     * step(avgMagSq * 0.25, maxDiffSq);
    float t = isBoundary * smoothstep(threshSq, threshSq * 2.0, maxDiffSq);
    return mix(bilinear, pick, t);
}
)GLSL" R"GLSL(

void storeInterp(int x, int y, vec3 c) {
    int idx = y * int(p.frameWidth) + x;
    int planeSize = int(p.frameWidth) * int(p.frameHeight);
    interpFrame.data[idx]                 = c.r;
    interpFrame.data[idx + planeSize]     = c.g;
    interpFrame.data[idx + 2 * planeSize] = c.b;
}

// §B-quality (c1) 2026-05-06 — port of d3d11_warp_compute.hlsl Quality
// `computeAdaptiveWeight`.  Forward/backward MV consistency + big-motion
// 0.5 bias.  Vulkan port had only cheap-adaptive (Balanced) which lets
// spurious vy=1 noise propagate to interp frame Y position → 30Hz Y jitter
// on pure horizontal motion (testufo).  Quality fixes by giving 0 weight
// to the side that fails self-consistency check.
float computeAdaptiveWeight(vec2 pixelPos, vec2 mv) {
    vec2 prevPos = pixelPos - mv * 0.5;
    // §REVIEW-1104：main 已把 backward MV 取成 forward，這裡仍拿未取負的 sampleMV，一致性檢查會反號
    vec2 mvAtPrev = -sampleMV(prevPos);
    vec2 backFromPrev = prevPos + mvAtPrev * 0.5;
    float fwdError = length(backFromPrev - pixelPos);

    vec2 currPos = pixelPos + mv * 0.5;
    vec2 mvAtCurr = -sampleMV(currPos);
    vec2 backFromCurr = currPos - mvAtCurr * 0.5;
    float bwdError = length(backFromCurr - pixelPos);

    float prevConf = 1.0 - smoothstep(1.0, 10.0, fwdError);
    float currConf = 1.0 - smoothstep(1.0, 10.0, bwdError);

    float totalConf = prevConf + currConf;
    float w = (totalConf < 0.001) ? 0.5 : (currConf / totalConf);

    // Big-motion bias toward 0.5 — large MVs are more likely wrong (occlusion
    // / disocclusion).  Symmetric ghost > confident wrong-side pick.
    float mvMag2 = dot(mv, mv);
    float bigMotionBias = smoothstep(100.0, 400.0, mvMag2);
    return mix(w, 0.5, bigMotionBias);
}

void main() {
    uint px = gl_GlobalInvocationID.x;
    uint py = gl_GlobalInvocationID.y;
    if (px >= p.frameWidth || py >= p.frameHeight) return;

    vec2 pp   = vec2(float(px), float(py));
    vec2 dims = vec2(float(p.frameWidth), float(p.frameHeight));
    vec3 sameCurr = fetchCurrRGB(int(px), int(py));

    // §B-quality (c2) 2026-05-06 — blendFactor > 1.5 → bypass ME entirely.
    // 用來定位「上下抖動」是不是 ME 的 vy noise 引起的：直接 cross-fade
    // 同 pixel 位置的 prev / curr，不取任何 MV warp.  UFO 會 ghost 但不會
    // Y 軸 jitter（如果還抖代表問題不在 ME，而在 prev/curr buffer 或
    // dual-present timing）.
    if (p.blendFactor > 1.5) {
        // §B-quality (c2) 2026-05-06 — no-MV cross-fade diagnostic mode:
        // same pixel position mix(prev, curr, 0.5).  保留當 debug 工具，因
        // 為仍可用來辨別「motion-related artifact」（c2 應只有 ghost 沒 jitter）
        // 跟「pipeline-asymmetry artifact」（c2 也抖代表 RGB conversion 路徑
        // 不一致）。本次抖動真兇定位完後，real path 改走 m_FrucCurrRgbBuf
        // (§B-quality (d) in vkfruc.cpp) 已修好，c2 不再需要藍方塊 marker.
        vec3 prevAtPP = fetchPrevRGB(int(px), int(py));
        vec3 currAtPP = fetchCurrRGB(int(px), int(py));
        storeInterp(int(px), int(py), mix(prevAtPP, currAtPP, 0.5));
        return;
    }

    vec2 mv = sampleMV(pp);
    mv = clamp(mv, vec2(-48.0, -48.0), vec2(48.0, 48.0));

    // §B-DUMP-MV-SIGN 2026-05-07 — ME shader (line ~1353) produces
    // BACKWARD MV: candidate is offset s.t. prev[blockCenter+candidate]
    // matches curr[blockCenter], so stored mv = prevPos - currPos =
    // -(motion direction).  Warp's convention `prevPos = pp - mv*tF`
    // assumes FORWARD MV.  Without negation, sparkle at output position
    // pp samples prev/curr at OPPOSITE positions → interp shows reverse-
    // direction motion (sparkle trail goes backward).  Negate here so
    // downstream sample math gets forward MV.
    mv = -mv;

    // §B-DUMP-FALLBACK 2026-05-07 — when MV magnitude < 1 pixel, skip
    // warp but still produce a visible midpoint blend.  Original code
    // returned sameCurr which made interp pixel-identical to real_N
    // for low-MV regions (= most of frame in typical content) → user
    // perceived "FRUC isn't doing anything".  Now: mix(prev, curr, 0.5)
    // at same pp.  For truly static pixels (prev == curr) blend = same;
    // for sub-pixel motion blend produces subtle visible ghost.  No MV
    // used → no reverse-direction artifact possible.
    if (dot(mv, mv) < 1.0) {
        vec3 prevAtPP = fetchPrevRGB(int(px), int(py));
        storeInterp(int(px), int(py), mix(prevAtPP, sameCurr, 0.5));
        return;
    }

    // §B2 2026-05-06 — sample offset 由 tFraction 決定：
    //   DUAL  (tFraction=0.5):  prevPos = pp - mv*0.5,  currPos = pp + mv*0.5
    //   TRIPLE 1/3 (tFraction=0.333): prevPos = pp - mv*0.333, currPos = pp + mv*0.667
    //   TRIPLE 2/3 (tFraction=0.667): prevPos = pp - mv*0.667, currPos = pp + mv*0.333
    float tF = clamp(p.tFraction, 0.0, 1.0);
    vec2 prevOff = mv * tF;
    vec2 currOff = mv * (1.0 - tF);
    vec2 prevUV = (pp - prevOff + 0.5) / dims;
    vec2 currUV = (pp + currOff + 0.5) / dims;
    vec3 prevSample = sampleBilinearPrev(prevUV);
    vec3 currSample = sampleBilinearCurr(currUV);

    vec2 prevPos = pp - prevOff;
    vec2 currPos = pp + currOff;
    vec2 lo = vec2(0.5, 0.5);
    vec2 hi = vec2(float(p.frameWidth) - 0.5, float(p.frameHeight) - 0.5);
    bool prevValid = all(greaterThanEqual(prevPos, lo)) && all(lessThan(prevPos, hi));
    bool currValid = all(greaterThanEqual(currPos, lo)) && all(lessThan(currPos, hi));

    vec3 result;
    if (prevValid && currValid) {
        if (p.blendFactor < -1.5) {
            // §B-quality (c1) 2026-05-06 — Quality adaptive blend (port of
            // d3d11 Generic FRUC Quality preset).  Forward/backward MV
            // self-consistency → confidence-weighted blend → bigMotion bias
            // → luma-gap catastrophic backstop.  Skip the 2 extra sampleMV
            // calls when |mv| < 2 px (weight ≈ 0.5 anyway, both warps land
            // near-identical).
            float weight = (dot(mv, mv) < 4.0) ? 0.5
                                                : computeAdaptiveWeight(pp, mv);
            result = mix(prevSample, currSample, weight);
            // luma-gap catastrophic backstop (same as Balanced+Quality on d3d11)
            // §B-DUMP-LUMA 2026-05-07 — was b1 (full bias to curr at 25%+
            // luma gap), which collapsed all bright sparkle / high-contrast
            // edges back to currSample → user sees "interp = real_N" for
            // exactly the visually-interesting pixels.  Cap at 0.5 so worst
            // case keeps half-strength midpoint blend, restoring visible FRUC.
            const vec3 YC1 = vec3(0.299, 0.587, 0.114);
            float lg1 = abs(dot(prevSample, YC1) - dot(currSample, YC1));
            float b1 = smoothstep(0.05, 0.25, lg1) * 0.5;
            result = mix(result, currSample, b1);
        } else if (p.blendFactor >= 0.0) {
            // §B-quality (c0) 2026-05-06 — fixed blend, no luma-gap bias.
            // Cheap-adaptive 對 testufo 純水平 motion 視覺上會「上下抖動」：
            // luma-gap 大的邊緣 pixel 直接 = currSample，序列變
            // [F0, F1≈I0, F1, F2≈I1, F2, ...] → real frame stutter.
            // 純 mix(prev, curr, 0.5) 在邊緣會 ghost 但不抖。
            result = mix(prevSample, currSample, p.blendFactor);
        } else {
            // Balanced "cheap adaptive": tFraction base weight + luma-gap bias toward currSample.
            // §B-DUMP-LUMA 2026-05-07 — same fix as Quality path: cap luma
            // bias at 0.5 so high-contrast moving pixels still get half-
            // strength midpoint blend rather than collapsing to currSample.
            float w = tF;
            const vec3 YC = vec3(0.299, 0.587, 0.114);
            float lg = abs(dot(prevSample, YC) - dot(currSample, YC));
            float b = smoothstep(0.05, 0.25, lg) * 0.5;
            vec3 blended = mix(prevSample, currSample, w);
            result = mix(blended, currSample, b);
        }
    } else {
        result = prevValid ? prevSample
               : (currValid ? currSample : sameCurr);
    }

    // §J.3.e.2.i.13 (v1.4.74) — Edge-fade triggered by MV **gradient**, not magnitude.
    //
    // 為什麼之前 v1.4.72 magnitude-based 完全沒效：mosaic 不是出在「高速 MV
    // 區域」，而是出在 MV 不連續區域 (foreground/background boundary, occlusion).
    // 物體在畫面中均速大幅度移動 (|MV| 大但連續) 完全沒有 mosaic — warp 把
    // 整個物體一致位移就好。mosaic 出現在 8×8 block-match 取樣對應到的物體
    // 邊緣：邊緣這側 block 取了物體 MV、那側 block 取了背景 MV，sampleMV
    // 用 edge-aware pick 後仍會在 8-pixel 步階上看到 step-function texture
    // misalignment → 視覺上就是方塊狀 mosaic.
    //
    // 正確判據：4-neighbor MV **gradient** (max squared diff to 4 cardinal
    // neighbors).  高 gradient ⟺ 跨越 motion boundary ⟺ warp 出 mosaic 的
    // 危險區域。在這些區域 fade 朝 **no-MV crossfade** = mix(prev[pp], curr[pp], tF)
    // — 同位置 prev/curr 時間插值，有 soft ghost 但絕無方塊。Tradeoff 是
    // motion boundary 處看起來會「糊一圈」而非「整齊但抖動的方塊」，視覺
    // 上後者刺眼很多。
    //
    // smoothstep(8, 64, mvGradSqMax) ramp:
    //   max neighbor diff² < 8   (|Δmv| < 2.83 px)  → α=0    (warp 全強)
    //   max neighbor diff² > 64  (|Δmv| > 8 px)     → α=0.85 (近全 crossfade)
    //   in between                                 → smooth
    // 0.85 max 是 aggressive tuning：要完全切到 1.0 會在乾淨 ME 邊緣失去
    // FRUC 動作平滑感，留 15% warp 維持一些連續性。閾值 8 (= 2.83 px L2)
    // 跟 sampleMV 的 EDGE_AWARE_MV_THRESHOLD=8.0 對齊：sampleMV pick 切換
    // 跟 warp crossfade 切換同步發生。
    float bs = float(p.mvBlockSize);
    int blockX = int(float(px) / bs);
    int blockY = int(float(py) / bs);
    vec2 mvC4 = vec2(loadMVRaw(blockX,     blockY    )) * 0.5;
    vec2 mvL4 = vec2(loadMVRaw(blockX - 1, blockY    )) * 0.5;
    vec2 mvR4 = vec2(loadMVRaw(blockX + 1, blockY    )) * 0.5;
    vec2 mvU4 = vec2(loadMVRaw(blockX,     blockY - 1)) * 0.5;
    vec2 mvD4 = vec2(loadMVRaw(blockX,     blockY + 1)) * 0.5;
    vec2 dL4 = mvC4 - mvL4;
    vec2 dR4 = mvC4 - mvR4;
    vec2 dU4 = mvC4 - mvU4;
    vec2 dD4 = mvC4 - mvD4;
    float mvGradSqMax = max(max(dot(dL4, dL4), dot(dR4, dR4)),
                            max(dot(dU4, dU4), dot(dD4, dD4)));

    vec3 prevAtPP    = fetchPrevRGB(int(px), int(py));
    vec3 crossfadeNoMv = mix(prevAtPP, sameCurr, tF);
    float edgeFade   = 0.85 * smoothstep(p.edgeMvThreshold,
                                         p.edgeMvThreshold * p.edgeMvThreshold,
                                         mvGradSqMax);
    result = mix(result, crossfadeNoMv, edgeFade);

    // §J.3.e.2.i.15 (v1.4.80) — Temporal coherence fade.
    //
    // 觀察：v1.4.74 spatial gradient-fade (above) 只看「同一幀內 4-neighbor MV
    // 突變」當 occlusion proxy.  使用者目測「mosaic 大幅減少但仍殘留」— 仍
    // 殘留是因為某些 block 在 spatial 上同 neighbor 一致 (MV gradient 低)
    // 但實際是 disocclusion / 新出現物體 boundary，spatial 抓不到.
    //
    // v1.4.80 加 temporal trigger：比較 same block 在當前幀 vs 上一幀的
    // forward MV.  正常移動 motion 連續變化幅度小 (|Δmv_t| < 1px / frame);
    // 物體剛進畫面 / motion 突變 / occlusion 等 boundary 區，|Δmv_t| 變
    // 大 (> 2px). 在這些 block 加額外 fade 朝 crossfadeNoMv (= 同 spatial
    // fade 的 fade target,「no-MV 時間插值」soft ghost 無 mosaic).
    //
    // 兩個 fade 互補 (spatial + temporal)，max 都不到 1.0 所以乾淨 block
    // 仍保留大部分 warp 結果. 因為都 fade 到同一 crossfadeNoMv target，
    // 視覺上不會「閃」(target 一致, 只是 alpha 不同).
    //
    // smoothstep(2, 8, tempDistSq) ramp:
    //   |Δmv_t|² < 2  (|Δmv| < 1.4 px / frame)   → α=0   (no fade)
    //   |Δmv_t|² > 8  (|Δmv| > 2.83 px / frame)  → α=0.7 (70% crossfade)
    //   between                                   → smooth
    // 0.7 max < 0.85 (spatial)，因為 temporal 是「proxy of a proxy」，較
    // 寬鬆避免靜止物體 stutter 觸發 fade.
    //
    // 0 dispatch / 0 new buffer (m_FrucPrevMvBuf 已配置且 ME shader 已用
    // 它當 temporal predictor; warp 只多 1 個 binding 指向同 buffer).
    // hasTemporalMv=0 時 (e.g. 第一幀 prev MV 還沒 populate) 跳過此 fade.
    if (p.hasTemporalMv != 0u) {
        // mv 此時是 +motion_direction (line ~1845 `mv = -mv;` 已 flip).
        // samplePrevMV 回傳 stored convention (= -motion_direction), 要再
        // flip 才能跟 mv 比.
        vec2 mvPrevFrame = -samplePrevMV(pp);  // → +motion_direction
        vec2 tempDiff    = mv - mvPrevFrame;
        float tempDistSq = dot(tempDiff, tempDiff);
        float tempFade   = 0.7 * smoothstep(2.0, 8.0, tempDistSq);
        result = mix(result, crossfadeNoMv, tempFade);
    }

    // §J.3.e.2.i.17 (v1.4.82) — True bidirectional occlusion-mask fade.
    //
    // 對比 v1.4.80 temporal (跨幀 MV 變化) — 此處比較 SAME-FRAME forward 跟
    // backward MV，直接抓 occlusion / disocclusion.  Forward (stored: -motion)
    // 跟 backward (stored: +motion) 一致時相加 ≈ 0; 不一致表示 ME 對該 block
    // 失敗 (typical at scene-edge / new-object reveal).
    //
    // `mv` 已是 +motion_direction (line ~1845 flip). sampleBwdMV 回傳 stored
    // = +motion_direction (no extra flip needed). Consistent: mv ≈ bwd.
    //
    // smoothstep(2, 12, occlusionDistSq) ramp:
    //   |fwd_flipped - bwd|² < 2  (≈1.4 px error)   → α=0   (full warp)
    //   |fwd_flipped - bwd|² > 12 (≈3.5 px error)   → α=0.85 (近全 crossfade)
    // 0.85 max ≥ spatial 0.85 + temporal 0.7 — occlusion 是最精確 detector,
    // 觸發時 fade 該 dominant.
    if (p.hasBackwardMv != 0u) {
        vec2 bwdMV = sampleBwdMV(pp);
        vec2 occlDiff = mv - bwdMV;
        float occlDistSq = dot(occlDiff, occlDiff);
        float occlFade = 0.85 * smoothstep(2.0, 12.0, occlDistSq);
        result = mix(result, crossfadeNoMv, occlFade);
    }

    storeInterp(int(px), int(py), result);
}
)GLSL";

bool PlVkRenderer::initFrucNv12RgbResources(uint32_t width, uint32_t height)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c init: enter (W=%u H=%u ready=%d disabled=%d ncnn=%d)",
                width, height, (int)m_FrucNv12RgbReady, (int)m_FrucNv12RgbDisabled,
                (int)m_NcnnExternalReady);
    if (m_FrucNv12RgbReady || m_FrucNv12RgbDisabled) return m_FrucNv12RgbReady;
    if (!m_NcnnExternalReady) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: ncnn external mode not ready "
                    "(VIPLE_PLVK_NCNN_HANDOFF=1 must be set first)");
        m_FrucNv12RgbDisabled = true;
        return false;
    }

    // §REVIEW-1215 R062：初始化中途失敗要讓 destroy 回收已寫進成員的 Vulkan 物件並保持停用。
    auto failInit = [&]() -> bool {
        m_FrucNv12RgbDisabled = true;
        destroyFrucNv12RgbResources();
        m_FrucNv12RgbDisabled = true;
        return false;
    };

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c init: A1 — calling ncnn::get_gpu_device(0)");
    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(0);
    if (!vkdev) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: ncnn::get_gpu_device(0) returned null");
        return failInit();
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c init: A2 — vkdev=%p, vkdevice=%p",
                (void*)vkdev, (void*)vkdev->vkdevice());

    ncnn::Option opt;
    opt.use_vulkan_compute  = true;
    opt.use_fp16_packed     = false;
    opt.use_fp16_storage    = false;
    opt.use_fp16_arithmetic = false;
    opt.use_int8_storage    = false;
    opt.use_int8_arithmetic = false;
    opt.use_packing_layout  = false;
    opt.use_shader_pack8    = false;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c init: A3 — calling ncnn::compile_spirv_module");
    std::vector<uint32_t> spirv;
    int rc = ncnn::compile_spirv_module(kNv12RgbShaderGlsl, opt, spirv);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c init: A4 — compile_spirv_module rc=%d spv_size=%zu",
                rc, spirv.size());
    if (rc != 0 || spirv.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: compile_spirv_module failed rc=%d size=%zu",
                    rc, spirv.size());
        return failInit();
    }

    // Build VkPipeline directly via raw Vulkan — ncnn::Pipeline::create()
    // crashes inside SPIR-V reflection when the shader doesn't follow
    // ncnn-Mat binding semantics (verified empirically with this 3-binding
    // shader at v1.3.75).  We have the SPIR-V bytecode; the rest is plain
    // Vulkan: shader module → descriptor set layout → pipeline layout →
    // compute pipeline.

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c init: A5 — raw Vulkan pipeline build");

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    auto pfnCreateShaderModule = (PFN_vkCreateShaderModule)getDevProc("vkCreateShaderModule");
    auto pfnCreateDescriptorSetLayout = (PFN_vkCreateDescriptorSetLayout)getDevProc("vkCreateDescriptorSetLayout");
    auto pfnCreatePipelineLayout = (PFN_vkCreatePipelineLayout)getDevProc("vkCreatePipelineLayout");
    auto pfnCreateComputePipelines = (PFN_vkCreateComputePipelines)getDevProc("vkCreateComputePipelines");
    if (!pfnCreateShaderModule || !pfnCreateDescriptorSetLayout || !pfnCreatePipelineLayout
        || !pfnCreateComputePipelines) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: raw Vulkan PFN load failed");
        return failInit();
    }

    VkShaderModuleCreateInfo smCi = {};
    smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smCi.codeSize = spirv.size() * sizeof(uint32_t);
    smCi.pCode = spirv.data();
    VkShaderModule shaderMod = VK_NULL_HANDLE;
    if (pfnCreateShaderModule(m_Vulkan->device, &smCi, nullptr, &shaderMod) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: vkCreateShaderModule failed");
        return failInit();
    }
    m_FrucNv12RgbVkShader = shaderMod;

    VkDescriptorSetLayoutBinding dslBindings[3] = {};
    for (int i = 0; i < 3; i++) {
        dslBindings[i].binding = (uint32_t)i;
        dslBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        dslBindings[i].descriptorCount = 1;
        dslBindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslCi = {};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = 3;
    dslCi.pBindings = dslBindings;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (pfnCreateDescriptorSetLayout(m_Vulkan->device, &dslCi, nullptr, &dsl) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: vkCreateDescriptorSetLayout failed");
        return failInit();
    }
    m_FrucNv12RgbVkDsl = dsl;

    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.offset = 0;
    pcRange.size = sizeof(int) * 2;  // w, h

    VkPipelineLayoutCreateInfo plCi = {};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &dsl;
    plCi.pushConstantRangeCount = 1;
    plCi.pPushConstantRanges = &pcRange;
    VkPipelineLayout pipeLay = VK_NULL_HANDLE;
    if (pfnCreatePipelineLayout(m_Vulkan->device, &plCi, nullptr, &pipeLay) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: vkCreatePipelineLayout failed");
        return failInit();
    }
    m_FrucNv12RgbVkPipeLay = pipeLay;

    VkComputePipelineCreateInfo cpCi = {};
    cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpCi.stage.module = shaderMod;
    cpCi.stage.pName = "main";
    cpCi.layout = pipeLay;
    VkPipeline pipe = VK_NULL_HANDLE;
    if (pfnCreateComputePipelines(m_Vulkan->device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipe)
        != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c init: vkCreateComputePipelines failed");
        return failInit();
    }
    m_FrucNv12RgbVkPipeline = pipe;
    m_FrucNv12RgbWidth = width;
    m_FrucNv12RgbHeight = height;

    // §J.3.e.2.c2 — allocate dispatch resources: 3 device-local storage buffers
    // (bufY, bufUV, bufRGB), 1 host-visible readback buffer, descriptor pool +
    // descriptor set bound once, command pool + buffer + fence.
    auto pfnCreateBuffer = (PFN_vkCreateBuffer)getDevProc("vkCreateBuffer");
    auto pfnGetBufferMemoryRequirements = (PFN_vkGetBufferMemoryRequirements)getDevProc("vkGetBufferMemoryRequirements");
    auto pfnAllocateMemory = (PFN_vkAllocateMemory)getDevProc("vkAllocateMemory");
    auto pfnBindBufferMemory = (PFN_vkBindBufferMemory)getDevProc("vkBindBufferMemory");
    auto pfnCreateDescriptorPool = (PFN_vkCreateDescriptorPool)getDevProc("vkCreateDescriptorPool");
    auto pfnAllocateDescriptorSets = (PFN_vkAllocateDescriptorSets)getDevProc("vkAllocateDescriptorSets");
    auto pfnUpdateDescriptorSets = (PFN_vkUpdateDescriptorSets)getDevProc("vkUpdateDescriptorSets");
    auto pfnCreateCommandPool = (PFN_vkCreateCommandPool)getDevProc("vkCreateCommandPool");
    auto pfnAllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)getDevProc("vkAllocateCommandBuffers");
    auto pfnCreateFence = (PFN_vkCreateFence)getDevProc("vkCreateFence");
    auto pfnDestroyBuffer = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
    auto pfnFreeMemory = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");
    auto pfnGetPhysProps = (PFN_vkGetPhysicalDeviceMemoryProperties)
        m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateBuffer || !pfnGetBufferMemoryRequirements || !pfnAllocateMemory
        || !pfnBindBufferMemory || !pfnCreateDescriptorPool || !pfnAllocateDescriptorSets
        || !pfnUpdateDescriptorSets || !pfnCreateCommandPool || !pfnAllocateCommandBuffers
        || !pfnCreateFence || !pfnDestroyBuffer || !pfnFreeMemory || !pfnGetPhysProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: missing dispatch PFNs");
        return failInit();
    }

    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPhysProps(m_Vulkan->phys_device, &memProps);

    auto findMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags wantFlags) -> uint32_t {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & wantFlags) == wantFlags) {
                return i;
            }
        }
        return UINT32_MAX;
    };

    auto createBuffer = [&](VkDeviceSize size, VkBufferUsageFlags usage,
                             VkMemoryPropertyFlags memFlags,
                             VkBuffer& outBuf, VkDeviceMemory& outMem) -> bool {
        // §REVIEW-1215 R062：lambda 內任何一步失敗都要先釋放自己建好的 buffer／memory，避免殘留 local handle。
        outBuf = VK_NULL_HANDLE;
        outMem = VK_NULL_HANDLE;
        auto cleanup = [&]() {
            if (outBuf && pfnDestroyBuffer) pfnDestroyBuffer(m_Vulkan->device, outBuf, nullptr);
            if (outMem && pfnFreeMemory)    pfnFreeMemory(m_Vulkan->device, outMem, nullptr);
            outBuf = VK_NULL_HANDLE;
            outMem = VK_NULL_HANDLE;
        };
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Vulkan->device, &bci, nullptr, &outBuf) != VK_SUCCESS) {
            outBuf = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements memReq = {};
        pfnGetBufferMemoryRequirements(m_Vulkan->device, outBuf, &memReq);
        uint32_t mti = findMemType(memReq.memoryTypeBits, memFlags);
        if (mti == UINT32_MAX) { cleanup(); return false; }
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = memReq.size;
        mai.memoryTypeIndex = mti;
        if (pfnAllocateMemory(m_Vulkan->device, &mai, nullptr, &outMem) != VK_SUCCESS) {
            outMem = VK_NULL_HANDLE;
            cleanup();
            return false;
        }
        if (pfnBindBufferMemory(m_Vulkan->device, outBuf, outMem, 0) != VK_SUCCESS) {
            cleanup();
            return false;
        }
        return true;
    };

    const VkDeviceSize sizeY   = (VkDeviceSize)width * height;
    const VkDeviceSize sizeUV  = (VkDeviceSize)width * height / 2;
    const VkDeviceSize sizeRGB = (VkDeviceSize)width * height * 3 * sizeof(float);
    VkBuffer bufY = VK_NULL_HANDLE, bufUV = VK_NULL_HANDLE, bufRGB = VK_NULL_HANDLE, hostBuf = VK_NULL_HANDLE;
    VkDeviceMemory bufYMem = VK_NULL_HANDLE, bufUVMem = VK_NULL_HANDLE, bufRGBMem = VK_NULL_HANDLE, hostBufMem = VK_NULL_HANDLE;

    // §REVIEW-1215 R062：每成功一個就寫進成員，之後失敗由 failInit 的 destroy 回收前幾個。
    if (!createBuffer(sizeY, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, bufY, bufYMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: buffer/memory allocation failed");
        return failInit();
    }
    m_FrucNv12RgbBufY = bufY; m_FrucNv12RgbBufYMem = bufYMem;
    if (!createBuffer(sizeUV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, bufUV, bufUVMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: buffer/memory allocation failed");
        return failInit();
    }
    m_FrucNv12RgbBufUV = bufUV; m_FrucNv12RgbBufUVMem = bufUVMem;
    if (!createBuffer(sizeRGB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, bufRGB, bufRGBMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: buffer/memory allocation failed");
        return failInit();
    }
    m_FrucNv12RgbBufRGB = bufRGB; m_FrucNv12RgbBufRGBMem = bufRGBMem;
    if (!createBuffer(/*3 floats*/ 12, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      hostBuf, hostBufMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: buffer/memory allocation failed");
        return failInit();
    }
    m_FrucNv12RgbHostBuf = hostBuf; m_FrucNv12RgbHostBufMem = hostBufMem;

    // Descriptor pool + set, bind 3 buffers once.
    VkDescriptorPoolSize poolSize = {};
    poolSize.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    poolSize.descriptorCount = 3;
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = 1;
    dpCi.poolSizeCount = 1;
    dpCi.pPoolSizes = &poolSize;
    VkDescriptorPool dPool = VK_NULL_HANDLE;
    if (pfnCreateDescriptorPool(m_Vulkan->device, &dpCi, nullptr, &dPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: vkCreateDescriptorPool failed");
        return failInit();
    }
    m_FrucNv12RgbDescPool = dPool;

    VkDescriptorSetAllocateInfo dsAlloc = {};
    dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAlloc.descriptorPool = dPool;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts = &dsl;
    VkDescriptorSet dSet = VK_NULL_HANDLE;
    if (pfnAllocateDescriptorSets(m_Vulkan->device, &dsAlloc, &dSet) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: vkAllocateDescriptorSets failed");
        return failInit();
    }
    m_FrucNv12RgbDescSet = dSet;

    VkDescriptorBufferInfo dbi[3] = {};
    dbi[0].buffer = bufY;   dbi[0].offset = 0; dbi[0].range = VK_WHOLE_SIZE;
    dbi[1].buffer = bufUV;  dbi[1].offset = 0; dbi[1].range = VK_WHOLE_SIZE;
    dbi[2].buffer = bufRGB; dbi[2].offset = 0; dbi[2].range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet writes[3] = {};
    for (int i = 0; i < 3; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = dSet;
        writes[i].dstBinding = (uint32_t)i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &dbi[i];
    }
    pfnUpdateDescriptorSets(m_Vulkan->device, 3, writes, 0, nullptr);

    // Command pool on compute queue family + cmd buffer + fence.
    VkCommandPoolCreateInfo cpCi2 = {};
    cpCi2.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpCi2.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpCi2.queueFamilyIndex = m_Vulkan->queue_compute.index;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    if (pfnCreateCommandPool(m_Vulkan->device, &cpCi2, nullptr, &cmdPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: vkCreateCommandPool failed");
        return failInit();
    }
    m_FrucNv12RgbCmdPool = cmdPool;

    VkCommandBufferAllocateInfo cbAlloc = {};
    cbAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAlloc.commandPool = cmdPool;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (pfnAllocateCommandBuffers(m_Vulkan->device, &cbAlloc, &cb) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: vkAllocateCommandBuffers failed");
        return failInit();
    }
    m_FrucNv12RgbCmdBuf = cb;

    VkFenceCreateInfo fenceCi2 = {};
    fenceCi2.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (pfnCreateFence(m_Vulkan->device, &fenceCi2, nullptr, &fence) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 init: vkCreateFence failed");
        return failInit();
    }
    m_FrucNv12RgbFence = fence;

    m_FrucNv12RgbReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c init: shader compiled (spv=%zu bytes), "
                "raw VkPipeline=%p (DSL=%p PL=%p ShaderMod=%p), target %ux%u, "
                "bufY/UV/RGB sizes %llu/%llu/%llu bytes",
                spirv.size() * sizeof(uint32_t),
                (void*)pipe, (void*)dsl, (void*)pipeLay, (void*)shaderMod, width, height,
                (unsigned long long)sizeY, (unsigned long long)sizeUV, (unsigned long long)sizeRGB);

    // §J.3.e.2.h.c — opt-in init of Generic FRUC compute resources
    // (3 pipelines + 5 buffers + descriptor sets).  Gated behind
    // VIPLE_VK_FRUC_GENERIC=1.  Init alone doesn't enable per-frame
    // dispatch — that wires up in §J.3.e.2.h.d.  This is just the
    // structural smoke test: pipeline builds, descriptor sets bind,
    // resources allocated.
    if (qEnvironmentVariableIntValue("VIPLE_VK_FRUC_GENERIC") != 0) {
        if (!initFrucGenericResources(width, height)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: opt-in FRUC compute init "
                        "failed (m_FrucGenericDisabled=%d) — non-fatal",
                        (int)m_FrucGenericDisabled);
        } else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: opt-in FRUC compute READY — "
                        "next sub-phase (h.d) will wire per-frame dispatch + double-present");
            // §REVIEW-1215 R062：DEVICE_LOCAL 記憶體初始內容未定義；prevRGB／prevMv 已在
            // initFrucGenericResources 以 vkCmdFillBuffer 清零，不再依賴錯誤的 zeroed 假設。
            // One-shot smoke dispatch: only checks the dispatch chain submits + completes.
            if (!runFrucGenericComputePass(width, height)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: smoke dispatch FAILED");
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: smoke dispatch PASS — "
                            "3 compute stages + 2 copies submitted and fence-waited cleanly");
            }
        }
    }

    return true;
}

void PlVkRenderer::destroyFrucNv12RgbResources()
{
    if (!m_PlVkInstance || !m_Vulkan) return;
    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    auto pfnDestroyPipeline = (PFN_vkDestroyPipeline)getDevProc("vkDestroyPipeline");
    auto pfnDestroyPipelineLayout = (PFN_vkDestroyPipelineLayout)getDevProc("vkDestroyPipelineLayout");
    auto pfnDestroyDescriptorSetLayout = (PFN_vkDestroyDescriptorSetLayout)getDevProc("vkDestroyDescriptorSetLayout");
    auto pfnDestroyShaderModule = (PFN_vkDestroyShaderModule)getDevProc("vkDestroyShaderModule");
    auto pfnDestroyDescriptorPool = (PFN_vkDestroyDescriptorPool)getDevProc("vkDestroyDescriptorPool");
    auto pfnDestroyCommandPool = (PFN_vkDestroyCommandPool)getDevProc("vkDestroyCommandPool");
    auto pfnDestroyFence = (PFN_vkDestroyFence)getDevProc("vkDestroyFence");
    auto pfnDestroyBuffer = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
    auto pfnFreeMemory = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");
    auto pfnDeviceWait = (PFN_vkDeviceWaitIdle)getDevProc("vkDeviceWaitIdle");

    // Wait for any pending dispatch on the device before destroying its resources.
    if (pfnDeviceWait) pfnDeviceWait(m_Vulkan->device);

    if (m_FrucNv12RgbFence && pfnDestroyFence) {
        pfnDestroyFence(m_Vulkan->device, (VkFence)m_FrucNv12RgbFence, nullptr);
    }
    if (m_FrucNv12RgbCmdPool && pfnDestroyCommandPool) {
        // Frees the command buffer too.
        pfnDestroyCommandPool(m_Vulkan->device, (VkCommandPool)m_FrucNv12RgbCmdPool, nullptr);
    }
    if (m_FrucNv12RgbDescPool && pfnDestroyDescriptorPool) {
        // Frees the descriptor set too.
        pfnDestroyDescriptorPool(m_Vulkan->device, (VkDescriptorPool)m_FrucNv12RgbDescPool, nullptr);
    }
    auto destroyBuf = [&](void*& buf, void*& mem) {
        if (buf && pfnDestroyBuffer) pfnDestroyBuffer(m_Vulkan->device, (VkBuffer)buf, nullptr);
        if (mem && pfnFreeMemory)    pfnFreeMemory(m_Vulkan->device, (VkDeviceMemory)mem, nullptr);
        buf = nullptr; mem = nullptr;
    };
    destroyBuf(m_FrucNv12RgbBufY,    m_FrucNv12RgbBufYMem);
    destroyBuf(m_FrucNv12RgbBufUV,   m_FrucNv12RgbBufUVMem);
    destroyBuf(m_FrucNv12RgbBufRGB,  m_FrucNv12RgbBufRGBMem);
    destroyBuf(m_FrucNv12RgbHostBuf, m_FrucNv12RgbHostBufMem);

    if (m_FrucNv12RgbVkPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_Vulkan->device, (VkPipeline)m_FrucNv12RgbVkPipeline, nullptr);
    }
    if (m_FrucNv12RgbVkPipeLay && pfnDestroyPipelineLayout) {
        pfnDestroyPipelineLayout(m_Vulkan->device, (VkPipelineLayout)m_FrucNv12RgbVkPipeLay, nullptr);
    }
    if (m_FrucNv12RgbVkDsl && pfnDestroyDescriptorSetLayout) {
        pfnDestroyDescriptorSetLayout(m_Vulkan->device, (VkDescriptorSetLayout)m_FrucNv12RgbVkDsl, nullptr);
    }
    if (m_FrucNv12RgbVkShader && pfnDestroyShaderModule) {
        pfnDestroyShaderModule(m_Vulkan->device, (VkShaderModule)m_FrucNv12RgbVkShader, nullptr);
    }
    m_FrucNv12RgbFence = nullptr;
    m_FrucNv12RgbCmdPool = nullptr;
    m_FrucNv12RgbCmdBuf = nullptr;
    m_FrucNv12RgbDescPool = nullptr;
    m_FrucNv12RgbDescSet = nullptr;
    m_FrucNv12RgbVkPipeline = nullptr;
    m_FrucNv12RgbVkPipeLay  = nullptr;
    m_FrucNv12RgbVkDsl      = nullptr;
    m_FrucNv12RgbVkShader   = nullptr;
    m_FrucNv12RgbReady = false;
    m_FrucNv12RgbWidth = 0;
    m_FrucNv12RgbHeight = 0;
}

bool PlVkRenderer::initFrucRgbImgResources()
{
    if (m_FrucRgbImgReady || m_FrucRgbImgDisabled) return m_FrucRgbImgReady;
    if (!m_FrucNv12RgbReady) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.d init: §J.3.e.2.c (forward path) must be ready first");
        m_FrucRgbImgDisabled = true;
        return false;
    }

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };

    auto pfnCreateShaderModule = (PFN_vkCreateShaderModule)getDevProc("vkCreateShaderModule");
    auto pfnCreateDSL = (PFN_vkCreateDescriptorSetLayout)getDevProc("vkCreateDescriptorSetLayout");
    auto pfnCreatePL = (PFN_vkCreatePipelineLayout)getDevProc("vkCreatePipelineLayout");
    auto pfnCreatePipe = (PFN_vkCreateComputePipelines)getDevProc("vkCreateComputePipelines");
    auto pfnCreateImage = (PFN_vkCreateImage)getDevProc("vkCreateImage");
    auto pfnGetImageMemReq = (PFN_vkGetImageMemoryRequirements)getDevProc("vkGetImageMemoryRequirements");
    auto pfnAllocMem = (PFN_vkAllocateMemory)getDevProc("vkAllocateMemory");
    auto pfnBindImgMem = (PFN_vkBindImageMemory)getDevProc("vkBindImageMemory");
    auto pfnCreateImageView = (PFN_vkCreateImageView)getDevProc("vkCreateImageView");
    auto pfnCreateBuffer = (PFN_vkCreateBuffer)getDevProc("vkCreateBuffer");
    auto pfnGetBufMemReq = (PFN_vkGetBufferMemoryRequirements)getDevProc("vkGetBufferMemoryRequirements");
    auto pfnBindBufMem = (PFN_vkBindBufferMemory)getDevProc("vkBindBufferMemory");
    auto pfnCreateDPool = (PFN_vkCreateDescriptorPool)getDevProc("vkCreateDescriptorPool");
    auto pfnAllocDS = (PFN_vkAllocateDescriptorSets)getDevProc("vkAllocateDescriptorSets");
    auto pfnUpdateDS = (PFN_vkUpdateDescriptorSets)getDevProc("vkUpdateDescriptorSets");
    auto pfnGetPhysProps = (PFN_vkGetPhysicalDeviceMemoryProperties)
        m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, "vkGetPhysicalDeviceMemoryProperties");

    if (!pfnCreateShaderModule || !pfnCreateDSL || !pfnCreatePL || !pfnCreatePipe
        || !pfnCreateImage || !pfnGetImageMemReq || !pfnAllocMem || !pfnBindImgMem
        || !pfnCreateImageView || !pfnCreateBuffer || !pfnGetBufMemReq || !pfnBindBufMem
        || !pfnCreateDPool || !pfnAllocDS || !pfnUpdateDS || !pfnGetPhysProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.d init: missing PFN");
        m_FrucRgbImgDisabled = true;
        return false;
    }

    // 1. Compile reverse shader
    ncnn::Option opt;
    opt.use_vulkan_compute = true;
    opt.use_fp16_packed = false; opt.use_fp16_storage = false; opt.use_fp16_arithmetic = false;
    opt.use_int8_storage = false; opt.use_int8_arithmetic = false;
    opt.use_packing_layout = false; opt.use_shader_pack8 = false;
    std::vector<uint32_t> spirv;
    int rc = ncnn::compile_spirv_module(kRgbImgShaderGlsl, opt, spirv);
    if (rc != 0 || spirv.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.d init: compile_spirv_module rc=%d size=%zu", rc, spirv.size());
        m_FrucRgbImgDisabled = true;
        return false;
    }

    VkShaderModuleCreateInfo smCi = {};
    smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smCi.codeSize = spirv.size() * sizeof(uint32_t);
    smCi.pCode = spirv.data();
    VkShaderModule shaderMod = VK_NULL_HANDLE;
    if (pfnCreateShaderModule(m_Vulkan->device, &smCi, nullptr, &shaderMod) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }
    m_FrucRgbImgVkShader = shaderMod;

    // 2. Descriptor set layout: binding 0 = SSBO (rgbIn), binding 1 = STORAGE_IMAGE (outImg)
    VkDescriptorSetLayoutBinding dslB[2] = {};
    dslB[0].binding = 0; dslB[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    dslB[0].descriptorCount = 1; dslB[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    dslB[1].binding = 1; dslB[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    dslB[1].descriptorCount = 1; dslB[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslCi = {};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = 2; dslCi.pBindings = dslB;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (pfnCreateDSL(m_Vulkan->device, &dslCi, nullptr, &dsl) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }
    m_FrucRgbImgVkDsl = dsl;

    // 3. Pipeline layout (push constants W, H)
    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.size = sizeof(int) * 2;
    VkPipelineLayoutCreateInfo plCi = {};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1; plCi.pSetLayouts = &dsl;
    plCi.pushConstantRangeCount = 1; plCi.pPushConstantRanges = &pcRange;
    VkPipelineLayout pipeLay = VK_NULL_HANDLE;
    if (pfnCreatePL(m_Vulkan->device, &plCi, nullptr, &pipeLay) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }
    m_FrucRgbImgVkPipeLay = pipeLay;

    // 4. Compute pipeline
    VkComputePipelineCreateInfo cpCi = {};
    cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpCi.stage.module = shaderMod;
    cpCi.stage.pName = "main";
    cpCi.layout = pipeLay;
    VkPipeline pipe = VK_NULL_HANDLE;
    if (pfnCreatePipe(m_Vulkan->device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipe) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }
    m_FrucRgbImgVkPipeline = pipe;

    // §J.3.e.2.g.C — allocate FRUC_RGB_IMG_RING (=2) VkImages + memory +
    // image views.  Each ring slot is a separate destination for the
    // reverse compute shader; libplacebo samples slot N while we write
    // slot N+1.  No cross-frame timeline sem needed (replaces v1.3.83's
    // m_FrucOverrideHoldSem mechanism that proved unreliable in
    // §J.3.e.2.f benchmark).
    VkPhysicalDeviceMemoryProperties mp = {};
    pfnGetPhysProps(m_Vulkan->phys_device, &mp);
    for (uint32_t ri = 0; ri < FRUC_RGB_IMG_RING; ri++) {
        m_FrucRgbImgFirstUseTracked[ri] = false;  // §REVIEW-1103：新 image 從 UNDEFINED 開始
        VkImageCreateInfo iCi = {};
        iCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        iCi.imageType = VK_IMAGE_TYPE_2D;
        iCi.format = VK_FORMAT_R8G8B8A8_UNORM;
        iCi.extent = {m_FrucNv12RgbWidth, m_FrucNv12RgbHeight, 1};
        iCi.mipLevels = 1; iCi.arrayLayers = 1;
        iCi.samples = VK_SAMPLE_COUNT_1_BIT;
        iCi.tiling = VK_IMAGE_TILING_OPTIMAL;
        iCi.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                  | VK_IMAGE_USAGE_SAMPLED_BIT;
        // §REVIEW-1215 R062：compute 與 graphics 不同 family 時 ring image 用 CONCURRENT 建立（含兩個 family），
        // 避免 compute 寫入後交給 libplacebo graphics queue 取樣缺少 ownership 轉移。
        uint32_t ringQueueFamilies[2] = {
            (uint32_t)m_Vulkan->queue_graphics.index,
            (uint32_t)m_Vulkan->queue_compute.index,
        };
        if (m_Vulkan->queue_compute.index != m_Vulkan->queue_graphics.index) {
            iCi.sharingMode = VK_SHARING_MODE_CONCURRENT;
            iCi.queueFamilyIndexCount = 2;
            iCi.pQueueFamilyIndices = ringQueueFamilies;
        } else {
            iCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        iCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img = VK_NULL_HANDLE;
        if (pfnCreateImage(m_Vulkan->device, &iCi, nullptr, &img) != VK_SUCCESS) {
            m_FrucRgbImgDisabled = true; return false;
        }
        m_FrucRgbImgImage[ri] = img;

        VkMemoryRequirements imgReq = {};
        pfnGetImageMemReq(m_Vulkan->device, img, &imgReq);
        uint32_t imgMti = UINT32_MAX;
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            if ((imgReq.memoryTypeBits & (1u << i))
                && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                imgMti = i; break;
            }
        }
        if (imgMti == UINT32_MAX) { m_FrucRgbImgDisabled = true; return false; }

        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = imgReq.size;
        mai.memoryTypeIndex = imgMti;
        VkDeviceMemory imgMem = VK_NULL_HANDLE;
        if (pfnAllocMem(m_Vulkan->device, &mai, nullptr, &imgMem) != VK_SUCCESS) {
            m_FrucRgbImgDisabled = true; return false;
        }
        m_FrucRgbImgImageMem[ri] = imgMem;
        if (pfnBindImgMem(m_Vulkan->device, img, imgMem, 0) != VK_SUCCESS) {
            m_FrucRgbImgDisabled = true; return false;
        }

        // Image view (RGBA8 COLOR aspect)
        VkImageViewCreateInfo ivCi = {};
        ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivCi.image = img;
        ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivCi.format = VK_FORMAT_R8G8B8A8_UNORM;
        ivCi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivCi.subresourceRange.levelCount = 1;
        ivCi.subresourceRange.layerCount = 1;
        VkImageView iv = VK_NULL_HANDLE;
        if (pfnCreateImageView(m_Vulkan->device, &ivCi, nullptr, &iv) != VK_SUCCESS) {
            m_FrucRgbImgDisabled = true; return false;
        }
        m_FrucRgbImgImageView[ri] = iv;
    }

    // 7. 4-byte readback host buffer (RGBA8 center pixel)
    VkBufferCreateInfo hbCi = {};
    hbCi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    hbCi.size = 4;
    hbCi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    hbCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer hostBuf = VK_NULL_HANDLE;
    if (pfnCreateBuffer(m_Vulkan->device, &hbCi, nullptr, &hostBuf) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }
    m_FrucRgbImgHostBuf = hostBuf;

    VkMemoryRequirements hbReq = {};
    pfnGetBufMemReq(m_Vulkan->device, hostBuf, &hbReq);
    uint32_t hbMti = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((hbReq.memoryTypeBits & (1u << i))
            && (mp.memoryTypes[i].propertyFlags
                & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            hbMti = i; break;
        }
    }
    if (hbMti == UINT32_MAX) { m_FrucRgbImgDisabled = true; return false; }

    VkMemoryAllocateInfo hmai = {};
    hmai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    hmai.allocationSize = hbReq.size;
    hmai.memoryTypeIndex = hbMti;
    VkDeviceMemory hbMem = VK_NULL_HANDLE;
    if (pfnAllocMem(m_Vulkan->device, &hmai, nullptr, &hbMem) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }
    m_FrucRgbImgHostBufMem = hbMem;
    if (pfnBindBufMem(m_Vulkan->device, hostBuf, hbMem, 0) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }

    // 8. Descriptor pool + RING descriptor sets (one per ring slot).
    //    Each set binds the SAME bufRGB (input) but a DIFFERENT image
    //    view (its own ring slot's storage image).
    VkDescriptorPoolSize ps[2] = {};
    ps[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; ps[0].descriptorCount = FRUC_RGB_IMG_RING;
    ps[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;  ps[1].descriptorCount = FRUC_RGB_IMG_RING;
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = FRUC_RGB_IMG_RING;
    dpCi.poolSizeCount = 2; dpCi.pPoolSizes = ps;
    VkDescriptorPool dPool = VK_NULL_HANDLE;
    if (pfnCreateDPool(m_Vulkan->device, &dpCi, nullptr, &dPool) != VK_SUCCESS) {
        m_FrucRgbImgDisabled = true; return false;
    }
    m_FrucRgbImgDescPool = dPool;

    for (uint32_t ri = 0; ri < FRUC_RGB_IMG_RING; ri++) {
        VkDescriptorSetAllocateInfo dsai = {};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = dPool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
        VkDescriptorSet dSet = VK_NULL_HANDLE;
        if (pfnAllocDS(m_Vulkan->device, &dsai, &dSet) != VK_SUCCESS) {
            m_FrucRgbImgDisabled = true; return false;
        }
        m_FrucRgbImgDescSet[ri] = dSet;

        VkDescriptorBufferInfo dbi = {};
        dbi.buffer = (VkBuffer)m_FrucNv12RgbBufRGB; dbi.offset = 0; dbi.range = VK_WHOLE_SIZE;
        VkDescriptorImageInfo dii = {};
        dii.imageView = (VkImageView)m_FrucRgbImgImageView[ri];
        dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet w[2] = {};
        w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].dstSet = dSet; w[0].dstBinding = 0; w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[0].pBufferInfo = &dbi;
        w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[1].dstSet = dSet; w[1].dstBinding = 1; w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w[1].pImageInfo = &dii;
        pfnUpdateDS(m_Vulkan->device, 2, w, 0, nullptr);
    }

    m_FrucRgbImgReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.d init: reverse pipeline ready (spv=%zu bytes), "
                "ring x%u VkImages (RGBA8_UNORM %ux%u, GENERAL layout, STORAGE|SAMPLED|TRANSFER_SRC) "
                "— §J.3.e.2.g.C disposable-wrap pattern",
                spirv.size() * sizeof(uint32_t),
                (unsigned)FRUC_RGB_IMG_RING, m_FrucNv12RgbWidth, m_FrucNv12RgbHeight);

    // §J.3.e.2.e1a + g.C — wrap each ring slot's VkImage as a long-lived
    // pl_tex.  We keep the wraps for the renderer's lifetime instead of
    // wrapping/unwrapping per frame: pl_vulkan_wrap returns a small
    // struct that just references the VkImage, no GPU resources beyond
    // a host-side handle.  Rotating descriptor sets + render targets
    // by ring index gives us the disposability semantics needed to
    // bypass the §J.3.e.2.e1b hold/release timeline bug.
    bool anyWrapFailed = false;
    for (uint32_t ri = 0; ri < FRUC_RGB_IMG_RING; ri++) {
        pl_vulkan_wrap_params wrapParams = {};
        wrapParams.image  = (VkImage)m_FrucRgbImgImage[ri];
        wrapParams.width  = (int)m_FrucNv12RgbWidth;
        wrapParams.height = (int)m_FrucNv12RgbHeight;
        wrapParams.format = VK_FORMAT_R8G8B8A8_UNORM;
        wrapParams.usage  = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                          | VK_IMAGE_USAGE_SAMPLED_BIT;
        wrapParams.debug_tag = PL_DEBUG_TAG;
        pl_tex wrappedTex = pl_vulkan_wrap(m_Vulkan->gpu, &wrapParams);
        if (!wrappedTex) { anyWrapFailed = true; break; }
        m_FrucRgbImgPlTex[ri] = const_cast<void*>(static_cast<const void*>(wrappedTex));
    }
    pl_tex wrappedTex = m_FrucRgbImgPlTex[0] ? (pl_tex)m_FrucRgbImgPlTex[0] : nullptr;
    if (anyWrapFailed || !wrappedTex) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e1a: pl_vulkan_wrap failed on at least one "
                    "ring slot — render-path override (§J.3.e.2.e1b) won't be available");
        // Leave nulls; runtime checks bail out cleanly.
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e1a: pl_vulkan_wrap → pl_tex=%p "
                    "(ready for §J.3.e.2.e1b render path override)",
                    (const void*)wrappedTex);

        // §J.3.e.2.e1b — set up dedicated override resources: timeline
        // semaphore + cmd pool + cmd buf + fence.
        auto pfnCreateSem    = (PFN_vkCreateSemaphore)getDevProc("vkCreateSemaphore");
        auto pfnCreatePool   = (PFN_vkCreateCommandPool)getDevProc("vkCreateCommandPool");
        auto pfnAllocCB      = (PFN_vkAllocateCommandBuffers)getDevProc("vkAllocateCommandBuffers");
        auto pfnCreateFence2 = (PFN_vkCreateFence)getDevProc("vkCreateFence");
        auto pfnDestroySem   = (PFN_vkDestroySemaphore)getDevProc("vkDestroySemaphore");
        auto pfnDestroyPool  = (PFN_vkDestroyCommandPool)getDevProc("vkDestroyCommandPool");
        auto pfnDestroyFence = (PFN_vkDestroyFence)getDevProc("vkDestroyFence");
        if (pfnCreateSem && pfnCreatePool && pfnAllocCB && pfnCreateFence2
            && pfnDestroySem && pfnDestroyPool && pfnDestroyFence) {
            VkSemaphoreTypeCreateInfo tci = {};
            tci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            tci.initialValue = 0;
            VkSemaphoreCreateInfo sci = {};
            sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            sci.pNext = &tci;

            VkCommandPoolCreateInfo poolCi = {};
            poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            poolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolCi.queueFamilyIndex = m_Vulkan->queue_compute.index;

            VkCommandBufferAllocateInfo cbAi = {};
            cbAi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cbAi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cbAi.commandBufferCount = 1;

            VkFenceCreateInfo fci = {};
            fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

            // §REVIEW-1215 R062：每建立一個就寫入成員，任一步失敗時由 cleanupOverride 釋放已建好的 handle。
            auto cleanupOverride = [&]() {
                if (m_FrucOverridePhaseCFence && pfnDestroyFence)
                    pfnDestroyFence(m_Vulkan->device, (VkFence)m_FrucOverridePhaseCFence, nullptr);
                if (m_FrucOverrideFence && pfnDestroyFence)
                    pfnDestroyFence(m_Vulkan->device, (VkFence)m_FrucOverrideFence, nullptr);
                if (m_FrucOverrideCmdPool && pfnDestroyPool)
                    pfnDestroyPool(m_Vulkan->device, (VkCommandPool)m_FrucOverrideCmdPool, nullptr);
                if (m_FrucOverrideHoldSem && pfnDestroySem)
                    pfnDestroySem(m_Vulkan->device, (VkSemaphore)m_FrucOverrideHoldSem, nullptr);
                m_FrucOverridePhaseCFence = nullptr;
                m_FrucOverrideFence = nullptr;
                m_FrucOverrideCmdPool = nullptr;
                m_FrucOverrideCmdBuf = nullptr;
                m_FrucOverridePhaseCCmdBuf = nullptr;
                m_FrucOverrideHoldSem = nullptr;
                m_FrucOverrideReady = false;
            };

            VkSemaphore holdSem = VK_NULL_HANDLE;
            if (pfnCreateSem(m_Vulkan->device, &sci, nullptr, &holdSem) == VK_SUCCESS) {
                m_FrucOverrideHoldSem = holdSem;
            }
            VkCommandPool ovPool = VK_NULL_HANDLE;
            if (m_FrucOverrideHoldSem
                && pfnCreatePool(m_Vulkan->device, &poolCi, nullptr, &ovPool) == VK_SUCCESS) {
                m_FrucOverrideCmdPool = ovPool;
                cbAi.commandPool = ovPool;
            }
            VkCommandBuffer ovCb = VK_NULL_HANDLE;
            if (m_FrucOverrideCmdPool
                && pfnAllocCB(m_Vulkan->device, &cbAi, &ovCb) == VK_SUCCESS) {
                m_FrucOverrideCmdBuf = ovCb;
            }
            VkCommandBuffer phaseCCb = VK_NULL_HANDLE;
            if (m_FrucOverrideCmdBuf
                && pfnAllocCB(m_Vulkan->device, &cbAi, &phaseCCb) == VK_SUCCESS) {
                m_FrucOverridePhaseCCmdBuf = phaseCCb;
            }
            VkFence ovFence = VK_NULL_HANDLE;
            if (m_FrucOverridePhaseCCmdBuf
                && pfnCreateFence2(m_Vulkan->device, &fci, nullptr, &ovFence) == VK_SUCCESS) {
                m_FrucOverrideFence = ovFence;
            }
            VkFence phaseCFence = VK_NULL_HANDLE;
            if (m_FrucOverrideFence
                && pfnCreateFence2(m_Vulkan->device, &fci, nullptr, &phaseCFence) == VK_SUCCESS) {
                m_FrucOverridePhaseCFence = phaseCFence;
            }

            if (m_FrucOverrideHoldSem && m_FrucOverrideCmdPool
                && m_FrucOverrideCmdBuf && m_FrucOverridePhaseCCmdBuf
                && m_FrucOverrideFence && m_FrucOverridePhaseCFence) {
                m_FrucOverrideHoldVal = 0;
                m_FrucOverrideFrameCount = 0;
                m_FrucOverrideReady = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.e1b: override resources ready "
                            "(timeline sem=%p, cmd pool=%p, Phase A cb=%p fence=%p, "
                            "Phase C cb=%p fence=%p — §J.3.e.2.g split)",
                            (void*)m_FrucOverrideHoldSem, (void*)m_FrucOverrideCmdPool,
                            (void*)m_FrucOverrideCmdBuf, (void*)m_FrucOverrideFence,
                            (void*)m_FrucOverridePhaseCCmdBuf, (void*)m_FrucOverridePhaseCFence);
            } else {
                cleanupOverride();
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.e1b: override resource alloc failed");
            }
        }
    }
    return true;
}

void PlVkRenderer::destroyFrucRgbImgResources()
{
    if (!m_PlVkInstance || !m_Vulkan) return;
    auto getDevProcEarly = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    auto pfnWaitDev = (PFN_vkDeviceWaitIdle)getDevProcEarly("vkDeviceWaitIdle");
    if (pfnWaitDev) pfnWaitDev(m_Vulkan->device);

    // §J.3.e.2.e1b — drop override timeline sem + cmd pool + fence FIRST,
    // before pl_tex_destroy or VkImage destroy (pool destruction frees cmd
    // buffers; fence/sem must outlive any pending submit, which the wait
    // above guaranteed has finished).
    auto pfnDestroySem = (PFN_vkDestroySemaphore)getDevProcEarly("vkDestroySemaphore");
    auto pfnDestroyPool = (PFN_vkDestroyCommandPool)getDevProcEarly("vkDestroyCommandPool");
    auto pfnDestroyFence = (PFN_vkDestroyFence)getDevProcEarly("vkDestroyFence");
    if (m_FrucOverridePhaseCFence && pfnDestroyFence)
        pfnDestroyFence(m_Vulkan->device, (VkFence)m_FrucOverridePhaseCFence, nullptr);
    if (m_FrucOverrideFence && pfnDestroyFence)
        pfnDestroyFence(m_Vulkan->device, (VkFence)m_FrucOverrideFence, nullptr);
    // Cmd buffers are freed when the pool is destroyed; no per-cb destroy.
    if (m_FrucOverrideCmdPool && pfnDestroyPool)
        pfnDestroyPool(m_Vulkan->device, (VkCommandPool)m_FrucOverrideCmdPool, nullptr);
    if (m_FrucOverrideHoldSem && pfnDestroySem)
        pfnDestroySem(m_Vulkan->device, (VkSemaphore)m_FrucOverrideHoldSem, nullptr);
    m_FrucOverrideFence = nullptr;
    m_FrucOverridePhaseCFence = nullptr;
    m_FrucOverrideCmdPool = nullptr;
    m_FrucOverrideCmdBuf = nullptr;
    m_FrucOverridePhaseCCmdBuf = nullptr;
    m_FrucOverrideHoldSem = nullptr;
    m_FrucOverrideHoldVal = 0;
    m_FrucOverrideFrameCount = 0;
    m_FrucOverrideReady = false;

    // §J.3.e.2.e1a + g.C — drop the libplacebo wrappers (RING of them).
    // pl_tex_destroy doesn't free the underlying VkImage, but holds an
    // internal ref that must be released before vkDestroyImage runs.
    for (uint32_t ri = 0; ri < FRUC_RGB_IMG_RING; ri++) {
        if (m_FrucRgbImgPlTex[ri]) {
            pl_tex tex = (pl_tex)m_FrucRgbImgPlTex[ri];
            pl_tex_destroy(m_Vulkan->gpu, &tex);
            m_FrucRgbImgPlTex[ri] = nullptr;
        }
    }
    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    auto pfnDestroyPipe = (PFN_vkDestroyPipeline)getDevProc("vkDestroyPipeline");
    auto pfnDestroyPL = (PFN_vkDestroyPipelineLayout)getDevProc("vkDestroyPipelineLayout");
    auto pfnDestroyDSL = (PFN_vkDestroyDescriptorSetLayout)getDevProc("vkDestroyDescriptorSetLayout");
    auto pfnDestroySM = (PFN_vkDestroyShaderModule)getDevProc("vkDestroyShaderModule");
    auto pfnDestroyDPool = (PFN_vkDestroyDescriptorPool)getDevProc("vkDestroyDescriptorPool");
    auto pfnDestroyImg = (PFN_vkDestroyImage)getDevProc("vkDestroyImage");
    auto pfnDestroyIV = (PFN_vkDestroyImageView)getDevProc("vkDestroyImageView");
    auto pfnDestroyBuf = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
    auto pfnFreeMem = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");

    if (m_FrucRgbImgDescPool && pfnDestroyDPool)
        pfnDestroyDPool(m_Vulkan->device, (VkDescriptorPool)m_FrucRgbImgDescPool, nullptr);
    // §J.3.e.2.g.C — RING image views, images, and memory in lockstep.
    for (uint32_t ri = 0; ri < FRUC_RGB_IMG_RING; ri++) {
        if (m_FrucRgbImgImageView[ri] && pfnDestroyIV)
            pfnDestroyIV(m_Vulkan->device, (VkImageView)m_FrucRgbImgImageView[ri], nullptr);
        if (m_FrucRgbImgImage[ri] && pfnDestroyImg)
            pfnDestroyImg(m_Vulkan->device, (VkImage)m_FrucRgbImgImage[ri], nullptr);
        if (m_FrucRgbImgImageMem[ri] && pfnFreeMem)
            pfnFreeMem(m_Vulkan->device, (VkDeviceMemory)m_FrucRgbImgImageMem[ri], nullptr);
    }
    if (m_FrucRgbImgHostBuf && pfnDestroyBuf)
        pfnDestroyBuf(m_Vulkan->device, (VkBuffer)m_FrucRgbImgHostBuf, nullptr);
    if (m_FrucRgbImgHostBufMem && pfnFreeMem)
        pfnFreeMem(m_Vulkan->device, (VkDeviceMemory)m_FrucRgbImgHostBufMem, nullptr);
    if (m_FrucRgbImgVkPipeline && pfnDestroyPipe)
        pfnDestroyPipe(m_Vulkan->device, (VkPipeline)m_FrucRgbImgVkPipeline, nullptr);
    if (m_FrucRgbImgVkPipeLay && pfnDestroyPL)
        pfnDestroyPL(m_Vulkan->device, (VkPipelineLayout)m_FrucRgbImgVkPipeLay, nullptr);
    if (m_FrucRgbImgVkDsl && pfnDestroyDSL)
        pfnDestroyDSL(m_Vulkan->device, (VkDescriptorSetLayout)m_FrucRgbImgVkDsl, nullptr);
    if (m_FrucRgbImgVkShader && pfnDestroySM)
        pfnDestroySM(m_Vulkan->device, (VkShaderModule)m_FrucRgbImgVkShader, nullptr);
    m_FrucRgbImgDescPool = nullptr;
    for (uint32_t ri = 0; ri < FRUC_RGB_IMG_RING; ri++) {
        m_FrucRgbImgDescSet[ri] = nullptr;
        m_FrucRgbImgImageView[ri] = nullptr;
        m_FrucRgbImgImage[ri] = nullptr;
        m_FrucRgbImgImageMem[ri] = nullptr;
        m_FrucRgbImgPlTex[ri] = nullptr;
    }
    m_FrucRgbImgRingIdx = 0;
    m_FrucRgbImgHostBuf = nullptr;      m_FrucRgbImgHostBufMem = nullptr;
    m_FrucRgbImgVkPipeline = nullptr;   m_FrucRgbImgVkPipeLay = nullptr;
    m_FrucRgbImgVkDsl = nullptr;        m_FrucRgbImgVkShader = nullptr;
    m_FrucRgbImgReady = false;
}

// §J.3.e.2.g.C — uses m_FrucRgbImgRingIdx (advanced by caller before
// invocation) to pick which ring slot's VkImage + descriptor set to
// dispatch the reverse compute against.  No cross-frame sync needed:
// libplacebo's swapchain rotation guarantees ring slot reuse only after
// the previous frame's present completed (and thus its sampling read
// of the same slot finished).
bool PlVkRenderer::runRgbImgReversePass(VkCommandBuffer cb, uint32_t width, uint32_t height)
{
    if (!m_FrucRgbImgReady || !cb) return false;
    const uint32_t slot = m_FrucRgbImgRingIdx % FRUC_RGB_IMG_RING;

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    // §REVIEW-1215 R062：不要用函式內 static 快取 Vulkan dispatch，renderer 重建後 VkDevice 已換。
    auto pfnBarrier   = (PFN_vkCmdPipelineBarrier)getDevProc("vkCmdPipelineBarrier");
    auto pfnBindPipe  = (PFN_vkCmdBindPipeline)getDevProc("vkCmdBindPipeline");
    auto pfnBindDS    = (PFN_vkCmdBindDescriptorSets)getDevProc("vkCmdBindDescriptorSets");
    auto pfnPushC     = (PFN_vkCmdPushConstants)getDevProc("vkCmdPushConstants");
    auto pfnDispatch  = (PFN_vkCmdDispatch)getDevProc("vkCmdDispatch");
    if (!pfnBarrier || !pfnBindPipe || !pfnBindDS || !pfnPushC || !pfnDispatch) return false;

    // First-use: each ring slot's image starts in UNDEFINED.  Track per-slot.
    // Subsequent calls: GENERAL → GENERAL (after libplacebo sampled, ring
    // rotation brings the slot back; the swapchain ack means the prior
    // sample is done).
    // §REVIEW-1215 R062：ring image 同 family 時是 EXCLUSIVE，不同 family 時建立為 CONCURRENT（含 compute+graphics），
    // 所以這裡用 VK_QUEUE_FAMILY_IGNORED 不需要再做 ownership 轉移。
    VkImageMemoryBarrier toGen = {};
    toGen.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toGen.srcAccessMask = m_FrucRgbImgFirstUseTracked[slot] ? VK_ACCESS_SHADER_READ_BIT : 0;
    toGen.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toGen.oldLayout = m_FrucRgbImgFirstUseTracked[slot] ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    toGen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toGen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toGen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toGen.image = (VkImage)m_FrucRgbImgImage[slot];
    toGen.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    toGen.subresourceRange.levelCount = 1;
    toGen.subresourceRange.layerCount = 1;
    pfnBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               0, 0, nullptr, 0, nullptr, 1, &toGen);
    m_FrucRgbImgFirstUseTracked[slot] = true;

    pfnBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)m_FrucRgbImgVkPipeline);
    VkDescriptorSet dSet = (VkDescriptorSet)m_FrucRgbImgDescSet[slot];
    pfnBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
              (VkPipelineLayout)m_FrucRgbImgVkPipeLay, 0, 1, &dSet, 0, nullptr);
    int pushVals[2] = {(int)width, (int)height};
    pfnPushC(cb, (VkPipelineLayout)m_FrucRgbImgVkPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
             0, sizeof(pushVals), pushVals);
    const uint32_t gx = (width + 7) / 8;
    const uint32_t gy = (height + 7) / 8;
    pfnDispatch(cb, gx, gy, 1);

    return true;
}

// §J.3.e.2.e1b — runFrucOverridePass: every-frame dispatch for override mode.
// Same pipeline as runNv12RgbProbe (forward + reverse) but no readback, dedicated
// cmd buffer/fence (separate from probe path), waits on hold timeline before
// dispatch (host-side vkWaitSemaphores), submits with AVVkFrame.sem chain.
// On success, image is in GENERAL with new content; caller does pl_vulkan_release_ex
// then pl_render_image with our pl_tex, then pl_vulkan_hold_ex with the
// timeline sem at incremented value.
bool PlVkRenderer::runFrucOverridePass(AVVkFrame* vkFrame, AVFrame* frame)
{
    static std::atomic<uint64_t> s_e1bEntryCount{0};
    uint64_t entryN = s_e1bEntryCount.fetch_add(1, std::memory_order_relaxed);
    if (entryN < 5 || (entryN % 60) == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e1b ENTRY #%llu (override=%d nv12rgb=%d rgbimg=%d HoldVal=%llu)",
                    (unsigned long long)entryN,
                    (int)m_FrucOverrideReady, (int)m_FrucNv12RgbReady,
                    (int)m_FrucRgbImgReady,
                    (unsigned long long)m_FrucOverrideHoldVal);
    }
    if (!m_FrucOverrideReady || !m_FrucNv12RgbReady || !m_FrucRgbImgReady) return false;
    if (!frucFrameSupported(frame, vkFrame)) return false;
    if (!vkFrame || !vkFrame->img[0]) return false;

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    // §REVIEW-1215 R062：不要用函式內 static 快取 Vulkan dispatch，renderer 重建後 VkDevice 已換。
    auto pfnBegin       = (PFN_vkBeginCommandBuffer)getDevProc("vkBeginCommandBuffer");
    auto pfnEnd         = (PFN_vkEndCommandBuffer)getDevProc("vkEndCommandBuffer");
    auto pfnReset       = (PFN_vkResetCommandBuffer)getDevProc("vkResetCommandBuffer");
    auto pfnBarrier     = (PFN_vkCmdPipelineBarrier)getDevProc("vkCmdPipelineBarrier");
    auto pfnCopyImgBuf  = (PFN_vkCmdCopyImageToBuffer)getDevProc("vkCmdCopyImageToBuffer");
    auto pfnBindPipe    = (PFN_vkCmdBindPipeline)getDevProc("vkCmdBindPipeline");
    auto pfnBindDS      = (PFN_vkCmdBindDescriptorSets)getDevProc("vkCmdBindDescriptorSets");
    auto pfnPushC       = (PFN_vkCmdPushConstants)getDevProc("vkCmdPushConstants");
    auto pfnDispatch    = (PFN_vkCmdDispatch)getDevProc("vkCmdDispatch");
    auto pfnGetQueue    = (PFN_vkGetDeviceQueue)getDevProc("vkGetDeviceQueue");
    auto pfnSubmit      = (PFN_vkQueueSubmit)getDevProc("vkQueueSubmit");
    auto pfnWaitFences  = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    auto pfnResetFences = (PFN_vkResetFences)getDevProc("vkResetFences");
    auto pfnWaitSems    = (PFN_vkWaitSemaphores)getDevProc("vkWaitSemaphores");
    if (!pfnBegin || !pfnEnd || !pfnReset || !pfnBarrier || !pfnCopyImgBuf
        || !pfnBindPipe || !pfnBindDS || !pfnPushC || !pfnDispatch || !pfnGetQueue
        || !pfnSubmit || !pfnWaitFences || !pfnResetFences || !pfnWaitSems) {
        return false;
    }

    // §J.3.e.2.g.C — REMOVED Step A's host-wait on hold timeline.  The
    // wait was the v1.3.107 benchmark's systematic frame#2 stall:
    // libplacebo's signal value for our wrapped pl_tex didn't match
    // what we waited on, so the wait perpetually timed out at 100ms
    // and silently returned false — every frame after the first.
    //
    // Replacement: rotate ring slot per frame.  m_FrucRgbImgRingIdx
    // bumps before runRgbImgReversePass uses it, so we write slot N
    // while libplacebo is still sampling slot N-1 (or possibly N-2).
    // pl_swapchain_start_frame's natural wait on swapchain image
    // acquire gates ring slot reuse implicitly.
    ++m_FrucRgbImgRingIdx;

    // Step B: record cmd buffer (forward + reverse, no readback).
    VkCommandBuffer cb = (VkCommandBuffer)m_FrucOverrideCmdBuf;
    VkImage         img = (VkImage)vkFrame->img[0];
    VkImageLayout   orig = vkFrame->layout[0];
    const uint32_t  W = m_FrucNv12RgbWidth;
    const uint32_t  H = m_FrucNv12RgbHeight;

    pfnReset(cb, 0);
    VkCommandBufferBeginInfo bbi = {};
    bbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfnBegin(cb, &bbi);

    auto buildImgBarrier = [&](VkImageAspectFlags aspect, VkImageLayout oldL, VkImageLayout newL,
                                VkAccessFlags srcA, VkAccessFlags dstA) -> VkImageMemoryBarrier {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcA; b.dstAccessMask = dstA;
        b.oldLayout = oldL; b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange.aspectMask = aspect;
        b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
        return b;
    };

    VkImageMemoryBarrier toSrc[2] = {
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, orig, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, orig, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
    };
    pfnBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, toSrc);

    VkBufferImageCopy regY = {};
    regY.imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    regY.imageSubresource.layerCount = 1;
    regY.imageExtent = {W, H, 1};
    pfnCopyImgBuf(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  (VkBuffer)m_FrucNv12RgbBufY, 1, &regY);
    VkBufferImageCopy regUV = {};
    regUV.imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    regUV.imageSubresource.layerCount = 1;
    regUV.imageExtent = {W / 2, H / 2, 1};
    pfnCopyImgBuf(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  (VkBuffer)m_FrucNv12RgbBufUV, 1, &regUV);

    VkBufferMemoryBarrier bbar1[2] = {};
    bbar1[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bbar1[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bbar1[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bbar1[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar1[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar1[0].buffer = (VkBuffer)m_FrucNv12RgbBufY;
    bbar1[0].size = VK_WHOLE_SIZE;
    bbar1[1] = bbar1[0];
    bbar1[1].buffer = (VkBuffer)m_FrucNv12RgbBufUV;
    pfnBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               0, 0, nullptr, 2, bbar1, 0, nullptr);

    // Forward dispatch (NV12 → bufRGB)
    pfnBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)m_FrucNv12RgbVkPipeline);
    VkDescriptorSet fwdDS = (VkDescriptorSet)m_FrucNv12RgbDescSet;
    pfnBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
              (VkPipelineLayout)m_FrucNv12RgbVkPipeLay, 0, 1, &fwdDS, 0, nullptr);
    int pushVals[2] = {(int)W, (int)H};
    pfnPushC(cb, (VkPipelineLayout)m_FrucNv12RgbVkPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
             0, sizeof(pushVals), pushVals);
    const uint32_t gx = (W + 7) / 8;
    const uint32_t gy = (H + 7) / 8;
    pfnDispatch(cb, gx, gy, 1);

    // Buffer barrier (forward shader write → reverse shader read)
    VkBufferMemoryBarrier bbar2 = {};
    bbar2.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bbar2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bbar2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bbar2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar2.buffer = (VkBuffer)m_FrucNv12RgbBufRGB;
    bbar2.size = VK_WHOLE_SIZE;
    pfnBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               0, 0, nullptr, 1, &bbar2, 0, nullptr);

    // Reverse dispatch (bufRGB → m_FrucRgbImgImage in GENERAL)
    if (!runRgbImgReversePass(cb, W, H)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e1b: runRgbImgReversePass returned false");
        return false;
    }

    // Restore plane layouts for ffmpeg.
    VkImageMemoryBarrier toOrig[2] = {
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, orig,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, orig,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
    };
    pfnBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               0, 0, nullptr, 0, nullptr, 2, toOrig);

    pfnEnd(cb);

    // Step C: submit on compute queue with AVVkFrame.sem timeline wait/signal
    // + local fence for host wait.
    VkQueue computeQueue = VK_NULL_HANDLE;
    pfnGetQueue(m_Vulkan->device, m_Vulkan->queue_compute.index, 0, &computeQueue);

    uint64_t waitVal   = vkFrame->sem_value[0];
    uint64_t signalVal = waitVal + 1;
    VkSemaphore avSem  = vkFrame->sem[0];
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    VkTimelineSemaphoreSubmitInfo tlInfo = {};
    tlInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tlInfo.waitSemaphoreValueCount = 1;
    tlInfo.pWaitSemaphoreValues = &waitVal;
    tlInfo.signalSemaphoreValueCount = 1;
    tlInfo.pSignalSemaphoreValues = &signalVal;

    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tlInfo;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &avSem;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &avSem;

    m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
    VkResult subRes = pfnSubmit(computeQueue, 1, &si, (VkFence)m_FrucOverrideFence);
    m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
    if (subRes != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e1b: vkQueueSubmit rc=%d", (int)subRes);
        // §REVIEW-1215 R062：提交失敗後不要下一幀重用同一組 cmd buffer／fence，停用 override 回退一般路徑。
        m_FrucOverrideReady = false;
        return false;
    }
    vkFrame->sem_value[0] = signalVal;

    // Step D: host-wait on local fence (image now in GENERAL with new content).
    VkFence fence = (VkFence)m_FrucOverrideFence;
    VkResult wr = pfnWaitFences(m_Vulkan->device, 1, &fence, VK_TRUE, 1000ULL * 1000 * 1000);
    if (wr != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e1b: vkWaitForFences rc=%d", (int)wr);
        // §REVIEW-1215 R062：逾時時 command buffer／fence 可能仍在 GPU 執行，停用避免下一幀 reset／重提交。
        m_FrucOverrideReady = false;
        return false;
    }
    pfnResetFences(m_Vulkan->device, 1, &fence);

    ++m_FrucOverrideFrameCount;
    if (m_FrucOverrideFrameCount == 1 || (m_FrucOverrideFrameCount % 60) == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e1b: dispatch frame#%llu OK (image in GENERAL, "
                    "ready for pl_vulkan_release_ex)",
                    (unsigned long long)m_FrucOverrideFrameCount);
    }
    return true;
}

// §J.3.e.2.e2d — RIFE-injected override pass.  See header for phase breakdown.
bool PlVkRenderer::runFrucOverridePassWithRife(AVVkFrame* vkFrame, AVFrame* frame)
{
    static std::atomic<uint64_t> s_e2dEntryCount{0};
    uint64_t entryN = s_e2dEntryCount.fetch_add(1, std::memory_order_relaxed);
    if (entryN < 3 || (entryN % 60) == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2d ENTRY #%llu (override=%d nv12rgb=%d rgbimg=%d rife=%d hasPrev=%d)",
                    (unsigned long long)entryN,
                    (int)m_FrucOverrideReady, (int)m_FrucNv12RgbReady,
                    (int)m_FrucRgbImgReady, (int)m_RifeReady, (int)m_RifeHasPrevFrame);
    }
    if (!m_FrucOverrideReady || !m_FrucNv12RgbReady || !m_FrucRgbImgReady || !m_RifeReady) return false;
    if (!frucFrameSupported(frame, vkFrame)) return false;
    if (!vkFrame || !vkFrame->img[0]) return false;

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    // §REVIEW-1215 R062：不要用函式內 static 快取 Vulkan dispatch，renderer 重建後 VkDevice 已換。
    auto pfnBegin       = (PFN_vkBeginCommandBuffer)getDevProc("vkBeginCommandBuffer");
    auto pfnEnd         = (PFN_vkEndCommandBuffer)getDevProc("vkEndCommandBuffer");
    auto pfnReset       = (PFN_vkResetCommandBuffer)getDevProc("vkResetCommandBuffer");
    auto pfnBarrier     = (PFN_vkCmdPipelineBarrier)getDevProc("vkCmdPipelineBarrier");
    auto pfnCopyImgBuf  = (PFN_vkCmdCopyImageToBuffer)getDevProc("vkCmdCopyImageToBuffer");
    auto pfnCopyBuf     = (PFN_vkCmdCopyBuffer)getDevProc("vkCmdCopyBuffer");
    auto pfnBindPipe    = (PFN_vkCmdBindPipeline)getDevProc("vkCmdBindPipeline");
    auto pfnBindDS      = (PFN_vkCmdBindDescriptorSets)getDevProc("vkCmdBindDescriptorSets");
    auto pfnPushC       = (PFN_vkCmdPushConstants)getDevProc("vkCmdPushConstants");
    auto pfnDispatch    = (PFN_vkCmdDispatch)getDevProc("vkCmdDispatch");
    auto pfnGetQueue    = (PFN_vkGetDeviceQueue)getDevProc("vkGetDeviceQueue");
    auto pfnSubmit      = (PFN_vkQueueSubmit)getDevProc("vkQueueSubmit");
    auto pfnWaitFences  = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    auto pfnResetFences = (PFN_vkResetFences)getDevProc("vkResetFences");
    auto pfnWaitSems    = (PFN_vkWaitSemaphores)getDevProc("vkWaitSemaphores");
    if (!pfnBegin || !pfnEnd || !pfnReset || !pfnBarrier || !pfnCopyImgBuf || !pfnCopyBuf
        || !pfnBindPipe || !pfnBindDS || !pfnPushC || !pfnDispatch || !pfnGetQueue
        || !pfnSubmit || !pfnWaitFences || !pfnResetFences || !pfnWaitSems) {
        return false;
    }

    VkCommandBuffer cb = (VkCommandBuffer)m_FrucOverrideCmdBuf;
    VkImage         img = (VkImage)vkFrame->img[0];
    VkImageLayout   orig = vkFrame->layout[0];
    const uint32_t  W = m_FrucNv12RgbWidth;
    const uint32_t  H = m_FrucNv12RgbHeight;
    VkQueue computeQueue = VK_NULL_HANDLE;
    pfnGetQueue(m_Vulkan->device, m_Vulkan->queue_compute.index, 0, &computeQueue);

    auto buildImgBarrier = [&](VkImageAspectFlags aspect, VkImageLayout oldL, VkImageLayout newL,
                                VkAccessFlags srcA, VkAccessFlags dstA) -> VkImageMemoryBarrier {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcA; b.dstAccessMask = dstA;
        b.oldLayout = oldL; b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange.aspectMask = aspect;
        b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
        return b;
    };

    // §J.3.e.2.g.C — REMOVED hold timeline wait (see runFrucOverridePass
    // for rationale).  Ring rotation replaces cross-frame timeline sem.
    ++m_FrucRgbImgRingIdx;

    if (entryN < 3) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                  "[VIPLE-VK-FRUC] §J.3.e.2.e2d #%llu — Phase A start", (unsigned long long)entryN);
    // ===== PHASE A: forward dispatch + copy bufRGB → curr.buffer + plane restore =====
    pfnReset(cb, 0);
    VkCommandBufferBeginInfo bbi = {};
    bbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfnBegin(cb, &bbi);

    VkImageMemoryBarrier toSrc[2] = {
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, orig, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, orig, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
    };
    pfnBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, toSrc);

    VkBufferImageCopy regY = {};
    regY.imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    regY.imageSubresource.layerCount = 1;
    regY.imageExtent = {W, H, 1};
    pfnCopyImgBuf(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  (VkBuffer)m_FrucNv12RgbBufY, 1, &regY);
    VkBufferImageCopy regUV = {};
    regUV.imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    regUV.imageSubresource.layerCount = 1;
    regUV.imageExtent = {W / 2, H / 2, 1};
    pfnCopyImgBuf(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  (VkBuffer)m_FrucNv12RgbBufUV, 1, &regUV);

    VkBufferMemoryBarrier bbar1[2] = {};
    bbar1[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bbar1[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bbar1[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bbar1[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar1[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar1[0].buffer = (VkBuffer)m_FrucNv12RgbBufY;
    bbar1[0].size = VK_WHOLE_SIZE;
    bbar1[1] = bbar1[0];
    bbar1[1].buffer = (VkBuffer)m_FrucNv12RgbBufUV;
    pfnBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               0, 0, nullptr, 2, bbar1, 0, nullptr);

    // Forward dispatch (NV12 → bufRGB)
    pfnBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)m_FrucNv12RgbVkPipeline);
    VkDescriptorSet fwdDS = (VkDescriptorSet)m_FrucNv12RgbDescSet;
    pfnBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
              (VkPipelineLayout)m_FrucNv12RgbVkPipeLay, 0, 1, &fwdDS, 0, nullptr);
    int pushVals[2] = {(int)W, (int)H};
    pfnPushC(cb, (VkPipelineLayout)m_FrucNv12RgbVkPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
             0, sizeof(pushVals), pushVals);
    const uint32_t gx = (W + 7) / 8;
    const uint32_t gy = (H + 7) / 8;
    pfnDispatch(cb, gx, gy, 1);

    // Buffer barrier (forward shader write → transfer read for vkCmdCopyBuffer below)
    VkBufferMemoryBarrier bbar2 = {};
    bbar2.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bbar2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bbar2.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bbar2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbar2.buffer = (VkBuffer)m_FrucNv12RgbBufRGB;
    bbar2.size = VK_WHOLE_SIZE;
    pfnBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 1, &bbar2, 0, nullptr);

    // Path B: copy bufRGB (DEVICE_LOCAL) → m_RifeRgbInHostBuf (HOST_VISIBLE,
    // mapped at init).  After Phase A's vkQueueSubmit + fence wait, the host
    // mapping reflects the current frame's planar fp32 RGB.
    const VkDeviceSize rgbBytes = (VkDeviceSize)W * H * 3 * sizeof(float);
    VkBufferCopy copyToInStaging = {};
    copyToInStaging.srcOffset = 0;
    copyToInStaging.dstOffset = 0;
    copyToInStaging.size = rgbBytes;
    pfnCopyBuf(cb, (VkBuffer)m_FrucNv12RgbBufRGB, (VkBuffer)m_RifeRgbInHostBuf, 1, &copyToInStaging);

    // Restore plane layouts for ffmpeg.
    VkImageMemoryBarrier toOrig[2] = {
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, orig,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, orig,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
    };
    pfnBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               0, 0, nullptr, 0, nullptr, 2, toOrig);

    pfnEnd(cb);

    // Submit Phase A — wait AVVkFrame.sem at V, signal at V+1, signal local fence
    {
        uint64_t waitVal   = vkFrame->sem_value[0];
        uint64_t signalVal = waitVal + 1;
        VkSemaphore avSem  = vkFrame->sem[0];
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

        VkTimelineSemaphoreSubmitInfo tlInfo = {};
        tlInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        tlInfo.waitSemaphoreValueCount = 1;
        tlInfo.pWaitSemaphoreValues = &waitVal;
        tlInfo.signalSemaphoreValueCount = 1;
        tlInfo.pSignalSemaphoreValues = &signalVal;

        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext = &tlInfo;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &avSem;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &avSem;

        m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
        VkResult subRes = pfnSubmit(computeQueue, 1, &si, (VkFence)m_FrucOverrideFence);
        m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
        if (subRes != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.e2d Phase A submit rc=%d", (int)subRes);
            // §REVIEW-1215 R062：提交失敗後停用 override，避免下一幀重用仍在途的 cmd buffer／fence。
            m_FrucOverrideReady = false;
            return false;
        }
        vkFrame->sem_value[0] = signalVal;

        // §J.3.e.2.g — same 5s timeout rationale as Phase C below.
        VkFence fence = (VkFence)m_FrucOverrideFence;
        if (pfnWaitFences(m_Vulkan->device, 1, &fence, VK_TRUE, 5000ULL * 1000 * 1000) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.e2d Phase A fence wait failed (5s timeout)");
            // §REVIEW-1215 R062：逾時時 Phase A cmd buffer／fence 可能仍在 GPU 執行，停用避免重用。
            m_FrucOverrideReady = false;
            return false;
        }
        pfnResetFences(m_Vulkan->device, 1, &fence);
    }

    if (entryN < 3) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                  "[VIPLE-VK-FRUC] §J.3.e.2.e2d #%llu — Phase A done, Phase B start",
                                  (unsigned long long)entryN);
    // ===== PHASE B (Path B): RIFE forward via CPU ncnn::Mat (HOST_VISIBLE staging) =====
    //
    // After Phase A's fence wait, m_RifeRgbInHostMapped reflects the current
    // frame's planar fp32 RGB.  We wrap it as a non-owning ncnn::Mat for
    // ex.input.  ex.extract returns a CPU ncnn::Mat we memcpy into
    // m_RifeRgbOutHostMapped for Phase C to copy back to bufRGB.
    auto t0 = std::chrono::high_resolution_clock::now();
    bool usedRife = false;
    VkBuffer phaseCSrcBuf = VK_NULL_HANDLE;
    const bool warmupDone = m_RifeWarmupComplete.load(std::memory_order_acquire);
    {
        ncnn::Mat curr_mat((int)W, (int)H, 3, m_RifeRgbInHostMapped, (size_t)sizeof(float));

        if (m_RifeHasPrevFrame && warmupDone) {
            if (entryN < 3) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                          "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) #%llu — Phase B: ex.extract (CPU mat)",
                                          (unsigned long long)entryN);
            ncnn::Extractor ex = m_RifeNet->create_extractor();
            ex.input("in0", m_RifePrevMat);
            ex.input("in1", curr_mat);
            ex.input("in2", m_RifeTimestepMat);
            ncnn::Mat out_mat;
            int rc = ex.extract("out0", out_mat);
            if (rc != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) Phase B: extract rc=%d", rc);
                return false;
            }
            if (out_mat.empty() || out_mat.w != (int)W || out_mat.h != (int)H || out_mat.c != 3) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) Phase B: extract returned "
                            "unexpected shape (w=%d h=%d c=%d empty=%d)",
                            out_mat.w, out_mat.h, out_mat.c, (int)out_mat.empty());
                return false;
            }

            // Copy each fp32 channel plane into the mapped host staging buffer.
            // ncnn::Mat planes may be non-contiguous (cstep padded to 16-byte
            // multiples on x86) — copy plane-by-plane to be safe.
            const size_t planePixels = (size_t)W * (size_t)H;
            auto* dst = static_cast<float*>(m_RifeRgbOutHostMapped);
            for (int c = 0; c < 3; ++c) {
                memcpy(dst + (size_t)c * planePixels,
                       out_mat.channel(c).data,
                       planePixels * sizeof(float));
            }

            // Stash this frame as next iteration's prev (deep-clone so it
            // detaches from the host-mapped buffer about to be reused).
            m_RifePrevMat = curr_mat.clone();
            phaseCSrcBuf = (VkBuffer)m_RifeRgbOutHostBuf;
            usedRife = true;
        } else {
            // Pass-through path: skip the 10MB clone unless we actually need
            // prev for the next frame's RIFE forward.  Saves ~50ms per
            // pre-warmup frame (HOST_COHERENT mapped memory is uncached on
            // x86 → memcpy READ from staging is slow, ~5x DRAM speed).
            //
            //   • Warm-up not done: RIFE will not fire on next frame either,
            //     so prev is unused.  Skip clone entirely.
            //   • Warm-up just done + no prev yet: clone now so next frame
            //     has prev=curr-of-this-frame to interpolate against.
            //   • First frame ever (warmupDone but hasPrev=false): same as
            //     above — set up prev for next iteration.
            const bool needPrev = warmupDone && !m_RifeHasPrevFrame;
            if (entryN < 3) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                          "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) #%llu — Phase B (pass-through): "
                                          "warmupDone=%d hasPrev=%d clone-prev=%d",
                                          (unsigned long long)entryN,
                                          (int)warmupDone, (int)m_RifeHasPrevFrame, (int)needPrev);
            if (needPrev) {
                m_RifePrevMat = curr_mat.clone();
                m_RifeHasPrevFrame = true;
            }
            phaseCSrcBuf = (VkBuffer)m_RifeRgbInHostBuf;
        }
    }
    auto t1 = std::chrono::high_resolution_clock::now();
    double rifeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (entryN < 3) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                  "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) #%llu — Phase B done %.2fms (usedRife=%d), Phase C start",
                                  (unsigned long long)entryN, rifeMs, (int)usedRife);

    // ===== PHASE C: copy out.buffer → bufRGB + reverse shader =====
    // §J.3.e.2.g — Phase C runs on its own cmd buf (m_FrucOverridePhaseCCmdBuf)
    // and its own fence (m_FrucOverridePhaseCFence) so we don't reset/reuse
    // Phase A's resources within the same frame.  v1.3.107 benchmark
    // (§J.3.e.2.f) showed shared cmd buf + fence reset between Phase A and
    // Phase C reliably hangs at frame#2 — likely because libplacebo holds
    // an in-flight reference to Phase A's cmd buf via swapchain present sync.
    VkCommandBuffer cbC = (VkCommandBuffer)m_FrucOverridePhaseCCmdBuf;
    pfnReset(cbC, 0);
    pfnBegin(cbC, &bbi);

    // Path B: Phase B already wrote into the HOST_VISIBLE staging buffer via
    // CPU memcpy.  The host write becomes visible to the GPU at command-buffer
    // submit time (HOST_COHERENT memory + VK_PIPELINE_STAGE_HOST barrier).
    // Source buffer chosen by Phase B:
    //   • m_RifeRgbInHostBuf (first frame, pass-through current)
    //   • m_RifeRgbOutHostBuf (subsequent frames, RIFE midpoint output)
    VkBufferMemoryBarrier bbarOut = {};
    bbarOut.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bbarOut.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    bbarOut.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bbarOut.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbarOut.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbarOut.buffer = phaseCSrcBuf;
    bbarOut.size = VK_WHOLE_SIZE;
    pfnBarrier(cbC, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 1, &bbarOut, 0, nullptr);

    // Copy host staging → bufRGB (replaces forward shader's bufRGB with RIFE
    // midpoint OR pass-through curr on first frame).
    VkBufferCopy copyToBufRgb = {};
    copyToBufRgb.srcOffset = 0;
    copyToBufRgb.dstOffset = 0;
    copyToBufRgb.size = rgbBytes;
    pfnCopyBuf(cbC, phaseCSrcBuf, (VkBuffer)m_FrucNv12RgbBufRGB, 1, &copyToBufRgb);

    // Buffer barrier: TRANSFER_WRITE → SHADER_READ on bufRGB (reverse shader will read).
    VkBufferMemoryBarrier bbarRgb = {};
    bbarRgb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bbarRgb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bbarRgb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bbarRgb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbarRgb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bbarRgb.buffer = (VkBuffer)m_FrucNv12RgbBufRGB;
    bbarRgb.size = VK_WHOLE_SIZE;
    pfnBarrier(cbC, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               0, 0, nullptr, 1, &bbarRgb, 0, nullptr);

    // Reverse dispatch (bufRGB → m_FrucRgbImgImage in GENERAL)
    if (!runRgbImgReversePass(cbC, W, H)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2d Phase C: runRgbImgReversePass failed");
        return false;
    }

    pfnEnd(cbC);

    // Submit Phase C — wait AVVkFrame.sem at V+1 (set after Phase A submit), signal at V+2
    {
        uint64_t waitVal   = vkFrame->sem_value[0];
        uint64_t signalVal = waitVal + 1;
        VkSemaphore avSem  = vkFrame->sem[0];
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

        VkTimelineSemaphoreSubmitInfo tlInfo = {};
        tlInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        tlInfo.waitSemaphoreValueCount = 1;
        tlInfo.pWaitSemaphoreValues = &waitVal;
        tlInfo.signalSemaphoreValueCount = 1;
        tlInfo.pSignalSemaphoreValues = &signalVal;

        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext = &tlInfo;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &avSem;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cbC;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &avSem;

        m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
        VkResult subRes = pfnSubmit(computeQueue, 1, &si, (VkFence)m_FrucOverridePhaseCFence);
        m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
        if (subRes != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.e2d Phase C submit rc=%d", (int)subRes);
            // §REVIEW-1215 R062：提交失敗後停用 override，避免下一幀重用仍在途的 cmd buffer／fence。
            m_FrucOverrideReady = false;
            return false;
        }
        vkFrame->sem_value[0] = signalVal;

        // §J.3.e.2.g — extended Phase C fence wait to 5s (was 1s).
        // Steady-state under load: Phase C's submit waits on AVVkFrame.sem
        // at V+1 (set by Phase A) and on libplacebo's swapchain present
        // pipeline implicitly via the AVVkFrame.sem chain.  When ffmpeg
        // decode is throttled by upstream network jitter or libplacebo's
        // swapchain backpressures, the GPU work behind the fence can take
        // > 1s — a benign jitter event that previously tripped fence wait
        // failure → renderer-wide tear-down.  5s timeout covers reasonable
        // jitter envelopes; anything longer than that is a real driver hang
        // and should still bail.
        VkFence fence = (VkFence)m_FrucOverridePhaseCFence;
        if (pfnWaitFences(m_Vulkan->device, 1, &fence, VK_TRUE, 5000ULL * 1000 * 1000) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.e2d Phase C fence wait failed (5s timeout)");
            // §REVIEW-1215 R062：逾時時 Phase C cmd buffer／fence 可能仍在 GPU 執行，停用避免重用。
            m_FrucOverrideReady = false;
            return false;
        }
        pfnResetFences(m_Vulkan->device, 1, &fence);
    }

    ++m_FrucOverrideFrameCount;
    if (m_FrucOverrideFrameCount == 1 || (m_FrucOverrideFrameCount % 60) == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2d frame#%llu OK %s RIFE=%.2fms",
                    (unsigned long long)m_FrucOverrideFrameCount,
                    usedRife ? "(interp)" : "(first frame, real)",
                    rifeMs);
    }
    return true;
}

// §J.3.e.2.e2 (Path B) — load RIFE model on ncnn's INTERNAL vkdev + allocate
// HOST_VISIBLE staging buffers for CPU↔GPU RGB shuttling around CPU ncnn::Mat
// inference.
//
// Why CPU Mat instead of VkMat: feeding ex.input(VkMat) on a ncnn singleton
// initialised from libplacebo's external VkDevice triggers an MSVC ABI bug
// in Convolution_vulkan's internal Padding sub-layer dispatch (verified via
// per-layer trace in §J.3.e.2.e2e).  Path B uses ncnn's own internal vkdev
// (same path NcnnFRUC.cpp uses successfully) and feeds the model CPU
// ncnn::Mat inputs — bypassing the entire external-VkDevice ABI rabbit hole.
//
// The cost is one PCIe round-trip per inference: bufRGB (DEVICE_LOCAL) →
// m_RifeRgbInHostBuf (HOST_VISIBLE) → CPU forward → memcpy out to
// m_RifeRgbOutHostBuf (HOST_VISIBLE) → bufRGB.  At 720p × 3ch × fp32 =
// ~10.5 MB each way, this is 1-2 ms on PCIe 4.0.
bool PlVkRenderer::initRifeModel(uint32_t width, uint32_t height)
{
    if (m_RifeReady || m_RifeDisabled) return m_RifeReady;

    // Path B keeps the §J.3.e.1.d external ncnn handoff alive — required for
    // initFrucNv12RgbResources (uses ncnn::compile_spirv_module on the external
    // singleton's VkDevice).  The earlier attempt to destroy+recreate the
    // singleton mid-session triggered VK_ERROR_DEVICE_LOST in libplacebo's
    // av1 decoder (TDR or driver state corruption when ncnn cleanup races
    // with concurrent video-decode work on the same physical device).
    //
    // Tradeoff: external vkdev can't run RIFE GPU forward (virtual-dispatch
    // ABI bug; see §J.3.e.X).  So we run RIFE on **CPU only**
    // (use_vulkan_compute=false).  Pure CPU forward of RIFE 4.25-lite at 720p
    // is ~100-200ms on RTX 3060 mobile's 10-core CPU — too slow for 60fps
    // half-rate budget (16ms) but acceptable for staged updates (e.g. 30fps
    // half-rate every other frame, or pulse interp on demand).  Real
    // perf/quality tuning happens in §J.3.e.2.f; this lands the structural
    // pipeline first.
    if (!m_NcnnExternalReady) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) external ncnn handoff not ready "
                    "(VIPLE_PLVK_NCNN_HANDOFF=1 must be set)");
        m_RifeDisabled = true;
        return false;
    }
    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(0);
    if (!vkdev) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) ncnn::get_gpu_device(0) returned null");
        m_RifeDisabled = true;
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.e2 loadRife: step 1/4 new ncnn::Net + opt "
                "(external vkdev kept; use_vulkan_compute=false → pure CPU forward)");
    m_RifeNet = std::make_unique<ncnn::Net>();
    // Path B critical: use_vulkan_compute = false routes Net::forward through
    // the CPU forward chain (Convolution_x86 etc.).  This bypasses the
    // Padding_vulkan virtual-dispatch ABI bug that fires only on the GPU
    // forward path of an externally-managed VulkanDevice.
    m_RifeNet->opt.use_vulkan_compute  = false;
    m_RifeNet->opt.use_fp16_packed     = false;
    m_RifeNet->opt.use_fp16_storage    = false;
    m_RifeNet->opt.use_fp16_arithmetic = false;
    m_RifeNet->opt.use_int8_storage    = false;
    m_RifeNet->opt.use_int8_arithmetic = false;
    // Skip set_vulkan_device — pure CPU forward doesn't need a GPU device handle.

    if (m_RifeNet->register_custom_layer("rife.Warp",
                                          viple::createRifeWarp,
                                          viple::destroyRifeWarp,
                                          nullptr) != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 register_custom_layer(rife.Warp) failed");
        m_RifeNet.reset();
        m_RifeDisabled = true;
        return false;
    }

    QString paramPath = Path::getDataFilePath("rife-v4.25-lite/flownet.param");
    QString binPath   = Path::getDataFilePath("rife-v4.25-lite/flownet.bin");
    if (paramPath.isEmpty() || binPath.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 RIFE model files not found in data path");
        m_RifeNet.reset();
        m_RifeDisabled = true;
        return false;
    }

    // VipleStream §K.1: _wfopen is MSVC; use fopen with UTF-8 native path on
    // Linux (Qt's toLocal8Bit returns UTF-8 on POSIX, narrow CP_ACP on Win).
#ifdef _WIN32
    std::wstring paramWide = QDir::toNativeSeparators(paramPath).toStdWString();
    std::wstring binWide   = QDir::toNativeSeparators(binPath).toStdWString();
    auto openFile = [](const std::wstring& path) { return _wfopen(path.c_str(), L"rb"); };
#else
    QByteArray paramWide = QDir::toNativeSeparators(paramPath).toLocal8Bit();
    QByteArray binWide   = QDir::toNativeSeparators(binPath).toLocal8Bit();
    auto openFile = [](const QByteArray& path) { return fopen(path.constData(), "rb"); };
#endif

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.e2 loadRife: step 2/4 load_param");
    FILE* paramFp = openFile(paramWide);
    if (!paramFp) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 _wfopen(param) failed errno=%d", errno);
        m_RifeNet.reset();
        m_RifeDisabled = true;
        return false;
    }
    int paramRc = m_RifeNet->load_param(paramFp);
    fclose(paramFp);
    if (paramRc != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 load_param rc=%d", paramRc);
        m_RifeNet.reset();
        m_RifeDisabled = true;
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.e2 loadRife: step 3/4 load_model");
    FILE* binFp = openFile(binWide);
    if (!binFp) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 _wfopen(bin) failed errno=%d", errno);
        m_RifeNet.reset();
        m_RifeDisabled = true;
        return false;
    }
    int modelRc = m_RifeNet->load_model(binFp);
    fclose(binFp);
    if (modelRc != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 load_model rc=%d", modelRc);
        m_RifeNet.reset();
        m_RifeDisabled = true;
        return false;
    }

    // CPU mats — timestep is constant 0.5 across W×H×1 plane.  prev is
    // populated on the first frame's clone-from-curr.
    m_RifeTimestepMat.create((int)width, (int)height, 1, (size_t)sizeof(float));
    m_RifeTimestepMat.fill(0.5f);
    if (m_RifeTimestepMat.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 timestep ncnn::Mat::create failed");
        m_RifeNet.reset();
        m_RifeDisabled = true;
        return false;
    }

    // Allocate two HOST_VISIBLE staging buffers (sizeRGB = W*H*3*sizeof(float))
    // on libplacebo's VkDevice so Phase A can vkCmdCopyBuffer directly into
    // m_RifeRgbInHostBuf and Phase C can vkCmdCopyBuffer from
    // m_RifeRgbOutHostBuf into bufRGB.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.e2 loadRife: step 4/4 alloc staging buffers");
    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    auto pfnCreateBuffer    = (PFN_vkCreateBuffer)getDevProc("vkCreateBuffer");
    auto pfnGetBufMemReq    = (PFN_vkGetBufferMemoryRequirements)getDevProc("vkGetBufferMemoryRequirements");
    auto pfnAllocateMemory  = (PFN_vkAllocateMemory)getDevProc("vkAllocateMemory");
    auto pfnBindBufMem      = (PFN_vkBindBufferMemory)getDevProc("vkBindBufferMemory");
    auto pfnMapMemory       = (PFN_vkMapMemory)getDevProc("vkMapMemory");
    auto pfnGetPdMemProps   = (PFN_vkGetPhysicalDeviceMemoryProperties)getDevProc("vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateBuffer || !pfnGetBufMemReq || !pfnAllocateMemory || !pfnBindBufMem
        || !pfnMapMemory || !pfnGetPdMemProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 staging-buffer PFN load failed");
        m_RifeNet.reset();
        m_RifeTimestepMat.release();
        m_RifeDisabled = true;
        return false;
    }

    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(m_Vulkan->phys_device, &memProps);
    auto pickMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags want) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want) {
                return (int)i;
            }
        }
        return -1;
    };

    auto allocHostVisibleBuf = [&](VkDeviceSize size, VkBuffer& outBuf,
                                   VkDeviceMemory& outMem, void*& outMapped) -> bool {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Vulkan->device, &bci, nullptr, &outBuf) != VK_SUCCESS) { outBuf = VK_NULL_HANDLE; return false; }  // §REVIEW-1103：失敗時 handle 內容未定義
        VkMemoryRequirements memReq = {};
        pfnGetBufMemReq(m_Vulkan->device, outBuf, &memReq);
        int mti = pickMemType(memReq.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                              | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mti < 0) return false;
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = memReq.size;
        mai.memoryTypeIndex = (uint32_t)mti;
        if (pfnAllocateMemory(m_Vulkan->device, &mai, nullptr, &outMem) != VK_SUCCESS) { outMem = VK_NULL_HANDLE; return false; }
        if (pfnBindBufMem(m_Vulkan->device, outBuf, outMem, 0) != VK_SUCCESS) return false;
        if (pfnMapMemory(m_Vulkan->device, outMem, 0, size, 0, &outMapped) != VK_SUCCESS) return false;
        return true;
    };

    const VkDeviceSize sizeRGB = (VkDeviceSize)width * height * 3 * sizeof(float);
    VkBuffer inBuf = VK_NULL_HANDLE, outBuf = VK_NULL_HANDLE;
    VkDeviceMemory inMem = VK_NULL_HANDLE, outMem = VK_NULL_HANDLE;
    void* inMapped = nullptr;
    void* outMapped = nullptr;
    if (!allocHostVisibleBuf(sizeRGB, inBuf, inMem, inMapped)
        || !allocHostVisibleBuf(sizeRGB, outBuf, outMem, outMapped)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 staging-buffer alloc failed (sizeRGB=%llu)",
                    (unsigned long long)sizeRGB);
        // §REVIEW-1103：部分成功時把已配置的 buffer／memory 釋放（第二個失敗時第一個 10～25 MB 原本會漏掉；
        // allocHostVisibleBuf 自己中途失敗也會留下 buffer）。vkFreeMemory 會隱含 unmap。
        auto pfnDestroyBuffer = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
        auto pfnFreeMemory    = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");
        if (pfnDestroyBuffer) {
            if (inBuf != VK_NULL_HANDLE)  pfnDestroyBuffer(m_Vulkan->device, inBuf, nullptr);
            if (outBuf != VK_NULL_HANDLE) pfnDestroyBuffer(m_Vulkan->device, outBuf, nullptr);
        }
        if (pfnFreeMemory) {
            if (inMem != VK_NULL_HANDLE)  pfnFreeMemory(m_Vulkan->device, inMem, nullptr);
            if (outMem != VK_NULL_HANDLE) pfnFreeMemory(m_Vulkan->device, outMem, nullptr);
        }
        m_RifeNet.reset();
        m_RifeTimestepMat.release();
        m_RifeDisabled = true;
        return false;
    }
    m_RifeRgbInHostBuf      = inBuf;       m_RifeRgbInHostBufMem  = inMem;
    m_RifeRgbInHostMapped   = inMapped;
    m_RifeRgbOutHostBuf     = outBuf;      m_RifeRgbOutHostBufMem = outMem;
    m_RifeRgbOutHostMapped  = outMapped;

    // Path B steady-state strategy:
    //
    // CPU forward of RIFE 4.25-lite at 720p is ~200-400ms per inference
    // (RTX 3060 mobile's CPU SIMD).  Running this on the render thread
    // overflows the 16ms half-rate budget.  Running it on a worker thread
    // either competes with libplacebo's render-thread decode/present
    // (causing fence-wait timeouts and unhandled exceptions) or arrives too
    // late to be useful as a midpoint frame.  GPU forward via the external
    // vkdev hits the §J.3.e.X virtual-dispatch ABI bug.
    //
    // Conclusion: Path B ships as **structural pass-through only** —
    // override pipeline runs Phase A/B/C every frame, with Phase B copying
    // bufRGB unchanged through staging buffers (no RIFE).  The RIFE Net is
    // loaded and ready, the staging buffers are wired, but
    // m_RifeWarmupComplete stays false so Phase B never invokes ex.extract.
    //
    // This locks in:
    //   • End-to-end Path B plumbing (Phase A→B→C handshake, HOST_VISIBLE
    //     staging buffers, CPU Mat wrapping, command-buffer sync) — tested
    //     working on RTX 3060.
    //   • Pass-through frame cost ≈ 0 ms (no clone, no inference).
    //   • Forward path for §J.3.e.X (hand-rolled VkPipeline RIFE) to drop
    //     into Phase B without re-doing the buffer/sync glue.
    //
    // To re-enable async-warmup + CPU RIFE forward later (e.g. for offline
    // quality testing), set VIPLE_VK_FRUC_RIFE_CPU=1 — gated below.
    m_RifeWarmupComplete.store(false, std::memory_order_release);
    if (qEnvironmentVariableIntValue("VIPLE_VK_FRUC_RIFE_CPU") != 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) VIPLE_VK_FRUC_RIFE_CPU=1 — "
                    "launching CPU forward warm-up thread (slow, ~5s; not real-time viable)");
        m_RifeWarmupThread = std::thread([this, width, height]() {
            auto wt0 = std::chrono::high_resolution_clock::now();
            ncnn::Mat warm_prev((int)width, (int)height, 3, (size_t)sizeof(float));
            ncnn::Mat warm_curr((int)width, (int)height, 3, (size_t)sizeof(float));
            warm_prev.fill(0.5f);
            warm_curr.fill(0.5f);
            ncnn::Mat warm_out;
            int wrc = -1;
            {
                // §REVIEW-1215 R062：先把 local Extractor 解構再放行 m_RifeWarmupComplete，避免主執行緒同時操作同一個 Net。
                ncnn::Extractor wex = m_RifeNet->create_extractor();
                wex.input("in0", warm_prev);
                wex.input("in1", warm_curr);
                wex.input("in2", m_RifeTimestepMat);
                wrc = wex.extract("out0", warm_out);
            }
            auto wt1 = std::chrono::high_resolution_clock::now();
            double warmMs = std::chrono::duration<double, std::milli>(wt1 - wt0).count();
            if (wrc == 0 && !warm_out.empty()
                && warm_out.w == (int)width && warm_out.h == (int)height && warm_out.c == 3) {
                m_RifeWarmupComplete.store(true, std::memory_order_release);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) CPU warm-up: DONE %.0fms — "
                            "RIFE CPU forward armed (per-frame ~200-400ms expected)", warmMs);
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) CPU warm-up: FAIL "
                            "rc=%d out{%dx%dx%d empty=%d} %.0fms",
                            wrc, warm_out.w, warm_out.h, warm_out.c, (int)warm_out.empty(), warmMs);
            }
        });
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) RIFE forward disabled by default "
                    "(set VIPLE_VK_FRUC_RIFE_CPU=1 to enable slow CPU forward); pass-through only");
    }

    m_RifeReady = true;
    m_RifeHasPrevFrame = false;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) loadRife: PASS — RIFE 4.25-lite "
                "loaded on internal ncnn vkdev, prev/timestep CPU mats %dx%d, "
                "RGB staging buffers in=%p out=%p (sizeRGB=%llu, host-mapped in=%p out=%p)",
                (int)width, (int)height, (void*)m_RifeRgbInHostBuf,
                (void*)m_RifeRgbOutHostBuf, (unsigned long long)sizeRGB,
                m_RifeRgbInHostMapped, m_RifeRgbOutHostMapped);
    return true;
}

// §J.3.e.2.h.c — Generic FRUC port: build 3 VkPipelines (ME, median,
// warp), allocate 5 storage buffers (prevRGB, mvField, mvFiltered,
// prevMV, interpRGB), descriptor sets, cmd buf + fence.  currRGB is
// aliased to m_FrucNv12RgbBufRGB (output of §J.3.e.2.c forward
// shader) so we don't duplicate the NV12→RGB plumbing.
//
// All buffers DEVICE_LOCAL — no host staging round-trip in Path B's
// 10MB-per-frame style.  The compute chain runs entirely on GPU.
//
// Init is gated by VIPLE_VK_FRUC_GENERIC=1 in the caller; this
// function assumes m_FrucNv12Rgb resources are already built (they're
// the input to ME/warp).
bool PlVkRenderer::initFrucGenericResources(uint32_t width, uint32_t height)
{
    if (m_FrucGenericReady || m_FrucGenericDisabled) return m_FrucGenericReady;
    if (!m_FrucNv12RgbReady) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: §J.3.e.2.c forward not ready");
        m_FrucGenericDisabled = true;
        return false;
    }

    // §REVIEW-1215 R062：失敗時回收所有已寫進成員的 Vulkan 物件，並維持停用狀態。
    auto failInit = [&]() -> bool {
        m_FrucGenericDisabled = true;
        destroyFrucGenericResources();
        m_FrucGenericDisabled = true;
        return false;
    };

    extern const char* kFrucMotionEstShaderGlsl;
    extern const char* kFrucMvMedianShaderGlsl;
    extern const char* kFrucWarpShaderGlsl;

    // §J.3.e.2.h.c uses the same 8-px block size as D3D11 GenericFRUC
    // at DOWNSCALE=8 (1080p → 240×135 blocks).
    const uint32_t BLOCK_SIZE = 8;
    const uint32_t mvW = (width  + BLOCK_SIZE - 1) / BLOCK_SIZE;
    const uint32_t mvH = (height + BLOCK_SIZE - 1) / BLOCK_SIZE;
    m_FrucGenericMvWidth  = mvW;
    m_FrucGenericMvHeight = mvH;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: enter (W=%u H=%u block=%u mv=%ux%u)",
                width, height, BLOCK_SIZE, mvW, mvH);

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    auto pfnCreateShaderModule    = (PFN_vkCreateShaderModule)getDevProc("vkCreateShaderModule");
    auto pfnCreateDsl             = (PFN_vkCreateDescriptorSetLayout)getDevProc("vkCreateDescriptorSetLayout");
    auto pfnCreatePipeLay         = (PFN_vkCreatePipelineLayout)getDevProc("vkCreatePipelineLayout");
    auto pfnCreateComputePipes    = (PFN_vkCreateComputePipelines)getDevProc("vkCreateComputePipelines");
    auto pfnCreateBuffer          = (PFN_vkCreateBuffer)getDevProc("vkCreateBuffer");
    auto pfnGetBufMemReq          = (PFN_vkGetBufferMemoryRequirements)getDevProc("vkGetBufferMemoryRequirements");
    auto pfnAllocMem              = (PFN_vkAllocateMemory)getDevProc("vkAllocateMemory");
    auto pfnBindBufMem            = (PFN_vkBindBufferMemory)getDevProc("vkBindBufferMemory");
    auto pfnCreateDescPool        = (PFN_vkCreateDescriptorPool)getDevProc("vkCreateDescriptorPool");
    auto pfnAllocDescSets         = (PFN_vkAllocateDescriptorSets)getDevProc("vkAllocateDescriptorSets");
    auto pfnUpdateDescSets        = (PFN_vkUpdateDescriptorSets)getDevProc("vkUpdateDescriptorSets");
    auto pfnCreateCmdPool         = (PFN_vkCreateCommandPool)getDevProc("vkCreateCommandPool");
    auto pfnAllocCmdBufs          = (PFN_vkAllocateCommandBuffers)getDevProc("vkAllocateCommandBuffers");
    auto pfnCreateFence           = (PFN_vkCreateFence)getDevProc("vkCreateFence");
    auto pfnDestroyPipe           = (PFN_vkDestroyPipeline)getDevProc("vkDestroyPipeline");
    auto pfnDestroyPipeLay        = (PFN_vkDestroyPipelineLayout)getDevProc("vkDestroyPipelineLayout");
    auto pfnDestroyDsl            = (PFN_vkDestroyDescriptorSetLayout)getDevProc("vkDestroyDescriptorSetLayout");
    auto pfnDestroyShaderMod      = (PFN_vkDestroyShaderModule)getDevProc("vkDestroyShaderModule");
    auto pfnDestroyBuffer         = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
    auto pfnFreeMemory            = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");
    auto pfnCmdFillBuffer         = (PFN_vkCmdFillBuffer)getDevProc("vkCmdFillBuffer");
    auto pfnBeginCmdBuf           = (PFN_vkBeginCommandBuffer)getDevProc("vkBeginCommandBuffer");
    auto pfnEndCmdBuf             = (PFN_vkEndCommandBuffer)getDevProc("vkEndCommandBuffer");
    auto pfnGetQueue              = (PFN_vkGetDeviceQueue)getDevProc("vkGetDeviceQueue");
    auto pfnQueueSubmit           = (PFN_vkQueueSubmit)getDevProc("vkQueueSubmit");
    auto pfnWaitForFences         = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    auto pfnResetFences           = (PFN_vkResetFences)getDevProc("vkResetFences");
    auto pfnGetPdMemProps         = (PFN_vkGetPhysicalDeviceMemoryProperties)getDevProc("vkGetPhysicalDeviceMemoryProperties");
    if (!pfnCreateShaderModule || !pfnCreateDsl || !pfnCreatePipeLay || !pfnCreateComputePipes
        || !pfnCreateBuffer || !pfnGetBufMemReq || !pfnAllocMem || !pfnBindBufMem
        || !pfnCreateDescPool || !pfnAllocDescSets || !pfnUpdateDescSets
        || !pfnCreateCmdPool || !pfnAllocCmdBufs || !pfnCreateFence || !pfnGetPdMemProps
        || !pfnDestroyPipe || !pfnDestroyPipeLay || !pfnDestroyDsl || !pfnDestroyShaderMod
        || !pfnDestroyBuffer || !pfnFreeMemory || !pfnCmdFillBuffer || !pfnBeginCmdBuf
        || !pfnEndCmdBuf || !pfnGetQueue || !pfnQueueSubmit || !pfnWaitForFences
        || !pfnResetFences) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: PFN load failed");
        return failInit();
    }

    // Helper: compile GLSL → SPIR-V → VkShaderModule + DSL + PipelineLayout + VkPipeline.
    auto buildPipeline = [&](const char* tag, const char* glsl, int numBindings,
                              uint32_t pcSize,
                              VkShaderModule& outMod, VkDescriptorSetLayout& outDsl,
                              VkPipelineLayout& outPL, VkPipeline& outPipe) -> bool {
        outMod = VK_NULL_HANDLE; outDsl = VK_NULL_HANDLE;
        outPL = VK_NULL_HANDLE; outPipe = VK_NULL_HANDLE;
        // §REVIEW-1215 R062：buildPipeline 中途失敗要清掉已建立的 shader module／DSL／layout／pipeline。
        auto cleanup = [&]() {
            if (outPipe && pfnDestroyPipe)             pfnDestroyPipe(m_Vulkan->device, outPipe, nullptr);
            if (outPL && pfnDestroyPipeLay)            pfnDestroyPipeLay(m_Vulkan->device, outPL, nullptr);
            if (outDsl && pfnDestroyDsl)               pfnDestroyDsl(m_Vulkan->device, outDsl, nullptr);
            if (outMod && pfnDestroyShaderMod)         pfnDestroyShaderMod(m_Vulkan->device, outMod, nullptr);
            outPipe = VK_NULL_HANDLE; outPL = VK_NULL_HANDLE;
            outDsl = VK_NULL_HANDLE; outMod = VK_NULL_HANDLE;
        };
        std::vector<uint32_t> spirv;
        ncnn::Option opt;
        if (ncnn::compile_spirv_module(glsl, opt, spirv) != 0 || spirv.empty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c %s: compile_spirv_module failed", tag);
            return false;
        }
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = spirv.size() * sizeof(uint32_t);
        smCi.pCode = spirv.data();
        if (pfnCreateShaderModule(m_Vulkan->device, &smCi, nullptr, &outMod) != VK_SUCCESS) {
            outMod = VK_NULL_HANDLE;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c %s: vkCreateShaderModule failed", tag);
            return false;
        }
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
        if (pfnCreateDsl(m_Vulkan->device, &dslCi, nullptr, &outDsl) != VK_SUCCESS) {
            outDsl = VK_NULL_HANDLE;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c %s: vkCreateDescriptorSetLayout failed", tag);
            cleanup();
            return false;
        }
        VkPushConstantRange pcRange = {};
        pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        pcRange.offset = 0;
        pcRange.size = pcSize;
        VkPipelineLayoutCreateInfo plCi = {};
        plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plCi.setLayoutCount = 1;
        plCi.pSetLayouts = &outDsl;
        plCi.pushConstantRangeCount = pcSize > 0 ? 1 : 0;
        plCi.pPushConstantRanges = pcSize > 0 ? &pcRange : nullptr;
        if (pfnCreatePipeLay(m_Vulkan->device, &plCi, nullptr, &outPL) != VK_SUCCESS) {
            outPL = VK_NULL_HANDLE;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c %s: vkCreatePipelineLayout failed", tag);
            cleanup();
            return false;
        }
        VkComputePipelineCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpCi.stage.module = outMod;
        cpCi.stage.pName = "main";
        cpCi.layout = outPL;
        if (pfnCreateComputePipes(m_Vulkan->device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &outPipe) != VK_SUCCESS) {
            outPipe = VK_NULL_HANDLE;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c %s: vkCreateComputePipelines failed", tag);
            cleanup();
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c %s: pipeline built (spv=%zu bytes, %d bindings, pc=%u bytes)",
                    tag, spirv.size() * sizeof(uint32_t), numBindings, pcSize);
        return true;
    };

    VkShaderModule meMod = VK_NULL_HANDLE; VkDescriptorSetLayout meDsl = VK_NULL_HANDLE;
    VkPipelineLayout mePL = VK_NULL_HANDLE; VkPipeline mePipe = VK_NULL_HANDLE;
    // §J.3.e.2.i.23 (v1.4.85) Pyramid — ME 4→5 bindings (binding 4 = ½ res MV),
    // push const 24→28 byte (uint hasHalfMvPredictor).  plvk standalone path
    // 不跑 pyramid; binding 4 stub-綁 prevMv 同 buffer, push const hasHalfMvPredictor=0.
    if (!buildPipeline("ME", kFrucMotionEstShaderGlsl, 5, 28, meMod, meDsl, mePL, mePipe)) {
        return failInit();
    }
    m_FrucMeShaderMod = meMod; m_FrucMeDsl = meDsl; m_FrucMePipeLay = mePL; m_FrucMePipeline = mePipe;

    VkShaderModule medMod = VK_NULL_HANDLE; VkDescriptorSetLayout medDsl = VK_NULL_HANDLE;
    VkPipelineLayout medPL = VK_NULL_HANDLE; VkPipeline medPipe = VK_NULL_HANDLE;
    if (!buildPipeline("Median", kFrucMvMedianShaderGlsl, 2, 16, medMod, medDsl, medPL, medPipe)) {
        return failInit();
    }
    m_FrucMedianShaderMod = medMod; m_FrucMedianDsl = medDsl; m_FrucMedianPipeLay = medPL; m_FrucMedianPipeline = medPipe;

    VkShaderModule warpMod = VK_NULL_HANDLE; VkDescriptorSetLayout warpDsl = VK_NULL_HANDLE;
    VkPipelineLayout warpPL = VK_NULL_HANDLE; VkPipeline warpPipe = VK_NULL_HANDLE;
    // §J.3.e.2.i.19 (v1.4.83) Phase B — Warp bumped 6→8 bindings (binding 6 =
    // fineMV, 7 = flag buf). Push const 36→40 byte (added uint hasFineMv).
    // plvk path doesn't run fine ME so binding 6/7 stub-綁 mvF/prevMv +
    // hasFineMv=0 — shader skips fine path.
    // §REVIEW-1103：warp shader 的 push constant 是 44 byte（§β.11.b 加了 edgeMvThreshold），原本這裡只給 40，
    // shader 讀到範圍外的值（未定義，多半是 0）→ smoothstep(0, 0, …) 未定義、補幀幀可能錯色；與 vkfruc.cpp 一致改 44。
    if (!buildPipeline("Warp", kFrucWarpShaderGlsl, 8, 44, warpMod, warpDsl, warpPL, warpPipe)) {
        return failInit();
    }
    m_FrucWarpShaderMod = warpMod; m_FrucWarpDsl = warpDsl; m_FrucWarpPipeLay = warpPL; m_FrucWarpPipeline = warpPipe;

    // === Allocate buffers ===
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(m_Vulkan->phys_device, &memProps);
    auto pickMemType = [&](uint32_t typeBits, VkMemoryPropertyFlags want) -> int {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want)
                return (int)i;
        }
        return -1;
    };
    auto allocBuf = [&](VkDeviceSize size, VkBufferUsageFlags usage,
                         VkBuffer& outBuf, VkDeviceMemory& outMem) -> bool {
        // §REVIEW-1215 R062：lambda 內任何一步失敗都要清掉自己已建立的 buffer／memory。
        outBuf = VK_NULL_HANDLE;
        outMem = VK_NULL_HANDLE;
        auto cleanup = [&]() {
            if (outBuf && pfnDestroyBuffer) pfnDestroyBuffer(m_Vulkan->device, outBuf, nullptr);
            if (outMem && pfnFreeMemory)    pfnFreeMemory(m_Vulkan->device, outMem, nullptr);
            outBuf = VK_NULL_HANDLE;
            outMem = VK_NULL_HANDLE;
        };
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (pfnCreateBuffer(m_Vulkan->device, &bci, nullptr, &outBuf) != VK_SUCCESS) {
            outBuf = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements memReq = {};
        pfnGetBufMemReq(m_Vulkan->device, outBuf, &memReq);
        int mti = pickMemType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mti < 0) { cleanup(); return false; }
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = memReq.size;
        mai.memoryTypeIndex = (uint32_t)mti;
        if (pfnAllocMem(m_Vulkan->device, &mai, nullptr, &outMem) != VK_SUCCESS) {
            outMem = VK_NULL_HANDLE;
            cleanup();
            return false;
        }
        if (pfnBindBufMem(m_Vulkan->device, outBuf, outMem, 0) != VK_SUCCESS) {
            cleanup();
            return false;
        }
        return true;
    };
    const VkDeviceSize sizeRGB = (VkDeviceSize)width * height * 3 * sizeof(float);
    const VkDeviceSize sizeMV  = (VkDeviceSize)mvW * mvH * 2 * sizeof(int);

    VkBuffer prevRgb = VK_NULL_HANDLE, mv = VK_NULL_HANDLE, mvF = VK_NULL_HANDLE,
             prevMv = VK_NULL_HANDLE, interpRgb = VK_NULL_HANDLE;
    VkDeviceMemory prevRgbMem = VK_NULL_HANDLE, mvMem = VK_NULL_HANDLE, mvFMem = VK_NULL_HANDLE,
                   prevMvMem = VK_NULL_HANDLE, interpRgbMem = VK_NULL_HANDLE;
    // §REVIEW-1215 R062：每成功一個就寫進成員，失敗時 failInit 會回收前幾個。
    if (!allocBuf(sizeRGB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, prevRgb, prevRgbMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: buffer alloc failed");
        return failInit();
    }
    m_FrucPrevRgbBuf = prevRgb; m_FrucPrevRgbBufMem = prevRgbMem;
    if (!allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, mv, mvMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: buffer alloc failed");
        return failInit();
    }
    m_FrucMvBuf = mv; m_FrucMvBufMem = mvMem;
    if (!allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, mvF, mvFMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: buffer alloc failed");
        return failInit();
    }
    m_FrucMvFilteredBuf = mvF; m_FrucMvFilteredMem = mvFMem;
    if (!allocBuf(sizeMV, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, prevMv, prevMvMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: buffer alloc failed");
        return failInit();
    }
    m_FrucPrevMvBuf = prevMv; m_FrucPrevMvMem = prevMvMem;
    if (!allocBuf(sizeRGB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, interpRgb, interpRgbMem)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: buffer alloc failed");
        return failInit();
    }
    m_FrucInterpRgbBuf = interpRgb; m_FrucInterpRgbMem = interpRgbMem;

    // === Descriptor pool: 3 sets × varying bindings = 5+2+8 = 15 storage-buffer descriptors ===
    // §J.3.e.2.i.23 (v1.4.85) Pyramid — ME bumped 4→5 bindings (+1 descriptor).
    VkDescriptorPoolSize pSize = {};
    pSize.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pSize.descriptorCount = 15;
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = 3;
    dpCi.poolSizeCount = 1;
    dpCi.pPoolSizes = &pSize;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    if (pfnCreateDescPool(m_Vulkan->device, &dpCi, nullptr, &descPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: vkCreateDescriptorPool failed");
        return failInit();
    }
    m_FrucDescPool = descPool;

    auto allocAndUpdateSet = [&](VkDescriptorSetLayout dsl,
                                  std::vector<VkBuffer> bufs,
                                  VkDescriptorSet& outDs) -> bool {
        VkDescriptorSetAllocateInfo asi = {};
        asi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        asi.descriptorPool = descPool;
        asi.descriptorSetCount = 1;
        asi.pSetLayouts = &dsl;
        if (pfnAllocDescSets(m_Vulkan->device, &asi, &outDs) != VK_SUCCESS) return false;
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
        pfnUpdateDescSets(m_Vulkan->device, (uint32_t)wr.size(), wr.data(), 0, nullptr);
        return true;
    };

    VkDescriptorSet meDs = VK_NULL_HANDLE, medDs = VK_NULL_HANDLE, warpDs = VK_NULL_HANDLE;
    // ME bindings: 0 prevRgb, 1 currRgb, 2 prevMv, 3 outMv,
    //              4 halfMv (v1.4.85 stub-prevMv since pyramid 不啟用).
    // Warp bindings: 0 prevRgb, 1 currRgb, 2 mvFiltered, 3 interpRgb,
    //               4 prevMv (v1.4.80 temporal), 5 bwdMv (v1.4.82 stub-prevMv),
    //               6 fineMv (v1.4.83 stub-mvF), 7 refineFlag (v1.4.83 stub-mvF).
    if (!allocAndUpdateSet(meDsl, { prevRgb, (VkBuffer)m_FrucNv12RgbBufRGB, prevMv, mv, prevMv }, meDs)
        || !allocAndUpdateSet(medDsl, { mv, mvF }, medDs)
        || !allocAndUpdateSet(warpDsl, { prevRgb, (VkBuffer)m_FrucNv12RgbBufRGB, mvF, interpRgb, prevMv, prevMv, mvF, mvF }, warpDs)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: descriptor set alloc/update failed");
        return failInit();
    }
    m_FrucMeDescSet = meDs; m_FrucMedianDescSet = medDs; m_FrucWarpDescSet = warpDs;

    // === Cmd buf + fence ===
    VkCommandPoolCreateInfo cpCi = {};
    cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpCi.queueFamilyIndex = m_Vulkan->queue_compute.index;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    if (pfnCreateCmdPool(m_Vulkan->device, &cpCi, nullptr, &cmdPool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: vkCreateCommandPool failed");
        return failInit();
    }
    m_FrucCmdPool = cmdPool;

    VkCommandBufferAllocateInfo cbAi = {};
    cbAi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAi.commandPool = cmdPool;
    cbAi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAi.commandBufferCount = 1;
    VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
    if (pfnAllocCmdBufs(m_Vulkan->device, &cbAi, &cmdBuf) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: vkAllocateCommandBuffers failed");
        return failInit();
    }
    m_FrucCmdBuf = cmdBuf;

    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (pfnCreateFence(m_Vulkan->device, &fci, nullptr, &fence) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: vkCreateFence failed");
        return failInit();
    }
    m_FrucFence = fence;

    // §REVIEW-1215 R062：DEVICE_LOCAL 記憶體初始內容未定義（不是規格保證的 0）；
    // 先 clear prevRGB／prevMv，避免第一幀 ME／warp 讀到垃圾 MV 與影像。
    {
        VkCommandBuffer clearCb = cmdBuf;
        VkCommandBufferBeginInfo clearBi = {};
        clearBi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        clearBi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        // §REVIEW-1215 R062：vkBeginCommandBuffer 只有兩個參數（原本多傳了 device，編不過）；begin／end 失敗就不送出
        if (pfnBeginCmdBuf(clearCb, &clearBi) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: clear vkBeginCommandBuffer failed");
            return failInit();
        }
        pfnCmdFillBuffer(clearCb, prevRgb, 0, VK_WHOLE_SIZE, 0);
        pfnCmdFillBuffer(clearCb, prevMv, 0, VK_WHOLE_SIZE, 0);
        if (pfnEndCmdBuf(clearCb) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: clear vkEndCommandBuffer failed");
            return failInit();
        }

        VkQueue clearQueue = VK_NULL_HANDLE;
        pfnGetQueue(m_Vulkan->device, m_Vulkan->queue_compute.index, 0, &clearQueue);
        VkSubmitInfo clearSi = {};
        clearSi.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        clearSi.commandBufferCount = 1;
        clearSi.pCommandBuffers = &clearCb;
        m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
        VkResult clearRes = pfnQueueSubmit(clearQueue, 1, &clearSi, fence);
        m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
        if (clearRes != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: clear submit rc=%d", (int)clearRes);
            return failInit();
        }
        if (pfnWaitForFences(m_Vulkan->device, 1, &fence, VK_TRUE, 5000ULL * 1000 * 1000) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: clear fence wait failed");
            return failInit();
        }
        pfnResetFences(m_Vulkan->device, 1, &fence);
    }

    m_FrucGenericReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.h.c init: PASS — pipelines/buffers/desc-sets ready "
                "(sizeRGB=%llu, sizeMV=%llu, descPool=%p, cmdBuf=%p, fence=%p)",
                (unsigned long long)sizeRGB, (unsigned long long)sizeMV,
                descPool, cmdBuf, fence);
    return true;
}

void PlVkRenderer::destroyFrucGenericResources()
{
    // §REVIEW-1215 R062：初始化中途失敗時 pipeline 可能還沒寫進 m_FrucMePipeline，
    // guard 要涵蓋所有可能已配置的資源（或 Disabled flag），不能只看 Ready／MePipeline。
    if (!m_FrucGenericReady && !m_FrucGenericDisabled
        && !m_FrucMePipeline && !m_FrucMedianPipeline && !m_FrucWarpPipeline
        && !m_FrucMeShaderMod && !m_FrucMedianShaderMod && !m_FrucWarpShaderMod
        && !m_FrucMeDsl && !m_FrucMedianDsl && !m_FrucWarpDsl
        && !m_FrucMePipeLay && !m_FrucMedianPipeLay && !m_FrucWarpPipeLay
        && !m_FrucPrevRgbBuf && !m_FrucPrevRgbBufMem
        && !m_FrucMvBuf && !m_FrucMvBufMem
        && !m_FrucMvFilteredBuf && !m_FrucMvFilteredMem
        && !m_FrucPrevMvBuf && !m_FrucPrevMvMem
        && !m_FrucInterpRgbBuf && !m_FrucInterpRgbMem
        && !m_FrucDescPool && !m_FrucCmdPool && !m_FrucCmdBuf && !m_FrucFence) {
        return;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.h.c destroyFrucGenericResources");
    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance ? m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name) : nullptr;
    };
    // §REVIEW-1215 R062：fence 逾時或 init 中途失敗時可能有在途命令，destroy 前先等 device idle。
    auto pfnDeviceWaitIdle = (PFN_vkDeviceWaitIdle)getDevProc("vkDeviceWaitIdle");
    if (pfnDeviceWaitIdle && m_Vulkan && m_Vulkan->device) {
        pfnDeviceWaitIdle(m_Vulkan->device);
    }
    auto pfnDestroyPipe   = (PFN_vkDestroyPipeline)getDevProc("vkDestroyPipeline");
    auto pfnDestroyPL     = (PFN_vkDestroyPipelineLayout)getDevProc("vkDestroyPipelineLayout");
    auto pfnDestroyDsl    = (PFN_vkDestroyDescriptorSetLayout)getDevProc("vkDestroyDescriptorSetLayout");
    auto pfnDestroyShader = (PFN_vkDestroyShaderModule)getDevProc("vkDestroyShaderModule");
    auto pfnDestroyBuf    = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
    auto pfnFreeMem       = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");
    auto pfnDestroyDescPool = (PFN_vkDestroyDescriptorPool)getDevProc("vkDestroyDescriptorPool");
    auto pfnDestroyCmdPool  = (PFN_vkDestroyCommandPool)getDevProc("vkDestroyCommandPool");
    auto pfnDestroyFence    = (PFN_vkDestroyFence)getDevProc("vkDestroyFence");
    if (m_Vulkan && m_Vulkan->device) {
        if (m_FrucFence && pfnDestroyFence)        pfnDestroyFence(m_Vulkan->device, (VkFence)m_FrucFence, nullptr);
        if (m_FrucCmdPool && pfnDestroyCmdPool)    pfnDestroyCmdPool(m_Vulkan->device, (VkCommandPool)m_FrucCmdPool, nullptr);
        if (m_FrucDescPool && pfnDestroyDescPool)  pfnDestroyDescPool(m_Vulkan->device, (VkDescriptorPool)m_FrucDescPool, nullptr);
        VkBuffer bufs[]   = { (VkBuffer)m_FrucPrevRgbBuf, (VkBuffer)m_FrucMvBuf, (VkBuffer)m_FrucMvFilteredBuf,
                              (VkBuffer)m_FrucPrevMvBuf, (VkBuffer)m_FrucInterpRgbBuf };
        VkDeviceMemory mems[] = { (VkDeviceMemory)m_FrucPrevRgbBufMem, (VkDeviceMemory)m_FrucMvBufMem,
                                  (VkDeviceMemory)m_FrucMvFilteredMem, (VkDeviceMemory)m_FrucPrevMvMem,
                                  (VkDeviceMemory)m_FrucInterpRgbMem };
        for (int i = 0; i < 5; i++) {
            if (bufs[i] && pfnDestroyBuf) pfnDestroyBuf(m_Vulkan->device, bufs[i], nullptr);
            if (mems[i] && pfnFreeMem)    pfnFreeMem(m_Vulkan->device, mems[i], nullptr);
        }
        VkPipeline pipes[] = { (VkPipeline)m_FrucMePipeline, (VkPipeline)m_FrucMedianPipeline, (VkPipeline)m_FrucWarpPipeline };
        VkPipelineLayout pls[] = { (VkPipelineLayout)m_FrucMePipeLay, (VkPipelineLayout)m_FrucMedianPipeLay, (VkPipelineLayout)m_FrucWarpPipeLay };
        VkDescriptorSetLayout dsls[] = { (VkDescriptorSetLayout)m_FrucMeDsl, (VkDescriptorSetLayout)m_FrucMedianDsl, (VkDescriptorSetLayout)m_FrucWarpDsl };
        VkShaderModule mods[] = { (VkShaderModule)m_FrucMeShaderMod, (VkShaderModule)m_FrucMedianShaderMod, (VkShaderModule)m_FrucWarpShaderMod };
        for (int i = 0; i < 3; i++) {
            if (pipes[i] && pfnDestroyPipe)    pfnDestroyPipe(m_Vulkan->device, pipes[i], nullptr);
            if (pls[i] && pfnDestroyPL)        pfnDestroyPL(m_Vulkan->device, pls[i], nullptr);
            if (dsls[i] && pfnDestroyDsl)      pfnDestroyDsl(m_Vulkan->device, dsls[i], nullptr);
            if (mods[i] && pfnDestroyShader)   pfnDestroyShader(m_Vulkan->device, mods[i], nullptr);
        }
    }
    m_FrucGenericReady = false; m_FrucGenericDisabled = false;
    m_FrucMePipeline = m_FrucMedianPipeline = m_FrucWarpPipeline = nullptr;
    m_FrucMeDsl = m_FrucMedianDsl = m_FrucWarpDsl = nullptr;
    m_FrucMePipeLay = m_FrucMedianPipeLay = m_FrucWarpPipeLay = nullptr;
    m_FrucMeShaderMod = m_FrucMedianShaderMod = m_FrucWarpShaderMod = nullptr;
    m_FrucMeDescSet = m_FrucMedianDescSet = m_FrucWarpDescSet = nullptr;
    m_FrucPrevRgbBuf = m_FrucMvBuf = m_FrucMvFilteredBuf = m_FrucPrevMvBuf = m_FrucInterpRgbBuf = nullptr;
    m_FrucPrevRgbBufMem = m_FrucMvBufMem = m_FrucMvFilteredMem = m_FrucPrevMvMem = m_FrucInterpRgbMem = nullptr;
    m_FrucDescPool = m_FrucCmdPool = m_FrucCmdBuf = m_FrucFence = nullptr;
}

// §J.3.e.2.h.c — record + submit the 3-stage compute chain.
// Pre: m_FrucNv12RgbBufRGB has been written this frame (via §J.3.e.2.c
// forward shader). prevRGB holds previous frame's RGB (filled by the
// previous call's post-pass copy, or zero on first call).
//
// Stages:
//   1. ME:     (prevRGB, currRGB=bufRGB, prevMV) → mv
//   2. Median: mv → mvFiltered
//   3. Warp:   (prevRGB, currRGB, mvFiltered) → interpRGB
//   4. Copy:   bufRGB → prevRGB  (for next frame)
//   5. Copy:   mvFiltered → prevMV (for next frame's temporal predictor)
bool PlVkRenderer::runFrucGenericComputePass(uint32_t width, uint32_t height)
{
    if (!m_FrucGenericReady) return false;

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    // §REVIEW-1215 R062：不要用函式內 static 快取 Vulkan dispatch，renderer 重建後 VkDevice 已換。
    auto pfnBegin       = (PFN_vkBeginCommandBuffer)getDevProc("vkBeginCommandBuffer");
    auto pfnEnd         = (PFN_vkEndCommandBuffer)getDevProc("vkEndCommandBuffer");
    auto pfnReset       = (PFN_vkResetCommandBuffer)getDevProc("vkResetCommandBuffer");
    auto pfnBarrier     = (PFN_vkCmdPipelineBarrier)getDevProc("vkCmdPipelineBarrier");
    auto pfnBindPipe    = (PFN_vkCmdBindPipeline)getDevProc("vkCmdBindPipeline");
    auto pfnBindDS      = (PFN_vkCmdBindDescriptorSets)getDevProc("vkCmdBindDescriptorSets");
    auto pfnPushC       = (PFN_vkCmdPushConstants)getDevProc("vkCmdPushConstants");
    auto pfnDispatch    = (PFN_vkCmdDispatch)getDevProc("vkCmdDispatch");
    auto pfnCopyBuf     = (PFN_vkCmdCopyBuffer)getDevProc("vkCmdCopyBuffer");
    auto pfnGetQueue    = (PFN_vkGetDeviceQueue)getDevProc("vkGetDeviceQueue");
    auto pfnSubmit      = (PFN_vkQueueSubmit)getDevProc("vkQueueSubmit");
    auto pfnWaitFences  = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    auto pfnResetFences = (PFN_vkResetFences)getDevProc("vkResetFences");

    VkCommandBuffer cb = (VkCommandBuffer)m_FrucCmdBuf;
    VkQueue queue = VK_NULL_HANDLE;
    pfnGetQueue(m_Vulkan->device, m_Vulkan->queue_compute.index, 0, &queue);

    pfnReset(cb, 0);
    VkCommandBufferBeginInfo bbi = {};
    bbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    pfnBegin(cb, &bbi);

    auto barrierBuf = [&](VkBuffer buf, VkAccessFlags src, VkAccessFlags dst,
                           VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
        VkBufferMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer = buf;
        b.size = VK_WHOLE_SIZE;
        pfnBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 1, &b, 0, nullptr);
    };

    // === Stage 1: ME ===
    // Inputs already up-to-date: bufRGB (just written by §J.3.e.2.c
    // shader on the SAME compute queue — implicit ordering not enough,
    // need explicit barrier).  prevRGB / prevMV either zero (first
    // frame) or written by this function's last invocation's post-copy.
    barrierBuf((VkBuffer)m_FrucNv12RgbBufRGB,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    // §REVIEW-1215 R062：prevRGB／prevMv 來自 init 的 vkCmdFillBuffer 或上一幀 post-copy（都是 TRANSFER_WRITE），
    // 進 ME／warp 前補上 TRANSFER_WRITE → SHADER_READ barrier。
    barrierBuf((VkBuffer)m_FrucPrevRgbBuf,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    barrierBuf((VkBuffer)m_FrucPrevMvBuf,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    pfnBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)m_FrucMePipeline);
    VkDescriptorSet meDs = (VkDescriptorSet)m_FrucMeDescSet;
    pfnBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)m_FrucMePipeLay,
              0, 1, &meDs, 0, nullptr);
    // §J.3.e.2.i.23 (v1.4.85) Pyramid — push const 28 byte: 6 uints.
    // hasHalfMvPredictor=0 (plvk standalone 不跑 pyramid).
    struct MePc {
        uint32_t frameWidth, frameHeight, blockSize, mvWidth, mvHeight, hasHalfMvPredictor;
    } mePc = { width, height, 8, m_FrucGenericMvWidth, m_FrucGenericMvHeight, 0 };
    pfnPushC(cb, (VkPipelineLayout)m_FrucMePipeLay,
             VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mePc), &mePc);
    pfnDispatch(cb,
                (m_FrucGenericMvWidth  + 7) / 8,
                (m_FrucGenericMvHeight + 7) / 8, 1);

    // === Stage 2: Median ===
    barrierBuf((VkBuffer)m_FrucMvBuf,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    pfnBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)m_FrucMedianPipeline);
    VkDescriptorSet medDs = (VkDescriptorSet)m_FrucMedianDescSet;
    pfnBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)m_FrucMedianPipeLay,
              0, 1, &medDs, 0, nullptr);
    struct MedPc { uint32_t mvWidth, mvHeight, _pad0, _pad1; }
        medPc = { m_FrucGenericMvWidth, m_FrucGenericMvHeight, 0, 0 };
    pfnPushC(cb, (VkPipelineLayout)m_FrucMedianPipeLay,
             VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(medPc), &medPc);
    pfnDispatch(cb,
                (m_FrucGenericMvWidth  + 7) / 8,
                (m_FrucGenericMvHeight + 7) / 8, 1);

    // === Stage 3: Warp ===
    barrierBuf((VkBuffer)m_FrucMvFilteredBuf,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    pfnBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)m_FrucWarpPipeline);
    VkDescriptorSet warpDs = (VkDescriptorSet)m_FrucWarpDescSet;
    pfnBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)m_FrucWarpPipeLay,
              0, 1, &warpDs, 0, nullptr);
    // §J.3.e.2.i.19 (v1.4.83) Phase B — push const 40-byte layout.  plvk path:
    // hasTemporalMv=1 (mvFiltered→prevMv copy exists), hasBackwardMv=0,
    // hasFineMv=0 (no fine ME pipeline on plvk standalone path).
    struct WarpPc {
        uint32_t frameWidth, frameHeight, mvBlockSize, mvWidth, mvHeight;
        float    blendFactor;
        float    tFraction;
        uint32_t hasTemporalMv;
        uint32_t hasBackwardMv;
        uint32_t hasFineMv;
        float    edgeMvThreshold;  // §REVIEW-1103：補上第 11 個欄位（44 byte），取值規則同 vkfruc.cpp
    } warpPc = { width, height, 8, m_FrucGenericMvWidth, m_FrucGenericMvHeight,
                 0.5f, 0.5f, 1u, 0u, 0u,
                 [&]() -> float {
                     auto* prefs = StreamingPreferences::get();
                     return (prefs && prefs->vkfrucEdgeMvThreshold > 0.0f) ? prefs->vkfrucEdgeMvThreshold : 8.0f;
                 }() };
    pfnPushC(cb, (VkPipelineLayout)m_FrucWarpPipeLay,
             VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(warpPc), &warpPc);
    pfnDispatch(cb, (width + 7) / 8, (height + 7) / 8, 1);

    // === Post-frame: copy bufRGB → prevRGB and mvFiltered → prevMV ===
    barrierBuf((VkBuffer)m_FrucNv12RgbBufRGB,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrierBuf((VkBuffer)m_FrucMvFilteredBuf,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // §REVIEW-1215 R062：ME／warp 上一個 stage 正在讀 prevRGB／prevMv，copy 覆寫前補 SHADER_READ → TRANSFER_WRITE。
    barrierBuf((VkBuffer)m_FrucPrevRgbBuf,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrierBuf((VkBuffer)m_FrucPrevMvBuf,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    {
        VkBufferCopy c = {};
        c.size = (VkDeviceSize)width * height * 3 * sizeof(float);
        pfnCopyBuf(cb, (VkBuffer)m_FrucNv12RgbBufRGB, (VkBuffer)m_FrucPrevRgbBuf, 1, &c);
        c.size = (VkDeviceSize)m_FrucGenericMvWidth * m_FrucGenericMvHeight * 2 * sizeof(int);
        pfnCopyBuf(cb, (VkBuffer)m_FrucMvFilteredBuf, (VkBuffer)m_FrucPrevMvBuf, 1, &c);
    }
    // §REVIEW-1215 R062：post-copy 的 transfer write 要對下一次 invocation 的 shader read 可見。
    barrierBuf((VkBuffer)m_FrucPrevRgbBuf,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    barrierBuf((VkBuffer)m_FrucPrevMvBuf,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    pfnEnd(cb);

    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
    VkResult subRes = pfnSubmit(queue, 1, &si, (VkFence)m_FrucFence);
    m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
    if (subRes != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c run: vkQueueSubmit rc=%d", (int)subRes);
        // §REVIEW-1215 R062：提交失敗後停用 generic FRUC，避免下一次重用可能仍在途的 cmd buffer／fence。
        m_FrucGenericReady = false;
        m_FrucGenericDisabled = true;
        return false;
    }
    VkFence fence = (VkFence)m_FrucFence;
    if (pfnWaitFences(m_Vulkan->device, 1, &fence, VK_TRUE, 1000ULL * 1000 * 1000) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c run: fence wait failed");
        // §REVIEW-1215 R062：fence 逾時時不要下一次 reset／重提交同一 cmd buffer，停用並留待 destroy 前 device wait。
        m_FrucGenericReady = false;
        m_FrucGenericDisabled = true;
        return false;
    }
    pfnResetFences(m_Vulkan->device, 1, &fence);

    ++m_FrucGenericFrameCount;
    if (m_FrucGenericFrameCount == 1 || (m_FrucGenericFrameCount % 60) == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.h.c run: frame#%llu OK (interp ready in m_FrucInterpRgbBuf)",
                    (unsigned long long)m_FrucGenericFrameCount);
    }
    return true;
}

void PlVkRenderer::destroyRifeModel()
{
    if (!m_RifeReady && !m_RifeNet
        && !m_RifeRgbInHostBuf && !m_RifeRgbOutHostBuf
        && !m_RifeWarmupThread.joinable()) return;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) destroyRifeModel");

    // Join the warm-up thread before tearing down m_RifeNet — the thread holds
    // an Extractor that references the Net's pipelines.  Worst case: blocks
    // for the remaining warm-up time (≤4s).
    if (m_RifeWarmupThread.joinable()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.e2 (Path B) destroyRifeModel: joining warm-up thread");
        m_RifeWarmupThread.join();
    }
    m_RifeWarmupComplete.store(false, std::memory_order_release);

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance ? m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name) : nullptr;
    };
    auto pfnUnmap   = (PFN_vkUnmapMemory)getDevProc("vkUnmapMemory");
    auto pfnDestBuf = (PFN_vkDestroyBuffer)getDevProc("vkDestroyBuffer");
    auto pfnFreeMem = (PFN_vkFreeMemory)getDevProc("vkFreeMemory");

    if (m_Vulkan && m_Vulkan->device) {
        if (m_RifeRgbInHostBufMem && pfnUnmap)   pfnUnmap(m_Vulkan->device, (VkDeviceMemory)m_RifeRgbInHostBufMem);
        if (m_RifeRgbInHostBuf && pfnDestBuf)    pfnDestBuf(m_Vulkan->device, (VkBuffer)m_RifeRgbInHostBuf, nullptr);
        if (m_RifeRgbInHostBufMem && pfnFreeMem) pfnFreeMem(m_Vulkan->device, (VkDeviceMemory)m_RifeRgbInHostBufMem, nullptr);

        if (m_RifeRgbOutHostBufMem && pfnUnmap)   pfnUnmap(m_Vulkan->device, (VkDeviceMemory)m_RifeRgbOutHostBufMem);
        if (m_RifeRgbOutHostBuf && pfnDestBuf)    pfnDestBuf(m_Vulkan->device, (VkBuffer)m_RifeRgbOutHostBuf, nullptr);
        if (m_RifeRgbOutHostBufMem && pfnFreeMem) pfnFreeMem(m_Vulkan->device, (VkDeviceMemory)m_RifeRgbOutHostBufMem, nullptr);
    }
    m_RifeRgbInHostBuf = nullptr; m_RifeRgbInHostBufMem = nullptr; m_RifeRgbInHostMapped = nullptr;
    m_RifeRgbOutHostBuf = nullptr; m_RifeRgbOutHostBufMem = nullptr; m_RifeRgbOutHostMapped = nullptr;

    m_RifePrevMat.release();
    m_RifeTimestepMat.release();
    m_RifeNet.reset();
    m_RifeReady = false;
    m_RifeDisabled = false;
    m_RifeHasPrevFrame = false;
}

bool PlVkRenderer::runNv12RgbProbe(AVVkFrame* vkFrame, AVFrame* frame)
{
    if (m_FrucNv12RgbDisabled) return false;
    // §REVIEW-1215 R062：非 NV12（如 10-bit P010）或跨 family exclusive 來源不能進固定 8-bit NV12 的緩衝區路徑。
    if (!frucFrameSupported(frame, vkFrame)) return false;
    if (!m_FrucNv12RgbReady) {
        if (!initFrucNv12RgbResources((uint32_t)frame->width, (uint32_t)frame->height)) {
            return false;
        }
    }
    if (!vkFrame || !vkFrame->img[0]) return false;

    // §J.3.e.2.c2 — per-frame dispatch:
    //   1. plane-0 / plane-1 layout transition origLayout → TRANSFER_SRC_OPTIMAL
    //   2. vkCmdCopyImageToBuffer × 2 (Y plane → bufY, UV plane → bufUV)
    //   3. buffer barrier (TRANSFER_WRITE → SHADER_READ on bufY/bufUV)
    //   4. dispatch NV12→RGB compute (writes bufRGB)
    //   5. buffer barrier (SHADER_WRITE → TRANSFER_READ on bufRGB)
    //   6. vkCmdCopyBuffer (3 plane center-pixel floats → host buf)
    //   7. plane-0 / plane-1 layout transition back to origLayout
    //   8. submit on compute queue with AVVkFrame.sem timeline wait/signal
    //   9. wait fence, map host buf, log RGB & compare to §J.3.e.2.b CPU result.

    auto getDevProc = [&](const char* name) -> PFN_vkVoidFunction {
        return m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, name);
    };
    // §REVIEW-1215 R062：不要用函式內 static 快取 Vulkan dispatch，renderer 重建後 VkDevice 已換。
    auto pfnBegin       = (PFN_vkBeginCommandBuffer)getDevProc("vkBeginCommandBuffer");
    auto pfnEnd         = (PFN_vkEndCommandBuffer)getDevProc("vkEndCommandBuffer");
    auto pfnReset       = (PFN_vkResetCommandBuffer)getDevProc("vkResetCommandBuffer");
    auto pfnBarrier     = (PFN_vkCmdPipelineBarrier)getDevProc("vkCmdPipelineBarrier");
    auto pfnCopyImgBuf  = (PFN_vkCmdCopyImageToBuffer)getDevProc("vkCmdCopyImageToBuffer");
    auto pfnCopyBuf     = (PFN_vkCmdCopyBuffer)getDevProc("vkCmdCopyBuffer");
    auto pfnBindPipe    = (PFN_vkCmdBindPipeline)getDevProc("vkCmdBindPipeline");
    auto pfnBindDS      = (PFN_vkCmdBindDescriptorSets)getDevProc("vkCmdBindDescriptorSets");
    auto pfnPushC       = (PFN_vkCmdPushConstants)getDevProc("vkCmdPushConstants");
    auto pfnDispatch    = (PFN_vkCmdDispatch)getDevProc("vkCmdDispatch");
    auto pfnGetQueue    = (PFN_vkGetDeviceQueue)getDevProc("vkGetDeviceQueue");
    auto pfnSubmit      = (PFN_vkQueueSubmit)getDevProc("vkQueueSubmit");
    auto pfnWaitFences  = (PFN_vkWaitForFences)getDevProc("vkWaitForFences");
    auto pfnResetFences = (PFN_vkResetFences)getDevProc("vkResetFences");
    auto pfnMap         = (PFN_vkMapMemory)getDevProc("vkMapMemory");
    auto pfnUnmap       = (PFN_vkUnmapMemory)getDevProc("vkUnmapMemory");
    if (!pfnBegin || !pfnEnd || !pfnReset || !pfnBarrier || !pfnCopyImgBuf || !pfnCopyBuf
        || !pfnBindPipe || !pfnBindDS || !pfnPushC || !pfnDispatch || !pfnGetQueue
        || !pfnSubmit || !pfnWaitFences || !pfnResetFences || !pfnMap || !pfnUnmap) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 probe: missing PFN");
        m_FrucNv12RgbDisabled = true;
        return false;
    }

    VkCommandBuffer cb   = (VkCommandBuffer)m_FrucNv12RgbCmdBuf;
    VkImage         img  = (VkImage)vkFrame->img[0];
    VkImageLayout   orig = vkFrame->layout[0];
    const uint32_t  W    = m_FrucNv12RgbWidth;
    const uint32_t  H    = m_FrucNv12RgbHeight;

    pfnReset(cb, 0);
    VkCommandBufferBeginInfo bbi = {};
    bbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfnBegin(cb, &bbi);

    auto buildImgBarrier = [&](VkImageAspectFlags aspect, VkImageLayout oldL, VkImageLayout newL,
                                VkAccessFlags srcA, VkAccessFlags dstA) -> VkImageMemoryBarrier {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcA;
        b.dstAccessMask = dstA;
        b.oldLayout = oldL;
        b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange.aspectMask = aspect;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        return b;
    };

    // Step 1: orig → TRANSFER_SRC for both planes.
    VkImageMemoryBarrier toSrc[2] = {
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, orig, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, orig, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
    };
    pfnBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, toSrc);

    // Step 2: vkCmdCopyImageToBuffer × 2.  Plane 0 is W×H (R8 / 1 byte each).
    // Plane 1 is (W/2)×(H/2) of R8G8 (2 bytes each → W*H/2 bytes total).
    VkBufferImageCopy regY = {};
    regY.imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    regY.imageSubresource.layerCount = 1;
    regY.imageExtent = {W, H, 1};
    pfnCopyImgBuf(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  (VkBuffer)m_FrucNv12RgbBufY, 1, &regY);

    VkBufferImageCopy regUV = {};
    regUV.imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    regUV.imageSubresource.layerCount = 1;
    regUV.imageExtent = {W / 2, H / 2, 1};
    pfnCopyImgBuf(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  (VkBuffer)m_FrucNv12RgbBufUV, 1, &regUV);

    // Step 3: buffer barrier (TRANSFER_WRITE → SHADER_READ on bufY/bufUV).
    VkBufferMemoryBarrier bufBar1[2] = {};
    bufBar1[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bufBar1[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bufBar1[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bufBar1[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar1[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar1[0].buffer = (VkBuffer)m_FrucNv12RgbBufY;
    bufBar1[0].size = VK_WHOLE_SIZE;
    bufBar1[1] = bufBar1[0];
    bufBar1[1].buffer = (VkBuffer)m_FrucNv12RgbBufUV;
    pfnBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               0, 0, nullptr, 2, bufBar1, 0, nullptr);

    // Step 4: dispatch NV12→RGB compute shader.
    pfnBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)m_FrucNv12RgbVkPipeline);
    VkDescriptorSet dSet = (VkDescriptorSet)m_FrucNv12RgbDescSet;
    pfnBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
              (VkPipelineLayout)m_FrucNv12RgbVkPipeLay,
              0, 1, &dSet, 0, nullptr);
    int pushVals[2] = {(int)W, (int)H};
    pfnPushC(cb, (VkPipelineLayout)m_FrucNv12RgbVkPipeLay, VK_SHADER_STAGE_COMPUTE_BIT,
             0, sizeof(pushVals), pushVals);
    const uint32_t gx = (W + 7) / 8;
    const uint32_t gy = (H + 7) / 8;
    pfnDispatch(cb, gx, gy, 1);

    // Step 5: buffer barrier (SHADER_WRITE → TRANSFER_READ + SHADER_READ on bufRGB).
    // dstAccessMask covers both consumers: §J.3.e.2.c2 vkCmdCopyBuffer host readback
    // (TRANSFER_READ) AND §J.3.e.2.d reverse pass (SHADER_READ).  dstStageMask
    // also widened to TRANSFER | COMPUTE_SHADER.
    VkBufferMemoryBarrier bufBar2 = {};
    bufBar2.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bufBar2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bufBar2.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    bufBar2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar2.buffer = (VkBuffer)m_FrucNv12RgbBufRGB;
    bufBar2.size = VK_WHOLE_SIZE;
    pfnBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               0, 0, nullptr, 1, &bufBar2, 0, nullptr);

    // Step 6: copy 3 plane center-pixel floats to host buffer.  Center pixel
    // index = (H/2) * W + (W/2).  Layout: planar [R-plane][G-plane][B-plane],
    // each plane W*H floats.  byteOffset_R = idx*4, byteOffset_G = idx*4 + W*H*4,
    // byteOffset_B = idx*4 + 2*W*H*4.
    const VkDeviceSize centerIdx = (VkDeviceSize)(H / 2) * W + (W / 2);
    const VkDeviceSize planeBytes = (VkDeviceSize)W * H * sizeof(float);
    VkBufferCopy bcRegions[3] = {};
    bcRegions[0].srcOffset = centerIdx * sizeof(float);
    bcRegions[0].dstOffset = 0;
    bcRegions[0].size = sizeof(float);
    bcRegions[1].srcOffset = centerIdx * sizeof(float) + planeBytes;
    bcRegions[1].dstOffset = sizeof(float);
    bcRegions[1].size = sizeof(float);
    bcRegions[2].srcOffset = centerIdx * sizeof(float) + 2 * planeBytes;
    bcRegions[2].dstOffset = 2 * sizeof(float);
    bcRegions[2].size = sizeof(float);
    pfnCopyBuf(cb, (VkBuffer)m_FrucNv12RgbBufRGB, (VkBuffer)m_FrucNv12RgbHostBuf,
               3, bcRegions);

    // §J.3.e.2.d — reverse pass + center pixel RGBA8 readback (gated PROBE4=1).
    // Reads bufRGB (already SHADER_READ-visible from Step 5 barrier), writes
    // RGBA8 storage image, then copies center texel to m_FrucRgbImgHostBuf.
    bool ranReverse = false;
    const char* probe4 = SDL_getenv("VIPLE_VK_FRUC_PROBE4");
    if (probe4 && SDL_atoi(probe4) != 0) {
        if (!m_FrucRgbImgReady && !m_FrucRgbImgDisabled) {
            initFrucRgbImgResources();
        }
        if (m_FrucRgbImgReady) {
            if (runRgbImgReversePass(cb, W, H)) {
                // Image now has fresh content in GENERAL layout.  Transition to
                // TRANSFER_SRC for readback, copy 1 RGBA8 texel, transition back.
                VkImageMemoryBarrier toSrc = {};
                toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                toSrc.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                // §J.3.e.2.g.C — probe diagnostic uses fixed slot 0.
                toSrc.image = (VkImage)m_FrucRgbImgImage[m_FrucRgbImgRingIdx % FRUC_RGB_IMG_RING];
                toSrc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                toSrc.subresourceRange.levelCount = 1;
                toSrc.subresourceRange.layerCount = 1;
                pfnBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &toSrc);

                VkBufferImageCopy regCenter = {};
                regCenter.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                regCenter.imageSubresource.layerCount = 1;
                regCenter.imageOffset = {(int32_t)(W / 2), (int32_t)(H / 2), 0};
                regCenter.imageExtent = {1, 1, 1};
                pfnCopyImgBuf(cb, (VkImage)m_FrucRgbImgImage[m_FrucRgbImgRingIdx % FRUC_RGB_IMG_RING], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              (VkBuffer)m_FrucRgbImgHostBuf, 1, &regCenter);

                VkImageMemoryBarrier toGen = toSrc;
                toGen.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                toGen.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                toGen.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                toGen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                pfnBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &toGen);

                ranReverse = true;
            }
        }
    }

    // Step 7: restore plane layouts.
    VkImageMemoryBarrier toOrig[2] = {
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_0_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, orig,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
        buildImgBarrier(VK_IMAGE_ASPECT_PLANE_1_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, orig,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT),
    };
    pfnBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               0, 0, nullptr, 0, nullptr, 2, toOrig);

    pfnEnd(cb);

    // Step 8: submit on compute queue with AVVkFrame.sem timeline wait/signal.
    VkQueue computeQueue = VK_NULL_HANDLE;
    pfnGetQueue(m_Vulkan->device, m_Vulkan->queue_compute.index, 0, &computeQueue);

    uint64_t waitVal   = vkFrame->sem_value[0];
    uint64_t signalVal = waitVal + 1;
    VkSemaphore sem    = vkFrame->sem[0];
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    VkTimelineSemaphoreSubmitInfo tlInfo = {};
    tlInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tlInfo.waitSemaphoreValueCount = 1;
    tlInfo.pWaitSemaphoreValues = &waitVal;
    tlInfo.signalSemaphoreValueCount = 1;
    tlInfo.pSignalSemaphoreValues = &signalVal;

    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tlInfo;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &sem;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &sem;

    auto t0 = std::chrono::high_resolution_clock::now();

    m_Vulkan->lock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);
    VkResult subRes = pfnSubmit(computeQueue, 1, &si, (VkFence)m_FrucNv12RgbFence);
    m_Vulkan->unlock_queue(m_Vulkan, m_Vulkan->queue_compute.index, 0);

    if (subRes != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 probe: vkQueueSubmit rc=%d", (int)subRes);
        m_FrucNv12RgbDisabled = true;
        return false;
    }
    vkFrame->sem_value[0] = signalVal;

    // Step 9: wait fence, map host buf, log + compare.
    VkFence fence = (VkFence)m_FrucNv12RgbFence;
    VkResult wr = pfnWaitFences(m_Vulkan->device, 1, &fence, VK_TRUE, /*1s*/ 1000ULL * 1000 * 1000);
    if (wr != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.c2 probe: vkWaitForFences rc=%d", (int)wr);
        m_FrucNv12RgbDisabled = true;
        return false;
    }
    pfnResetFences(m_Vulkan->device, 1, &fence);

    auto t1 = std::chrono::high_resolution_clock::now();
    double dispatchMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    void* mapped = nullptr;
    pfnMap(m_Vulkan->device, (VkDeviceMemory)m_FrucNv12RgbHostBufMem, 0, VK_WHOLE_SIZE, 0, &mapped);
    float r = 0, g = 0, b = 0;
    if (mapped) {
        const float* p = (const float*)mapped;
        r = p[0]; g = p[1]; b = p[2];
        pfnUnmap(m_Vulkan->device, (VkDeviceMemory)m_FrucNv12RgbHostBufMem);
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-FRUC] §J.3.e.2.c2 probe: PASS  %ux%u dispatch+readback=%.2fms  "
                "GPU center RGB (%.3f, %.3f, %.3f) — compare to §J.3.e.2.b CPU result",
                W, H, dispatchMs, r, g, b);

    if (ranReverse) {
        // Map §J.3.e.2.d host buf, log RGBA8, compare to scaled (*255) §J.3.e.2.c2 RGB.
        void* mapped2 = nullptr;
        pfnMap(m_Vulkan->device, (VkDeviceMemory)m_FrucRgbImgHostBufMem, 0, VK_WHOLE_SIZE, 0, &mapped2);
        uint8_t r8 = 0, g8 = 0, b8 = 0, a8 = 0;
        if (mapped2) {
            const uint8_t* q = (const uint8_t*)mapped2;
            r8 = q[0]; g8 = q[1]; b8 = q[2]; a8 = q[3];
            pfnUnmap(m_Vulkan->device, (VkDeviceMemory)m_FrucRgbImgHostBufMem);
        }
        // Expected RGBA8 from forward output (*255): ideally close to (r*255, g*255, b*255, 255).
        const int er = (int)(r * 255.0f + 0.5f), eg = (int)(g * 255.0f + 0.5f), eb = (int)(b * 255.0f + 0.5f);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VK-FRUC] §J.3.e.2.d probe: PASS  RGBA8 from VkImage (%u, %u, %u, %u) "
                    "vs expected (%d, %d, %d, 255) — delta(R/G/B)=(%d, %d, %d)",
                    (unsigned)r8, (unsigned)g8, (unsigned)b8, (unsigned)a8,
                    er, eg, eb,
                    (int)r8 - er, (int)g8 - eg, (int)b8 - eb);
    }
    return true;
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
    if (submitEndNs - m_PresentLastLogNs < 5000000000ULL) {
        return;
    }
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
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-PRESENT-Stats] cumul real=%u", m_PresentTotal);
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

    // §J.3.e.0 — AVVkFrame access probe.  When VIPLE_VK_FRUC_PROBE=1
    // env var is set, log the VkImage handles every 60 frames.  This
    // proves the hook point for FRUC integration: at this stage in
    // renderFrame, the AVFrame carries an AVVkFrame whose img[] array
    // points to fully-decoded VkImages on m_Vulkan->device.  §J.3.e.1+
    // will pass these handles to NCNN-Vulkan without any D3D11 bridge.
    if (frame->format == AV_PIX_FMT_VULKAN) {
        // VIPLE §perf — snapshot env vars once at first entry (magic static,
        // C++11 thread-safe init).  These probes are dev-only; the prior
        // per-frame SDL_getenv() × 3 + SDL_atoi() × 3 path burned ~40-80µs
        // per render call on hot streaming (60-120fps).  Snapshot reduces it
        // to a single bool load per frame.
        static const bool s_VkFrucProbeEnabled = []() {
            const char* p = SDL_getenv("VIPLE_VK_FRUC_PROBE");
            return p && SDL_atoi(p) != 0;
        }();
        static const bool s_VkFrucProbe2Enabled = []() {
            const char* p = SDL_getenv("VIPLE_VK_FRUC_PROBE2");
            return p && SDL_atoi(p) != 0;
        }();
        static const bool s_VkFrucProbe3Enabled = []() {
            const char* p = SDL_getenv("VIPLE_VK_FRUC_PROBE3");
            return p && SDL_atoi(p) != 0;
        }();

        if (s_VkFrucProbeEnabled) {
            static std::atomic<uint64_t> s_FrameCount{0};
            uint64_t n = s_FrameCount.fetch_add(1, std::memory_order_relaxed);
            if ((n % 60) == 0) {
                auto* vkFrame = (AVVkFrame*)frame->data[0];
                if (vkFrame) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VK-FRUC] §J.3.e.0 frame#%llu AVVkFrame "
                                "img[0]=%p img[1]=%p layout[0]=%d layout[1]=%d "
                                "size=%dx%d sw_format=%d",
                                (unsigned long long)n,
                                (void*)vkFrame->img[0], (void*)vkFrame->img[1],
                                (int)vkFrame->layout[0], (int)vkFrame->layout[1],
                                frame->width, frame->height, (int)frame->format);
                }
            }
        }

        // §J.3.e.2.a — layout transition + 1-pixel readback probe.  Independent
        // of §J.3.e.0 (different env var).  Validates cross-queue-family ownership
        // transfer + VIDEO_DECODE_DPB → TRANSFER_SRC_OPTIMAL — primitive for
        // §J.3.e.2.b/c NV12→RGB compute shader.
        if (s_VkFrucProbe2Enabled) {
            static std::atomic<uint64_t> s_Probe2FrameCount{0};
            uint64_t n = s_Probe2FrameCount.fetch_add(1, std::memory_order_relaxed);
            // First probe at frame 30 (give decoder time to stabilise),
            // then every 60 frames.
            if (n == 30 || (n > 30 && ((n - 30) % 60) == 0)) {
                auto* vkFrame = (AVVkFrame*)frame->data[0];
                if (frucFrameSupported(frame, vkFrame)) {
                    runLayoutTransitionProbe(vkFrame, frame);
                }
            }
        }

        // §J.3.e.2.c — NV12→RGB compute pipeline + per-frame dispatch probe.
        // Gated on VIPLE_VK_FRUC_PROBE3=1 + VIPLE_PLVK_NCNN_HANDOFF=1.
        // First fire at frame 30 (init + first dispatch), then every 60 frames
        // after.  Per-instance counter so test-decode + reconnect cycles each
        // get a fresh window.
        if (s_VkFrucProbe3Enabled && m_NcnnExternalReady) {
            auto* vkFrame = (AVVkFrame*)frame->data[0];
            // §REVIEW-1215 R062：10-bit 或跨 family exclusive 幀不要進固定 8-bit NV12 探測路徑。
            if (frucFrameSupported(frame, vkFrame)) {
                ++m_FrucNv12RgbFrameCount;
                uint64_t n = m_FrucNv12RgbFrameCount;
                if (n == 30 || (n > 30 && ((n - 30) % 60) == 0)) {
                    runNv12RgbProbe(vkFrame, frame);
                }
            }
        }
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

    // §J.3.e.2.e1b — when VIPLE_VK_FRUC_OUTPUT_OVERRIDE=1 and our pl_tex /
    // override resources are ready, run forward+reverse compute every frame
    // and use our wrapped RGBA8 VkImage as the pl_render_image source.  This
    // proves the end-to-end pipeline (NV12→RGB→VkImage→swapchain) without
    // RIFE yet — §J.3.e.2.e2 will insert the RIFE forward in between.
    pl_frame ourFrame = {};
    bool useOverride = false;
    pl_tex heldTex = nullptr;
    // [VIPLE-PERF] Cache env var as static const — renderFrame runs at
    // 60-120 fps; SDL_getenv is a process-env scan on some platforms.
    static const bool s_outputOverride = [] {
        const char* e = SDL_getenv("VIPLE_VK_FRUC_OUTPUT_OVERRIDE");
        return e && SDL_atoi(e) != 0;
    }();
    static const bool s_rifeOverride = [] {
        const char* e = SDL_getenv("VIPLE_VK_FRUC_RIFE");
        return e && SDL_atoi(e) != 0;
    }();
    // §J.3.e.2.e2 Path B: dropped the `&& m_NcnnExternalReady` gate that the
    // pre-Path-B code used as a proxy for "ncnn ready".  Path B's initRifeModel
    // tears down the §J.3.e.1.d external handoff (sets m_NcnnExternalReady=false)
    // and switches ncnn to internal vkdev mode; without removing this gate the
    // override would run for frame#0 (which lazy-init'd RIFE) and then silently
    // skip every subsequent frame because the teardown invalidated the gate.
    // The override pipeline itself (NV12→RGB→VkImage compute) doesn't need ncnn
    // — only the RIFE Phase B does, and runFrucOverridePassWithRife checks
    // m_RifeReady internally.  Pass-through fallback (runFrucOverridePass)
    // doesn't touch ncnn at all.
    AVVkFrame* vkFrame = (frame->format == AV_PIX_FMT_VULKAN && frame->data[0])
        ? (AVVkFrame*)frame->data[0] : nullptr;
    // §REVIEW-1215 R062：override 固定用 8-bit NV12 的緩衝區與 shader；10-bit（P010）等格式一律回退一般 libplacebo 路徑。
    if (s_outputOverride && frucFrameSupported(frame, vkFrame)) {
        // Lazy-init §J.3.e.2.c forward + §J.3.e.2.d reverse + §J.3.e.2.e1
        // wrap/override resources (normally gated behind probe env vars).
        if (!m_FrucNv12RgbReady && !m_FrucNv12RgbDisabled) {
            initFrucNv12RgbResources((uint32_t)frame->width, (uint32_t)frame->height);
        }
        if (m_FrucNv12RgbReady && !m_FrucRgbImgReady && !m_FrucRgbImgDisabled) {
            initFrucRgbImgResources();
        }
        // §J.3.e.2.e2a — when VIPLE_VK_FRUC_RIFE=1 set, also lazy-init RIFE
        // model + VkMats.  Forward use lands in §J.3.e.2.e2b.  Init is decoupled
        // from override: even with RIFE init failed, override still works as
        // pass-through (§J.3.e.2.e1b path).
        if (s_rifeOverride
            && m_FrucNv12RgbReady && !m_RifeReady && !m_RifeDisabled) {
            initRifeModel((uint32_t)frame->width, (uint32_t)frame->height);
        }
        // §J.3.e.2.e2d — if RIFE init succeeded, use RIFE-injected pass.
        // Otherwise (e.g. RIFE env var not set or load_model failed) fall through
        // to §J.3.e.2.e1b pass-through pipeline.
        bool dispatchOk = false;
        if (vkFrame && m_FrucOverrideReady && m_FrucRgbImgPlTex[0]) {
            // §J.3.e.2.g — only use the 3-phase RIFE-injected pass when RIFE
            // forward is actually going to fire this frame.  Otherwise the
            // single-cmd-buf forward+reverse path (runFrucOverridePass) is
            // both faster (no inter-phase host fence) and more reliable
            // (one cmd buf + one fence per frame avoids the Phase A/C
            // sync race documented in §J.3.e.2.f benchmark).
            //
            // RIFE forward fires only when:
            //   (a) m_RifeReady (init succeeded)
            //   (b) m_RifeWarmupComplete (async pipeline cache primed)
            //   (c) m_RifeHasPrevFrame (prev frame stashed for interp)
            // Any of those false → pass-through via runFrucOverridePass.
            const bool wantRifeFrame = m_RifeReady
                && m_RifeWarmupComplete.load(std::memory_order_acquire)
                && m_RifeHasPrevFrame;
            if (wantRifeFrame) {
                dispatchOk = runFrucOverridePassWithRife(vkFrame, frame);
            } else {
                dispatchOk = runFrucOverridePass(vkFrame, frame);
                // Even when running pass-through, if RIFE init succeeded but
                // warmup hasn't completed, we still need to capture curr
                // into m_RifePrevMat at the moment warmup finishes so the
                // first RIFE-active frame has a valid prev to interpolate
                // against.  The dispatchOk path above doesn't touch
                // m_RifePrevMat; the WithRife path will set it on first
                // call.  Acceptable: first interp frame after warmup will
                // be a real frame (no interp), then subsequent frames
                // interp normally.
                (void)0;
            }
        }
        if (dispatchOk) {
            // §REVIEW-1215 R062：不修——ring 深度 2 是否保證 slot N-2 已不再被 graphics queue 取樣，要看 libplacebo
            // swapchain 的同步保證（原始碼不在 repo）；只在設了環境變數的實驗路徑才走，沒有實測依據不加跨幀相依
            // §J.3.e.2.g.C v2 — disposable wrap per frame.  Release the
            // long-lived ring wrap immediately, re-wrap from scratch.
            // libplacebo treats each fresh wrap as a brand-new pl_tex
            // with its own internal lifetime, so the cross-frame
            // ownership timeline issue (release/hold sem signal value
            // mismatch) doesn't apply.  CPU cost ≈ a struct alloc per
            // frame.  Underlying VkImage is unchanged — we cycle the
            // wrap, not the storage.
            const uint32_t slot = m_FrucRgbImgRingIdx % FRUC_RGB_IMG_RING;
            // Tear down whatever wrap was sitting in this slot from
            // previous use of the same ring index.  pl_tex_destroy
            // doesn't touch the underlying VkImage.
            if (m_FrucRgbImgPlTex[slot]) {
                pl_tex oldTex = (pl_tex)m_FrucRgbImgPlTex[slot];
                pl_tex_destroy(m_Vulkan->gpu, &oldTex);
                m_FrucRgbImgPlTex[slot] = nullptr;
            }
            pl_vulkan_wrap_params wrapParams = {};
            wrapParams.image  = (VkImage)m_FrucRgbImgImage[slot];
            wrapParams.width  = (int)m_FrucNv12RgbWidth;
            wrapParams.height = (int)m_FrucNv12RgbHeight;
            wrapParams.format = VK_FORMAT_R8G8B8A8_UNORM;
            wrapParams.usage  = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                              | VK_IMAGE_USAGE_SAMPLED_BIT;
            wrapParams.debug_tag = PL_DEBUG_TAG;
            pl_tex freshTex = pl_vulkan_wrap(m_Vulkan->gpu, &wrapParams);
            if (!freshTex) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-FRUC] §J.3.e.2.g.C: per-frame pl_vulkan_wrap failed");
                useOverride = false;
                goto skipOverride;
            }
            m_FrucRgbImgPlTex[slot] = const_cast<void*>(static_cast<const void*>(freshTex));
            heldTex = freshTex;
            // Tell libplacebo the image is GENERAL layout, ours-no-longer.
            // No semaphore: we host-fenced inside run*OverridePass* so the
            // image content is already visible to any subsequent GPU work
            // libplacebo schedules.
            pl_vulkan_release_params relP = {};
            relP.tex = heldTex;
            relP.layout = VK_IMAGE_LAYOUT_GENERAL;
            relP.qf = VK_QUEUE_FAMILY_IGNORED;
            pl_vulkan_release_ex(m_Vulkan->gpu, &relP);

            // Build ourFrame from mappedFrame template, then override planes
            // to point at our single RGBA8 pl_tex.  Keep mappedFrame's color/
            // repr metadata so libplacebo's tone-mapping/dither stays sane —
            // but force repr.sys=RGB and repr.levels=FULL since our shader did
            // full-range YCbCr→RGB matrix.
            ourFrame = mappedFrame;
            ourFrame.num_planes = 1;
            ourFrame.planes[0] = {};
            ourFrame.planes[0].texture = heldTex;
            ourFrame.planes[0].components = 4;
            ourFrame.planes[0].component_mapping[0] = 0; // R
            ourFrame.planes[0].component_mapping[1] = 1; // G
            ourFrame.planes[0].component_mapping[2] = 2; // B
            ourFrame.planes[0].component_mapping[3] = 3; // A
            ourFrame.repr.sys = PL_COLOR_SYSTEM_RGB;
            ourFrame.repr.levels = PL_COLOR_LEVELS_FULL;
            useOverride = true;
        }
        skipOverride: ;  // §J.3.e.2.g.C v2 — bail target if per-frame wrap fails
    }

    const pl_frame* renderSrc = useOverride ? &ourFrame : &mappedFrame;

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

    // §J.3.e.2.g.C v2 — REMOVED pl_vulkan_hold_ex entirely.
    // Disposable wrap pattern: each renderFrame call wraps a fresh
    // pl_tex from the current ring slot's VkImage (above), uses it
    // for pl_render_image, then leaves it as libplacebo's responsibility
    // until the next time we touch this ring slot (which is RING frames
    // later — by then libplacebo's submit + present has long completed).
    // Next time we cycle back to this ring slot, we pl_tex_destroy the
    // stale wrap and re-create.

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
        recordPresentStats(submitBeginNs, presentStatsNowNs());
    }

#ifdef Q_OS_WIN32
    // On Windows, we swap buffers here instead of waitToRender()
    // to avoid some performance problems on Nvidia GPUs.
    pl_swapchain_swap_buffers(m_Swapchain);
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
