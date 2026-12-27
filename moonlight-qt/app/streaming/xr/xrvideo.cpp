// VipleStream 2.0 §VR M3a X2 — XrVideo 實作。設計見 xrvideo.h。

#include "xrvideo.h"
#include "xrsynthguard.h"  // §VR-SYNTH-GAP／BUSY／TEMPORAL：補幀的幾條純邏輯規則（header-only）

#include "xrdevknobs.h"  // §VR-YUV-DIRECT：--vr-yuv-direct（dev）
#include "xrphase.h"  // §VR-XRLOOP：相位換算（header-only）
#include "streaming/video/ffmpeg-renderers/plvk_common.h"
#include "streaming/vr/vrframemeta.h"
#include "streaming/vr/vrdualpair.h"  // §VR-DUAL-EYE：右眼掛在左眼那張 AVFrame 上（rightOf）
#include "streaming/vr/vrdualeye.h"  // §VR-DUAL-TILES：eyesFormTiles／tileDraw
#include "streaming/vr/vrposefallback.h"  // §VR-POSE-FB：沒有算圖姿態的那一張沿用上一個有效姿態
#include "streaming/video/pyrowave_decoder_bridge.h"  // §PYROWAVE-XR-ZC：PyroWaveVkInterop
#include "streaming/video/bitstreamdump.h"  // §VR-REC：開了 --dump-bitstream 時記下每一格顯示哪一張
#include "settings/streamingpreferences.h"  // §SHARPEN-COST：--vr-sharpen（dev）

#include <QFile>
#include <QImage>

#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstring>
#include <string>

#ifdef __linux__
#include <sys/prctl.h>  // §PERF-1113：PR_SET_TIMERSLACK（影像 render thread 的定時等待）
#endif
#ifdef Q_OS_ANDROID
#include <android/hardware_buffer.h>
#include <media/NdkImage.h>
#include <dlfcn.h>
#include "shaders/quad.vert.spv.h"
#include "shaders/quad.frag.spv.h"
#endif

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}

// Implementation in plvk_c.c
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/colorspace.h>  // §VR-UNWARP-YUV：pl_shader_decode_color／pl_shader_color_map
#include "xryuvdirect.h"  // §VR-YUV-DIRECT
#include "xrflatsynth.h"  // §FLAT-SYNTH：平面桌面補幀的向量邏輯

namespace {

void lockQueueCb(void* ctx, uint32_t, uint32_t)
{
    static_cast<XrContext*>(ctx)->queueMutex().lock();
}

void unlockQueueCb(void* ctx, uint32_t, uint32_t)
{
    static_cast<XrContext*>(ctx)->queueMutex().unlock();
}

// §PYROWAVE-XR-ZC：FFmpeg（hwcontext_vulkan）對共用 queue 的鎖，同一把 queueMutex
void avLockQueueCb(AVHWDeviceContext* dev, uint32_t, uint32_t)
{
    static_cast<XrContext*>(dev->user_opaque)->queueMutex().lock();
}

void avUnlockQueueCb(AVHWDeviceContext* dev, uint32_t, uint32_t)
{
    static_cast<XrContext*>(dev->user_opaque)->queueMutex().unlock();
}

// §VR-POSE-FB：只在 render thread（renderNewFrame）用；同時只有一個 XrVideo，換實例就重來
struct PoseFbState {
    const void* owner = nullptr;
    VrPoseFallback::Holder h;
    uint32_t lastRun = 0;
};
PoseFbState s_PoseFb;

uint64_t nowUs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count());
}

// §REVIEW-1127 qt_xr #12：持續失敗的 log 節流。第一次照印，之後最多每 10 秒印一次並附累計次數。
// 每個呼叫點一份（static），只在 render thread 用。
struct ThrottledFailLog {
    uint64_t total = 0;
    uint64_t lastLogUs = 0;
};
bool throttledFailShouldLog(ThrottledFailLog& t)
{
    t.total++;
    const uint64_t now = nowUs();
    if (t.total == 1 || now - t.lastLogUs >= 10000000ull) {
        t.lastLogUs = now;
        return true;
    }
    return false;
}

// §VR-GAME-MV（M-MV2）：採用外部遊戲 MV 之前要連續幾張都有（§8.3 的穩定期，借鑑 UEVR-AFW）。
// 中斷、RESET、網格或 frameStep 改變之後重新起算；之前一律走原本的 synthFlow。
constexpr uint32_t kExtMvWarmup = 30;
constexpr uint64_t kExtMvGapMs = 200;  // 這麼久沒有任何一張帶外部 MV 才算中斷
// §VR-GAMEMV-HOLD：重送的舊遊戲幀沿用上一筆外部遊戲 MV 續推的門檻
constexpr int kExtMvHoldMax = 2;              // 最多連續續推 2 張（n=1: k0=1, k1=1.5；n=2: k0=2, k1=2.5）
constexpr float kExtMvHoldMaxGain = 0.8f;     // 只在遊戲比串流慢（0 < gain < 0.8）時續推
constexpr float kExtMvHoldMinCosHalf = 0.9981f;  // 距上一張新遊戲幀的累積轉角 < 約 7°（cos(3.5°) ≈ 0.99813）

template <typename T>
T xrS(XrStructureType type)
{
    T s;
    std::memset(&s, 0, sizeof(s));
    s.type = type;
    return s;
}

const char* modeName(int m)
{
    switch (m) {
    case 1: return "srgb-mutable";
    case 2: return "rgba16f-linear";
    case 3: return "unorm8-linear";
    default: return "none";
    }
}

}  // namespace

#ifdef Q_OS_ANDROID
struct XrVideo::AhbImporter {
    static constexpr int kCacheCap = 32;

    struct CacheEntry {
        bool occupied = false;
        bool hasId = false;
        uint64_t id = 0;
        uintptr_t ptr = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t externalFormat = 0;
        uint64_t lastUsed = 0;
        AHardwareBuffer* buffer = nullptr;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };

    struct PushConst {
        float u0;
        float v0;
        float uScale;
        float vScale;
        int32_t linearize;
        int32_t pad0;
        int32_t pad1;
        int32_t pad2;
    };
    static_assert(sizeof(PushConst) == 32, "PushConst must match quad.frag");

    XrContext* ctx = nullptr;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t qf = 0;
    VkQueue queue = VK_NULL_HANDLE;

    PFN_vkGetPhysicalDeviceMemoryProperties pfnGetMemProps = nullptr;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID pfnGetAhbProps = nullptr;
    PFN_vkCreateSamplerYcbcrConversion pfnCreateYcbcr = nullptr;
    PFN_vkDestroySamplerYcbcrConversion pfnDestroyYcbcr = nullptr;

    PFN_vkDeviceWaitIdle pfnDeviceWaitIdle = nullptr;
    PFN_vkCreateImage pfnCreateImage = nullptr;
    PFN_vkDestroyImage pfnDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements pfnGetImageMemReq = nullptr;
    PFN_vkAllocateMemory pfnAllocateMemory = nullptr;
    PFN_vkFreeMemory pfnFreeMemory = nullptr;
    PFN_vkBindImageMemory pfnBindImageMemory = nullptr;
    PFN_vkCreateImageView pfnCreateImageView = nullptr;
    PFN_vkDestroyImageView pfnDestroyImageView = nullptr;
    PFN_vkCreateSampler pfnCreateSampler = nullptr;
    PFN_vkDestroySampler pfnDestroySampler = nullptr;
    PFN_vkCreateRenderPass pfnCreateRenderPass = nullptr;
    PFN_vkDestroyRenderPass pfnDestroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer pfnCreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer pfnDestroyFramebuffer = nullptr;
    PFN_vkCreateShaderModule pfnCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule pfnDestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout pfnCreateDescLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout pfnDestroyDescLayout = nullptr;
    PFN_vkCreatePipelineLayout pfnCreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout pfnDestroyPipelineLayout = nullptr;
    PFN_vkCreateGraphicsPipelines pfnCreateGraphicsPipelines = nullptr;
    PFN_vkDestroyPipeline pfnDestroyPipeline = nullptr;
    PFN_vkCreateDescriptorPool pfnCreateDescPool = nullptr;
    PFN_vkDestroyDescriptorPool pfnDestroyDescPool = nullptr;
    PFN_vkAllocateDescriptorSets pfnAllocateDescSets = nullptr;
    PFN_vkUpdateDescriptorSets pfnUpdateDescSets = nullptr;
    PFN_vkCreateCommandPool pfnCreateCmdPool = nullptr;
    PFN_vkDestroyCommandPool pfnDestroyCmdPool = nullptr;
    PFN_vkAllocateCommandBuffers pfnAllocateCmdBufs = nullptr;
    PFN_vkBeginCommandBuffer pfnBeginCmdBuf = nullptr;
    PFN_vkEndCommandBuffer pfnEndCmdBuf = nullptr;
    PFN_vkResetCommandBuffer pfnResetCmdBuf = nullptr;
    PFN_vkCreateFence pfnCreateFence = nullptr;
    PFN_vkDestroyFence pfnDestroyFence = nullptr;
    PFN_vkWaitForFences pfnWaitForFences = nullptr;
    PFN_vkResetFences pfnResetFences = nullptr;
    PFN_vkCmdPipelineBarrier pfnCmdPipelineBarrier = nullptr;
    PFN_vkCmdBeginRenderPass pfnCmdBeginRenderPass = nullptr;
    PFN_vkCmdBindPipeline pfnCmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets pfnCmdBindDescSets = nullptr;
    PFN_vkCmdSetViewport pfnCmdSetViewport = nullptr;
    PFN_vkCmdSetScissor pfnCmdSetScissor = nullptr;
    PFN_vkCmdPushConstants pfnCmdPushConstants = nullptr;
    PFN_vkCmdDraw pfnCmdDraw = nullptr;
    PFN_vkCmdEndRenderPass pfnCmdEndRenderPass = nullptr;
    PFN_vkQueueSubmit pfnQueueSubmit = nullptr;

    typedef int (*PfnAhbGetId)(const AHardwareBuffer*, uint64_t*);
    PfnAhbGetId pfnGetId = nullptr;
    bool resolvedGetId = false;

    struct EyeSlot {
        bool initialized = false;

        VkSamplerYcbcrConversion conversion = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorPool descPool = VK_NULL_HANDLE;
        VkDescriptorSet descSet = VK_NULL_HANDLE;
        VkCommandPool cmdPool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;

        bool formatReady = false;
        bool useYcbcr = false;
        uint64_t boundExternalFormat = 0;
        VkFormat boundVkFormat = VK_FORMAT_UNDEFINED;

        CacheEntry cache[kCacheCap] = {};
        uint64_t cacheTick = 0;

        // Intermediate concrete RGBA8 texture shared with libplacebo via pl_vulkan_wrap
        VkImage targetImage = VK_NULL_HANDLE;
        VkDeviceMemory targetMem = VK_NULL_HANDLE;
        VkImageView targetView = VK_NULL_HANDLE;
        VkFramebuffer targetFb = VK_NULL_HANDLE;
        pl_tex targetTex = nullptr;
        uint32_t targetW = 0;
        uint32_t targetH = 0;
        bool targetHeld = false;
        // §REVIEW-1213 M20：上一次 map 等 fence 逾時，GPU 可能還在跑那張 command buffer（還在寫 targetTex、讀 descriptor set）。
        // 這時不能 reset fence／command buffer，也不能改寫 descriptor；下一次 map 先確認 fence 已經 signal 才繼續
        bool fencePending = false;
        VkSemaphore holdSem = VK_NULL_HANDLE;
        uint64_t holdSemVal = 0;
    };

    VkRenderPass renderPass = VK_NULL_HANDLE;
    EyeSlot eyeSlots[VrDualEye::kAhbEyeCount] = {};

    bool loggedGetId = false;
    bool loggedFirstAhb = false;
    bool loggedBadCrop = false;
    bool loggedNoChroma = false;
    bool loggedDualSlot = false;
    bool loggedDualInitFail = false;

    static bool ahbUsesYcbcr(const VkAndroidHardwareBufferFormatPropertiesANDROID& props)
    {
        return props.format == VK_FORMAT_UNDEFINED ||
               props.suggestedYcbcrModel != VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
    }

    static bool legalChromaOffset(VkChromaLocation suggested, VkFormatFeatureFlags features, VkChromaLocation* out)
    {
        const bool midpoint = (features & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT) != 0;
        const bool cosited = (features & VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT) != 0;
        if (suggested == VK_CHROMA_LOCATION_MIDPOINT && midpoint) {
            *out = VK_CHROMA_LOCATION_MIDPOINT;
            return true;
        }
        if (suggested == VK_CHROMA_LOCATION_COSITED_EVEN && cosited) {
            *out = VK_CHROMA_LOCATION_COSITED_EVEN;
            return true;
        }
        if (midpoint) {
            *out = VK_CHROMA_LOCATION_MIDPOINT;
            return true;
        }
        if (cosited) {
            *out = VK_CHROMA_LOCATION_COSITED_EVEN;
            return true;
        }
        return false;
    }

    int pickMemoryType(uint32_t bits) const
    {
        VkPhysicalDeviceMemoryProperties props = {};
        pfnGetMemProps(physDev, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if (bits & (1u << i)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    VkShaderModule makeShader(const unsigned char* code, unsigned len, const char* name) const
    {
        if (code == nullptr || len < 4 || (len % 4) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] invalid SPIR-V %s len=%u", name, len);
            return VK_NULL_HANDLE;
        }
        std::vector<uint32_t> aligned((len + 3u) / 4u);
        std::memcpy(aligned.data(), code, len);
        VkShaderModuleCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = len;
        ci.pCode = aligned.data();
        VkShaderModule mod = VK_NULL_HANDLE;
        const VkResult r = pfnCreateShaderModule(dev, &ci, nullptr, &mod);
        if (r != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] vkCreateShaderModule(%s) vk=%d", name, static_cast<int>(r));
            return VK_NULL_HANDLE;
        }
        return mod;
    }

    bool init(XrContext* c, pl_gpu gpu, QString* error)
    {
        ctx = c;
        physDev = c->vkPhysicalDevice();
        dev = c->vkDevice();
        qf = c->vkQueueFamily();
        queue = c->vkQueue();
        PFN_vkGetInstanceProcAddr gipa = c->vkGetInstanceProcAddr();
        if (dev == VK_NULL_HANDLE || physDev == VK_NULL_HANDLE || gipa == nullptr) {
            if (error) *error = QStringLiteral("AHB importer: null Vulkan handles");
            return false;
        }
        pfnGetMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(c->vkInstance(), "vkGetPhysicalDeviceMemoryProperties"));
        auto pfnGdp = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(c->vkInstance(), "vkGetDeviceProcAddr"));
        if (!pfnGetMemProps || !pfnGdp) {
            if (error) *error = QStringLiteral("AHB importer: missing instance Vulkan procs");
            return false;
        }
#define LOAD_P(field, vkname) field = reinterpret_cast<decltype(field)>(pfnGdp(dev, vkname))
        LOAD_P(pfnGetAhbProps, "vkGetAndroidHardwareBufferPropertiesANDROID");
        LOAD_P(pfnCreateYcbcr, "vkCreateSamplerYcbcrConversion");
        if (!pfnCreateYcbcr) LOAD_P(pfnCreateYcbcr, "vkCreateSamplerYcbcrConversionKHR");
        LOAD_P(pfnDestroyYcbcr, "vkDestroySamplerYcbcrConversion");
        if (!pfnDestroyYcbcr) LOAD_P(pfnDestroyYcbcr, "vkDestroySamplerYcbcrConversionKHR");
        LOAD_P(pfnDeviceWaitIdle, "vkDeviceWaitIdle");
        LOAD_P(pfnCreateImage, "vkCreateImage");
        LOAD_P(pfnDestroyImage, "vkDestroyImage");
        LOAD_P(pfnGetImageMemReq, "vkGetImageMemoryRequirements");
        LOAD_P(pfnAllocateMemory, "vkAllocateMemory");
        LOAD_P(pfnFreeMemory, "vkFreeMemory");
        LOAD_P(pfnBindImageMemory, "vkBindImageMemory");
        LOAD_P(pfnCreateImageView, "vkCreateImageView");
        LOAD_P(pfnDestroyImageView, "vkDestroyImageView");
        LOAD_P(pfnCreateSampler, "vkCreateSampler");
        LOAD_P(pfnDestroySampler, "vkDestroySampler");
        LOAD_P(pfnCreateRenderPass, "vkCreateRenderPass");
        LOAD_P(pfnDestroyRenderPass, "vkDestroyRenderPass");
        LOAD_P(pfnCreateFramebuffer, "vkCreateFramebuffer");
        LOAD_P(pfnDestroyFramebuffer, "vkDestroyFramebuffer");
        LOAD_P(pfnCreateShaderModule, "vkCreateShaderModule");
        LOAD_P(pfnDestroyShaderModule, "vkDestroyShaderModule");
        LOAD_P(pfnCreateDescLayout, "vkCreateDescriptorSetLayout");
        LOAD_P(pfnDestroyDescLayout, "vkDestroyDescriptorSetLayout");
        LOAD_P(pfnCreatePipelineLayout, "vkCreatePipelineLayout");
        LOAD_P(pfnDestroyPipelineLayout, "vkDestroyPipelineLayout");
        LOAD_P(pfnCreateGraphicsPipelines, "vkCreateGraphicsPipelines");
        LOAD_P(pfnDestroyPipeline, "vkDestroyPipeline");
        LOAD_P(pfnCreateDescPool, "vkCreateDescriptorPool");
        LOAD_P(pfnDestroyDescPool, "vkDestroyDescriptorPool");
        LOAD_P(pfnAllocateDescSets, "vkAllocateDescriptorSets");
        LOAD_P(pfnUpdateDescSets, "vkUpdateDescriptorSets");
        LOAD_P(pfnCreateCmdPool, "vkCreateCommandPool");
        LOAD_P(pfnDestroyCmdPool, "vkDestroyCommandPool");
        LOAD_P(pfnAllocateCmdBufs, "vkAllocateCommandBuffers");
        LOAD_P(pfnBeginCmdBuf, "vkBeginCommandBuffer");
        LOAD_P(pfnEndCmdBuf, "vkEndCommandBuffer");
        LOAD_P(pfnResetCmdBuf, "vkResetCommandBuffer");
        LOAD_P(pfnCreateFence, "vkCreateFence");
        LOAD_P(pfnDestroyFence, "vkDestroyFence");
        LOAD_P(pfnWaitForFences, "vkWaitForFences");
        LOAD_P(pfnResetFences, "vkResetFences");
        LOAD_P(pfnCmdPipelineBarrier, "vkCmdPipelineBarrier");
        LOAD_P(pfnCmdBeginRenderPass, "vkCmdBeginRenderPass");
        LOAD_P(pfnCmdBindPipeline, "vkCmdBindPipeline");
        LOAD_P(pfnCmdBindDescSets, "vkCmdBindDescriptorSets");
        LOAD_P(pfnCmdSetViewport, "vkCmdSetViewport");
        LOAD_P(pfnCmdSetScissor, "vkCmdSetScissor");
        LOAD_P(pfnCmdPushConstants, "vkCmdPushConstants");
        LOAD_P(pfnCmdDraw, "vkCmdDraw");
        LOAD_P(pfnCmdEndRenderPass, "vkCmdEndRenderPass");
        LOAD_P(pfnQueueSubmit, "vkQueueSubmit");
#undef LOAD_P
        if (!pfnGetAhbProps || !pfnCreateYcbcr || !pfnDestroyYcbcr || !pfnCreateImage || !pfnCreateRenderPass || !pfnCreateCmdPool) {
            if (error) *error = QStringLiteral("AHB or YCbCr Vulkan device procs missing");
            return false;
        }

        VkAttachmentDescription att = {};
        att.format = VK_FORMAT_R8G8B8A8_UNORM;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference ref = {};
        ref.attachment = 0;
        ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkSubpassDescription sub = {};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;

        VkSubpassDependency deps[2] = {};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].srcAccessMask = 0;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;

        VkRenderPassCreateInfo rpci = {};
        rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpci.attachmentCount = 1;
        rpci.pAttachments = &att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        rpci.dependencyCount = 2;
        rpci.pDependencies = deps;
        if (pfnCreateRenderPass(dev, &rpci, nullptr, &renderPass) != VK_SUCCESS) {
            if (error) *error = QStringLiteral("vkCreateRenderPass(AHB) failed");
            return false;
        }

        if (!initSlot(eyeSlots[0], gpu, error)) {
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] AhbImporter init ok");
        return true;
    }

    bool initSlot(EyeSlot& s, pl_gpu gpu, QString* error)
    {
        VkCommandPoolCreateInfo cpci = {};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = qf;
        if (pfnCreateCmdPool(dev, &cpci, nullptr, &s.cmdPool) != VK_SUCCESS) {
            if (error) *error = QStringLiteral("vkCreateCommandPool(AHB) failed");
            destroySlot(s, gpu);
            return false;
        }
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = s.cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocateCmdBufs(dev, &cbai, &s.cmd) != VK_SUCCESS) {
            if (error) *error = QStringLiteral("vkAllocateCommandBuffers(AHB) failed");
            destroySlot(s, gpu);
            return false;
        }
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (pfnCreateFence(dev, &fci, nullptr, &s.fence) != VK_SUCCESS) {
            if (error) *error = QStringLiteral("vkCreateFence(AHB) failed");
            destroySlot(s, gpu);
            return false;
        }

        pl_vulkan_sem_params hsp = {};
        hsp.type = VK_SEMAPHORE_TYPE_TIMELINE;
        hsp.initial_value = 0;
        s.holdSem = pl_vulkan_sem_create(gpu, &hsp);
        if (s.holdSem == VK_NULL_HANDLE) {
            if (error) *error = QStringLiteral("pl_vulkan_sem_create(AHB hold) failed");
            destroySlot(s, gpu);
            return false;
        }
        s.holdSemVal = 0;
        s.initialized = true;
        return true;
    }

    void destroyEntry(CacheEntry* e)
    {
        if (e == nullptr) return;
        if (dev != VK_NULL_HANDLE) {
            if (e->view != VK_NULL_HANDLE) pfnDestroyImageView(dev, e->view, nullptr);
            if (e->image != VK_NULL_HANDLE) pfnDestroyImage(dev, e->image, nullptr);
            if (e->memory != VK_NULL_HANDLE) pfnFreeMemory(dev, e->memory, nullptr);
        }
        if (e->buffer != nullptr) {
            AHardwareBuffer_release(e->buffer);
        }
        *e = {};
    }

    void flushCache(EyeSlot& s)
    {
        for (CacheEntry& e : s.cache) {
            if (e.occupied) {
                destroyEntry(&e);
            }
        }
        s.cacheTick = 0;
    }

    void destroyPipeline(EyeSlot& s)
    {
        if (dev == VK_NULL_HANDLE) return;
        if (s.descPool != VK_NULL_HANDLE) { pfnDestroyDescPool(dev, s.descPool, nullptr); s.descPool = VK_NULL_HANDLE; s.descSet = VK_NULL_HANDLE; }
        if (s.pipeline != VK_NULL_HANDLE) { pfnDestroyPipeline(dev, s.pipeline, nullptr); s.pipeline = VK_NULL_HANDLE; }
        if (s.pipelineLayout != VK_NULL_HANDLE) { pfnDestroyPipelineLayout(dev, s.pipelineLayout, nullptr); s.pipelineLayout = VK_NULL_HANDLE; }
        if (s.setLayout != VK_NULL_HANDLE) { pfnDestroyDescLayout(dev, s.setLayout, nullptr); s.setLayout = VK_NULL_HANDLE; }
    }

    void destroySampler(EyeSlot& s)
    {
        if (dev == VK_NULL_HANDLE) return;
        if (s.sampler != VK_NULL_HANDLE) { pfnDestroySampler(dev, s.sampler, nullptr); s.sampler = VK_NULL_HANDLE; }
        if (s.conversion != VK_NULL_HANDLE && pfnDestroyYcbcr) { pfnDestroyYcbcr(dev, s.conversion, nullptr); }
        s.conversion = VK_NULL_HANDLE;
    }

    void destroyTarget(EyeSlot& s, pl_gpu gpu)
    {
        if (s.targetTex != nullptr && gpu != nullptr) {
            if (!s.targetHeld) {
                if (s.holdSem != VK_NULL_HANDLE) {
                    pl_vulkan_hold_params hp = {};
                    hp.tex = s.targetTex;
                    hp.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    hp.qf = VK_QUEUE_FAMILY_IGNORED;
                    hp.semaphore.sem = s.holdSem;
                    hp.semaphore.value = ++s.holdSemVal;
                    pl_vulkan_hold_ex(gpu, &hp);
                }
                pl_gpu_finish(gpu);
                s.targetHeld = true;
            }
            pl_tex_destroy(gpu, &s.targetTex);
        }
        s.targetTex = nullptr;
        s.targetHeld = false;
        if (dev != VK_NULL_HANDLE) {
            if (s.targetFb != VK_NULL_HANDLE) pfnDestroyFramebuffer(dev, s.targetFb, nullptr);
            if (s.targetView != VK_NULL_HANDLE) pfnDestroyImageView(dev, s.targetView, nullptr);
            if (s.targetImage != VK_NULL_HANDLE) pfnDestroyImage(dev, s.targetImage, nullptr);
            if (s.targetMem != VK_NULL_HANDLE) pfnFreeMemory(dev, s.targetMem, nullptr);
        }
        s.targetFb = VK_NULL_HANDLE;
        s.targetView = VK_NULL_HANDLE;
        s.targetImage = VK_NULL_HANDLE;
        s.targetMem = VK_NULL_HANDLE;
        s.targetW = s.targetH = 0;
    }

    void destroySlot(EyeSlot& s, pl_gpu gpu)
    {
        destroyTarget(s, gpu);
        if (s.holdSem != VK_NULL_HANDLE && gpu != nullptr) {
            pl_vulkan_sem_destroy(gpu, &s.holdSem);
            s.holdSem = VK_NULL_HANDLE;
            s.holdSemVal = 0;
        }
        if (dev != VK_NULL_HANDLE) {
            flushCache(s);
            destroyPipeline(s);
            destroySampler(s);
            if (s.fence != VK_NULL_HANDLE) { pfnDestroyFence(dev, s.fence, nullptr); s.fence = VK_NULL_HANDLE; }
            if (s.cmdPool != VK_NULL_HANDLE) { pfnDestroyCmdPool(dev, s.cmdPool, nullptr); s.cmdPool = VK_NULL_HANDLE; s.cmd = VK_NULL_HANDLE; }
        }
        s = {};
    }

    void abandonSlot(EyeSlot& s)
    {
        for (CacheEntry& e : s.cache) {
            if (e.buffer != nullptr) {
                AHardwareBuffer_release(e.buffer);
            }
            e = {};
        }
        s = {};
    }

    bool anyFencePending() const
    {
        return eyeSlots[0].fencePending || eyeSlots[1].fencePending;
    }

    void releaseRightSlot(pl_gpu gpu)
    {
        EyeSlot& r = eyeSlots[1];
        if (!r.initialized) {
            return;
        }
        bool signaled = false;
        if (r.fencePending && dev != VK_NULL_HANDLE && r.fence != VK_NULL_HANDLE) {
            signaled = (pfnWaitForFences(dev, 1, &r.fence, VK_TRUE, 0) == VK_SUCCESS);
        }
        const VrDualEye::AhbReleaseAction act =
            VrDualEye::ahbReleaseRightAction(false, r.initialized, r.fencePending, signaled);
        if (act == VrDualEye::AhbReleaseAction::Destroy) {
            if (r.fencePending) {
                pfnResetFences(dev, 1, &r.fence);
                r.fencePending = false;
            }
            destroySlot(r, gpu);
        }
    }

    void abandon()
    {
        for (EyeSlot& s : eyeSlots) {
            abandonSlot(s);
        }
        renderPass = VK_NULL_HANDLE;
        dev = VK_NULL_HANDLE;
        physDev = VK_NULL_HANDLE;
    }

    void destroy(pl_gpu gpu)
    {
        // §REVIEW-1215 R075：destroy 前先確認 pending fence；仍在 GPU 上跑的那一組只放掉 AHB 參照，
        // 避免銷毀 command buffer 仍在引用的 Vulkan 物件（共用 renderPass 也要一併保留）
        for (EyeSlot& s : eyeSlots) {
            if (s.fencePending && dev != VK_NULL_HANDLE && s.fence != VK_NULL_HANDLE) {
                if (pfnWaitForFences(dev, 1, &s.fence, VK_TRUE, 0) == VK_SUCCESS) {
                    pfnResetFences(dev, 1, &s.fence);
                    s.fencePending = false;
                }
            }
        }
        const VrDualEye::AhbDestroyPlan plan =
            VrDualEye::ahbDestroyPlan(false, eyeSlots[0].fencePending, eyeSlots[1].fencePending);
        for (int i = 0; i < VrDualEye::kAhbEyeCount; ++i) {
            if (plan.abandonSlot[i]) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-QUEST-XR] AhbImporter slot %d still pending on GPU - abandoning Vulkan objects", i);
                abandonSlot(eyeSlots[i]);
            }
            else {
                destroySlot(eyeSlots[i], gpu);
            }
        }
        if (plan.destroyRenderPass && dev != VK_NULL_HANDLE && renderPass != VK_NULL_HANDLE) {
            pfnDestroyRenderPass(dev, renderPass, nullptr);
        }
        renderPass = VK_NULL_HANDLE;
        dev = VK_NULL_HANDLE;
        physDev = VK_NULL_HANDLE;
    }

    CacheEntry* findCache(EyeSlot& s, bool hasId, uint64_t id, uintptr_t ptr, uint32_t w, uint32_t h)
    {
        for (CacheEntry& e : s.cache) {
            if (!e.occupied) continue;
            if (hasId && e.hasId && e.id == id) return &e;
            if (!hasId && !e.hasId && e.ptr == ptr && e.width == w && e.height == h) return &e;
        }
        return nullptr;
    }

    CacheEntry* takeCacheSlot(EyeSlot& s)
    {
        for (CacheEntry& e : s.cache) {
            if (!e.occupied) return &e;
        }
        CacheEntry* oldest = &s.cache[0];
        for (CacheEntry& e : s.cache) {
            if (e.lastUsed < oldest->lastUsed) oldest = &e;
        }
        destroyEntry(oldest);
        return oldest;
    }

    bool createYcbcrSampler(EyeSlot& s, const VkAndroidHardwareBufferFormatPropertiesANDROID& fp)
    {
        VkExternalFormatANDROID ext = {};
        ext.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
        ext.externalFormat = fp.externalFormat;

        VkSamplerYcbcrConversionCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
        ci.pNext = &ext;
        ci.format = VK_FORMAT_UNDEFINED;
        ci.ycbcrModel = fp.suggestedYcbcrModel;
        ci.ycbcrRange = fp.suggestedYcbcrRange;
        ci.components = fp.samplerYcbcrConversionComponents;
        const VkFormatFeatureFlags features = fp.formatFeatures;
        const bool linearChroma = (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT) != 0;
        const VkFilter chromaFilter = linearChroma ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        const bool separate = (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_SEPARATE_RECONSTRUCTION_FILTER_BIT) != 0;
        VkFilter lumaFilter = chromaFilter;
        if (separate) {
            const bool linearSample = (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
            lumaFilter = linearSample ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        }
        VkChromaLocation xOff = VK_CHROMA_LOCATION_COSITED_EVEN;
        VkChromaLocation yOff = VK_CHROMA_LOCATION_COSITED_EVEN;
        if (!legalChromaOffset(fp.suggestedXChromaOffset, features, &xOff) ||
            !legalChromaOffset(fp.suggestedYChromaOffset, features, &yOff)) {
            if (!loggedNoChroma) {
                loggedNoChroma = true;
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-QUEST-XR] AHB formatFeatures=0x%x has no legal chroma location", static_cast<unsigned>(features));
            }
            return false;
        }
        ci.xChromaOffset = xOff;
        ci.yChromaOffset = yOff;
        ci.chromaFilter = chromaFilter;
        ci.forceExplicitReconstruction = VK_FALSE;
        if (pfnCreateYcbcr(dev, &ci, nullptr, &s.conversion) != VK_SUCCESS) {
            s.conversion = VK_NULL_HANDLE;
            return false;
        }
        VkSamplerYcbcrConversionInfo sci = {};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
        sci.conversion = s.conversion;
        VkSamplerCreateInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.pNext = &sci;
        si.magFilter = lumaFilter;
        si.minFilter = lumaFilter;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = 0.0f;
        if (pfnCreateSampler(dev, &si, nullptr, &s.sampler) != VK_SUCCESS) {
            pfnDestroyYcbcr(dev, s.conversion, nullptr);
            s.conversion = VK_NULL_HANDLE;
            return false;
        }
        return true;
    }

    bool createPlainSampler(EyeSlot& s)
    {
        VkSamplerCreateInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = VK_FILTER_LINEAR;
        si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        return pfnCreateSampler(dev, &si, nullptr, &s.sampler) == VK_SUCCESS;
    }

    bool createPipeline(EyeSlot& s)
    {
        VkShaderModule vert = makeShader(quad_vert_spv, sizeof(quad_vert_spv), "quad.vert.spv");
        VkShaderModule frag = makeShader(quad_frag_spv, sizeof(quad_frag_spv), "quad.frag.spv");
        if (vert == VK_NULL_HANDLE || frag == VK_NULL_HANDLE) {
            if (vert != VK_NULL_HANDLE) pfnDestroyShaderModule(dev, vert, nullptr);
            if (frag != VK_NULL_HANDLE) pfnDestroyShaderModule(dev, frag, nullptr);
            return false;
        }
        VkDescriptorSetLayoutBinding binding = {};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        binding.pImmutableSamplers = &s.sampler;
        VkDescriptorSetLayoutCreateInfo dlci = {};
        dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dlci.bindingCount = 1;
        dlci.pBindings = &binding;
        if (pfnCreateDescLayout(dev, &dlci, nullptr, &s.setLayout) != VK_SUCCESS) {
            pfnDestroyShaderModule(dev, vert, nullptr);
            pfnDestroyShaderModule(dev, frag, nullptr);
            return false;
        }
        VkPushConstantRange pr = {};
        pr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        pr.offset = 0;
        pr.size = sizeof(PushConst);
        VkPipelineLayoutCreateInfo plci = {};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &s.setLayout;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pr;
        if (pfnCreatePipelineLayout(dev, &plci, nullptr, &s.pipelineLayout) != VK_SUCCESS) {
            pfnDestroyShaderModule(dev, vert, nullptr);
            pfnDestroyShaderModule(dev, frag, nullptr);
            return false;
        }
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vert;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = frag;
        stages[1].pName = "main";

        VkPipelineVertexInputStateCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo ia = {};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp = {};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs = {};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ba = {};
        ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb = {};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds = {};
        ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dynStates;

        VkGraphicsPipelineCreateInfo gpci = {};
        gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpci.stageCount = 2;
        gpci.pStages = stages;
        gpci.pVertexInputState = &vi;
        gpci.pInputAssemblyState = &ia;
        gpci.pViewportState = &vp;
        gpci.pRasterizationState = &rs;
        gpci.pMultisampleState = &ms;
        gpci.pColorBlendState = &cb;
        gpci.pDynamicState = &ds;
        gpci.layout = s.pipelineLayout;
        gpci.renderPass = renderPass;
        const VkResult gpRes = pfnCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, nullptr, &s.pipeline);
        pfnDestroyShaderModule(dev, vert, nullptr);
        pfnDestroyShaderModule(dev, frag, nullptr);
        if (gpRes != VK_SUCCESS) {
            return false;
        }

        VkDescriptorPoolSize ps = {};
        ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ps.descriptorCount = 1;
        VkDescriptorPoolCreateInfo dpci = {};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = 1;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes = &ps;
        if (pfnCreateDescPool(dev, &dpci, nullptr, &s.descPool) != VK_SUCCESS) {
            return false;
        }
        VkDescriptorSetAllocateInfo dsai = {};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = s.descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &s.setLayout;
        return pfnAllocateDescSets(dev, &dsai, &s.descSet) == VK_SUCCESS;
    }

    bool ensureFormat(EyeSlot& s, const VkAndroidHardwareBufferFormatPropertiesANDROID& fp)
    {
        const bool ycbcr = ahbUsesYcbcr(fp);
        const VkFormat vkFmt = ycbcr ? VK_FORMAT_UNDEFINED : fp.format;
        if (s.formatReady && ycbcr == s.useYcbcr && fp.externalFormat == s.boundExternalFormat &&
            vkFmt == s.boundVkFormat && s.sampler != VK_NULL_HANDLE && s.pipeline != VK_NULL_HANDLE) {
            return true;
        }
        if (!ycbcr && vkFmt == VK_FORMAT_UNDEFINED) {
            return false;
        }
        flushCache(s);
        destroyPipeline(s);
        destroySampler(s);
        s.formatReady = false;
        s.boundExternalFormat = 0;
        s.boundVkFormat = VK_FORMAT_UNDEFINED;
        if (!(ycbcr ? createYcbcrSampler(s, fp) : createPlainSampler(s)) || !createPipeline(s)) {
            destroyPipeline(s);
            destroySampler(s);
            return false;
        }
        s.useYcbcr = ycbcr;
        s.boundExternalFormat = fp.externalFormat;
        s.boundVkFormat = vkFmt;
        s.formatReady = true;
        return true;
    }

    bool ensureTarget(EyeSlot& s, pl_gpu gpu, uint32_t w, uint32_t h)
    {
        if (s.targetTex != nullptr && s.targetW == w && s.targetH == h) {
            return true;
        }
        destroyTarget(s, gpu);
        VkImageCreateInfo ici = {};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (pfnCreateImage(dev, &ici, nullptr, &s.targetImage) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr = {};
        pfnGetImageMemReq(dev, s.targetImage, &mr);
        const int mt = pickMemoryType(mr.memoryTypeBits);
        if (mt < 0) {
            destroyTarget(s, gpu);
            return false;
        }
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = static_cast<uint32_t>(mt);
        if (pfnAllocateMemory(dev, &mai, nullptr, &s.targetMem) != VK_SUCCESS ||
            pfnBindImageMemory(dev, s.targetImage, s.targetMem, 0) != VK_SUCCESS) {
            destroyTarget(s, gpu);
            return false;
        }
        VkImageViewCreateInfo ivci = {};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = s.targetImage;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (pfnCreateImageView(dev, &ivci, nullptr, &s.targetView) != VK_SUCCESS) {
            destroyTarget(s, gpu);
            return false;
        }
        VkFramebufferCreateInfo fbci = {};
        fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbci.renderPass = renderPass;
        fbci.attachmentCount = 1;
        fbci.pAttachments = &s.targetView;
        fbci.width = w;
        fbci.height = h;
        fbci.layers = 1;
        if (pfnCreateFramebuffer(dev, &fbci, nullptr, &s.targetFb) != VK_SUCCESS) {
            destroyTarget(s, gpu);
            return false;
        }
        pl_vulkan_wrap_params wp = {};
        wp.image = s.targetImage;
        wp.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        wp.width = static_cast<int>(w);
        wp.height = static_cast<int>(h);
        wp.format = VK_FORMAT_R8G8B8A8_UNORM;
        wp.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        s.targetTex = pl_vulkan_wrap(gpu, &wp);
        if (s.targetTex == nullptr) {
            destroyTarget(s, gpu);
            return false;
        }
        s.targetW = w;
        s.targetH = h;
        s.targetHeld = true;  // pl_vulkan_wrap returns image in held state
        return true;
    }

    void recordQueueTransfer(const EyeSlot& s, VkImage image, bool toDevice, VkImageLayout sampleLayout) const
    {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkPipelineStageFlags srcStage, dstStage;
        if (toDevice) {
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
            b.dstQueueFamilyIndex = qf;
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.newLayout = s.useYcbcr ? VK_IMAGE_LAYOUT_GENERAL : sampleLayout;
            srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            dstStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        }
        else {
            b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.dstAccessMask = 0;
            b.srcQueueFamilyIndex = qf;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
            b.oldLayout = s.useYcbcr ? VK_IMAGE_LAYOUT_GENERAL : sampleLayout;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            srcStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            dstStage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        }
        pfnCmdPipelineBarrier(s.cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    bool map(pl_gpu gpu, XrContext* c, const AVFrame* frame, pl_frame* out, bool right = false)
    {
        if (dev == VK_NULL_HANDLE || gpu == nullptr || frame == nullptr || frame->data[0] == nullptr || out == nullptr) {
            return false;
        }
        const int idx = VrDualEye::ahbEyeSlot(right);
        EyeSlot& s = eyeSlots[idx];
        const VrDualEye::AhbSlotPlan plan = VrDualEye::ahbSlotPlan(right, s.initialized, s.fencePending, loggedDualSlot);
        if (plan.createSlot) {
            QString slotErr;
            if (!initSlot(s, gpu, &slotErr)) {
                if (!loggedDualInitFail) {
                    loggedDualInitFail = true;
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DUAL] AhbImporter slot %d init failed: %s",
                                 idx, qUtf8Printable(slotErr));
                }
                return false;
            }
        }
        // §REVIEW-1213 M20／§REVIEW-1215 R075：上一張還沒做完就提早返回，不可進到 ensureFormat／takeCacheSlot／ensureTarget
        if (plan.checkPendingFence) {
            if (pfnWaitForFences(dev, 1, &s.fence, VK_TRUE, 0) != VK_SUCCESS) {
                return false;
            }
            pfnResetFences(dev, 1, &s.fence);
            s.fencePending = false;
        }
        auto* src = reinterpret_cast<AImage*>(const_cast<uint8_t*>(frame->data[0]));
        AHardwareBuffer* buffer = nullptr;
        if (AImage_getHardwareBuffer(src, &buffer) != AMEDIA_OK || buffer == nullptr) {
            return false;
        }
        AHardwareBuffer_Desc desc = {};
        AHardwareBuffer_describe(buffer, &desc);
        if (desc.width == 0 || desc.height == 0) {
            return false;
        }
        if (!resolvedGetId) {
            resolvedGetId = true;
            pfnGetId = reinterpret_cast<PfnAhbGetId>(dlsym(RTLD_DEFAULT, "AHardwareBuffer_getId"));
        }
        bool hasId = false;
        uint64_t id = 0;
        if (pfnGetId != nullptr) {
            hasId = (pfnGetId(buffer, &id) == 0);
        }
        if (!loggedGetId) {
            loggedGetId = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] AHardwareBuffer_getId %s",
                        hasId ? "ok" : "unavailable (pointer+size key)");
        }

        const bool knownIdHit = hasId && s.formatReady && s.sampler != VK_NULL_HANDLE && s.pipeline != VK_NULL_HANDLE &&
                                findCache(s, true, id, reinterpret_cast<uintptr_t>(buffer), desc.width, desc.height) != nullptr;
        VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps = {};
        fmtProps.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        VkAndroidHardwareBufferPropertiesANDROID props = {};
        props.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        props.pNext = &fmtProps;
        if (!knownIdHit) {
            if (pfnGetAhbProps(dev, buffer, &props) != VK_SUCCESS) {
                return false;
            }
            if (!ensureFormat(s, fmtProps)) {
                return false;
            }
        }

        CacheEntry* entry = findCache(s, hasId, id, reinterpret_cast<uintptr_t>(buffer), desc.width, desc.height);
        if (entry != nullptr) {
            entry->lastUsed = ++s.cacheTick;
        }
        else {
            entry = takeCacheSlot(s);
            *entry = {};
            entry->occupied = true;
            entry->hasId = hasId;
            entry->id = id;
            entry->ptr = reinterpret_cast<uintptr_t>(buffer);
            entry->width = desc.width;
            entry->height = desc.height;
            entry->externalFormat = fmtProps.externalFormat;
            entry->lastUsed = ++s.cacheTick;
            AHardwareBuffer_acquire(buffer);
            entry->buffer = buffer;

            const bool ycbcr = ahbUsesYcbcr(fmtProps);
            VkExternalFormatANDROID ef = {};
            ef.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
            ef.externalFormat = fmtProps.externalFormat;
            VkExternalMemoryImageCreateInfo emci = {};
            emci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
            emci.pNext = ycbcr ? &ef : nullptr;
            emci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

            VkImageCreateInfo ici = {};
            ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ici.pNext = &emci;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = ycbcr ? VK_FORMAT_UNDEFINED : fmtProps.format;
            ici.extent = {desc.width, desc.height, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (pfnCreateImage(dev, &ici, nullptr, &entry->image) != VK_SUCCESS) {
                destroyEntry(entry);
                return false;
            }
            const int mt = pickMemoryType(props.memoryTypeBits);
            if (mt < 0) {
                destroyEntry(entry);
                return false;
            }
            VkImportAndroidHardwareBufferInfoANDROID imp = {};
            imp.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
            imp.buffer = buffer;
            VkMemoryDedicatedAllocateInfo ded = {};
            ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            ded.pNext = &imp;
            ded.image = entry->image;
            VkMemoryAllocateInfo mai = {};
            mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            mai.pNext = &ded;
            mai.allocationSize = props.allocationSize;
            mai.memoryTypeIndex = static_cast<uint32_t>(mt);
            if (pfnAllocateMemory(dev, &mai, nullptr, &entry->memory) != VK_SUCCESS ||
                pfnBindImageMemory(dev, entry->image, entry->memory, 0) != VK_SUCCESS) {
                destroyEntry(entry);
                return false;
            }
            VkSamplerYcbcrConversionInfo yci = {};
            yci.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
            yci.conversion = s.conversion;
            VkImageViewCreateInfo ivci = {};
            ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivci.pNext = ycbcr ? &yci : nullptr;
            ivci.image = entry->image;
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = ycbcr ? VK_FORMAT_UNDEFINED : fmtProps.format;
            ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (pfnCreateImageView(dev, &ivci, nullptr, &entry->view) != VK_SUCCESS) {
                destroyEntry(entry);
                return false;
            }
        }

        int32_t imgW = 0, imgH = 0;
        AImage_getWidth(src, &imgW);
        AImage_getHeight(src, &imgH);
        const float bufW = static_cast<float>(desc.width);
        const float bufH = static_cast<float>(desc.height);
        AImageCropRect crop = {};
        const media_status_t cropSt = AImage_getCropRect(src, &crop);
        float left = 0.0f, top = 0.0f, cropRight = bufW, bottom = bufH;
        bool cropOk = (cropSt == AMEDIA_OK && (crop.right - crop.left) > 0 && (crop.bottom - crop.top) > 0);
        if (cropOk) {
            left = std::max(0.0f, static_cast<float>(crop.left));
            top = std::max(0.0f, static_cast<float>(crop.top));
            cropRight = std::min(bufW, static_cast<float>(crop.right));
            bottom = std::min(bufH, static_cast<float>(crop.bottom));
            if (cropRight <= left || bottom <= top) cropOk = false;
        }
        if (!cropOk) {
            if (!loggedBadCrop) {
                loggedBadCrop = true;
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] AImage crop invalid (%d), using %ux%u",
                            static_cast<int>(cropSt), desc.width, desc.height);
            }
            left = 0.0f; top = 0.0f; cropRight = bufW; bottom = bufH;
        }
        const uint32_t outW = static_cast<uint32_t>(std::max(1, static_cast<int>(std::lround(cropRight - left))));
        const uint32_t outH = static_cast<uint32_t>(std::max(1, static_cast<int>(std::lround(bottom - top))));
        if (cropRight - left >= 1.0f) { left += 0.5f; cropRight -= 0.5f; }
        if (bottom - top >= 1.0f) { top += 0.5f; bottom -= 0.5f; }
        const float u0 = left / bufW;
        const float v0 = top / bufH;
        const float uScale = (cropRight - left) / bufW;
        const float vScale = (bottom - top) / bufH;

        if (!loggedFirstAhb) {
            loggedFirstAhb = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-QUEST-XR] first AHB import: image=%dx%d buf=%ux%u crop=%d,%d,%d,%d format=%d external=0x%llx ycbcr=%d model=%d range=%d",
                        imgW, imgH, desc.width, desc.height, crop.left, crop.top, crop.right, crop.bottom,
                        static_cast<int>(fmtProps.format), static_cast<unsigned long long>(fmtProps.externalFormat),
                        s.useYcbcr ? 1 : 0, static_cast<int>(fmtProps.suggestedYcbcrModel), static_cast<int>(fmtProps.suggestedYcbcrRange));
        }

        if (!ensureTarget(s, gpu, outW, outH)) {
            return false;
        }
        if (plan.logDualFirstUse) {
            loggedDualSlot = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-DUAL] AhbImporter second eye slot active (%ux%u, ycbcr=%d)",
                        outW, outH, s.useYcbcr ? 1 : 0);
        }

        bool needWaitSem = false;
        if (!s.targetHeld) {
            pl_vulkan_hold_params hp = {};
            hp.tex = s.targetTex;
            hp.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            hp.qf = VK_QUEUE_FAMILY_IGNORED;
            hp.semaphore.sem = s.holdSem;
            hp.semaphore.value = ++s.holdSemVal;
            if (!pl_vulkan_hold_ex(gpu, &hp)) {
                pl_gpu_finish(gpu);
            }
            else {
                needWaitSem = true;
            }
            s.targetHeld = true;
        }

        const VkImageLayout sampleLayout = s.useYcbcr ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        pfnResetCmdBuf(s.cmd, 0);
        VkCommandBufferBeginInfo cbbi = {};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (pfnBeginCmdBuf(s.cmd, &cbbi) != VK_SUCCESS) {
            if (needWaitSem) {
                pl_gpu_finish(gpu);
            }
            return false;
        }
        recordQueueTransfer(s, entry->image, true, sampleLayout);

        VkDescriptorImageInfo dii = {};
        dii.imageView = entry->view;
        dii.imageLayout = sampleLayout;
        VkWriteDescriptorSet wds = {};
        wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds.dstSet = s.descSet;
        wds.dstBinding = 0;
        wds.descriptorCount = 1;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds.pImageInfo = &dii;
        pfnUpdateDescSets(dev, 1, &wds, 0, nullptr);

        VkClearValue clear = {};
        clear.color.float32[3] = 1.0f;
        VkRenderPassBeginInfo rpbi = {};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = renderPass;
        rpbi.framebuffer = s.targetFb;
        rpbi.renderArea.extent = {outW, outH};
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clear;
        pfnCmdBeginRenderPass(s.cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        pfnCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipeline);
        pfnCmdBindDescSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipelineLayout, 0, 1, &s.descSet, 0, nullptr);
        VkViewport viewport = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
        VkRect2D scissor = {{0, 0}, {outW, outH}};
        pfnCmdSetViewport(s.cmd, 0, 1, &viewport);
        pfnCmdSetScissor(s.cmd, 0, 1, &scissor);
        PushConst push = {u0, v0, uScale, vScale, 0, 0, 0, 0};
        pfnCmdPushConstants(s.cmd, s.pipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
        pfnCmdDraw(s.cmd, 3, 1, 0, 0);
        pfnCmdEndRenderPass(s.cmd);
        recordQueueTransfer(s, entry->image, false, sampleLayout);
        if (pfnEndCmdBuf(s.cmd) != VK_SUCCESS) {
            if (needWaitSem) {
                pl_gpu_finish(gpu);
            }
            return false;
        }

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkTimelineSemaphoreSubmitInfo tssi = {};
        tssi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        tssi.waitSemaphoreValueCount = needWaitSem ? 1u : 0u;
        tssi.pWaitSemaphoreValues = needWaitSem ? &s.holdSemVal : nullptr;
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext = needWaitSem ? &tssi : nullptr;
        si.waitSemaphoreCount = needWaitSem ? 1u : 0u;
        si.pWaitSemaphores = needWaitSem ? &s.holdSem : nullptr;
        si.pWaitDstStageMask = needWaitSem ? &waitStage : nullptr;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s.cmd;

        VkResult subRes;
        {
            std::lock_guard<std::mutex> qlk(c->queueMutex());
            subRes = pfnQueueSubmit(queue, 1, &si, s.fence);
        }
        if (subRes != VK_SUCCESS) {
            if (needWaitSem) {
                pl_gpu_finish(gpu);
            }
            return false;
        }
        const VkResult waitRes = pfnWaitForFences(dev, 1, &s.fence, VK_TRUE, 1000000000ull);
        if (waitRes != VK_SUCCESS) {
            // §REVIEW-1213 M20：原本逾時也照樣 reset 還在執行的 fence，下一張就重設 pending 的 command buffer、
            // 改寫使用中的 descriptor set。改成留著 fence，下一次 map 先查它
            s.fencePending = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-QUEST-XR] AHB conversion fence did not signal within 1 s (VkResult=%d) - keeping it pending",
                        static_cast<int>(waitRes));
            return false;
        }
        pfnResetFences(dev, 1, &s.fence);

        pl_vulkan_release_params rp = {};
        rp.tex = s.targetTex;
        rp.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        rp.qf = VK_QUEUE_FAMILY_IGNORED;
        pl_vulkan_release_ex(gpu, &rp);
        s.targetHeld = false;

        std::memset(out, 0, sizeof(*out));
        out->num_planes = 1;
        out->planes[0].texture = s.targetTex;
        out->planes[0].components = 4;
        out->planes[0].component_mapping[0] = PL_CHANNEL_R;
        out->planes[0].component_mapping[1] = PL_CHANNEL_G;
        out->planes[0].component_mapping[2] = PL_CHANNEL_B;
        out->planes[0].component_mapping[3] = PL_CHANNEL_A;
        out->repr = pl_color_repr_rgb;
        out->color = pl_color_space_srgb;
        out->crop = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH)};
        return true;
    }
};
#endif

XrVideo::XrVideo(XrContext* ctx, const Config& config) : m_Ctx(ctx), m_Config(config)
{
    // §FLAT-SYNTH：使用者暫停狀態跨渲染器重建沿用（flatSynth 場次的來源）
    m_FlatUserPaused.store(FlatMv::userPaused(), std::memory_order_relaxed);
    // §REVIEW-1119：ring 只有 kRing 條。深度超過 kRing-2 會覆寫還可能被顯示的那一條；
    // 負值會讓 ringSize() 變成負的，後面取餘數沒有定義。設定已經夾在 0..2，這裡再擋一次。
    if (m_Config.buffer < 0 || m_Config.buffer > kRing - 2) {
        m_Config.buffer = m_Config.buffer < 0 ? 0 : kRing - 2;
    }
    // §VR-SYNTH-SHARED：這一場有補幀（整場或自動）就用四條普通高度 swapchain 共用，全速↔半速不重建
    m_SynthCapable = m_Config.synth || m_Config.synthAuto;
    // §VR-SYNTH-AUTO：補幀關著時這幾欄用的值先記下來（補幀可以在場次中途開關，見 applySynthMode）
    m_BaseAtomicPublish = m_Config.atomicPublish;
    m_BaseNotifyPublish = m_Config.notifyPublish;
    m_BaseBuffer = m_Config.buffer;
    m_BaseBufferAuto = m_Config.bufferAuto;
    m_BaseGameMv = m_Config.gameMv;
    m_SynthWant.store(m_Config.synth, std::memory_order_relaxed);
    m_SynthOn.store(m_Config.synth, std::memory_order_relaxed);
    setSynthConfig(m_Config.synth);
}

void XrVideo::setSynthConfig(bool on)
{
    m_Config.synth = on;
    // §VR-SYNTH 的第二次發布（合成的那一半）不在 queue 鎖內，atomicPublish 的保證（queue 鎖內看到 releaseNo 變了，
    // 快照就一定是新的那一張）對它不成立，它也不叫醒 waitNewerThan()。所以補幀開著時這兩個一律關。
    // flightNotify（§VR-LATCH-FLIGHT）不在這裡關：它只看第一次發布，補幀開著時照樣作用（見 xrvideo.h）
    m_Config.atomicPublish = !on && m_BaseAtomicPublish;
    m_Config.notifyPublish = !on && m_BaseNotifyPublish;
    // §REVIEW-1119：補幀的第二次發布只改 m_Published，沒寫 m_RingPub。兩者同時開時
    // current() 走緩衝分支，releaseNo 會一直和快照差 1。
    m_Config.buffer = on ? 0 : m_BaseBuffer;
    m_Config.bufferAuto = !on && m_BaseBufferAuto;
    // §VR-GAME-MV：外部 MV 只有補幀開著才查（關著時連 ring 都不查）
    m_Config.gameMv = on && m_BaseGameMv;
}

void XrVideo::retireSetLocked(SwapchainSet& s)
{
    if (s.swapchain == XR_NULL_HANDLE) {
        return;
    }
    // 同 ensureSwapchain 的退休：拉到目前最新的世代，等 XR thread 用更新的一代送出 xrEndFrame 才銷毀
    //（frame thread 這一格可能正引用它，m_Published 也可能還指著它）
    if (m_NextGeneration > 1 && s.generation < m_NextGeneration - 1) {
        s.generation = m_NextGeneration - 1;
    }
    m_Retired.push_back(std::move(s));
    s = SwapchainSet();
}

bool XrVideo::synthGeometryStable() const
{
    // 補幀時 insetSize() 不開中央區圖層；如果現在或等一下的 fovea 參數會讓那個圖層成立，
    // 全速與補幀的 swapchain 高度就不一樣，不能共用（維持原本退休重建）
    const float a = m_FvA.load(std::memory_order_relaxed);
    const float u0 = m_FvU0.load(std::memory_order_relaxed);
    const bool insetMayActivate = m_Config.fovLayers && !m_InsetFailed && m_Config.unwarpYuv && !m_UnwarpYuvFailed &&
                                  !m_UnwarpFailed && a >= 0.4f && a < 0.999f && u0 > 0.05f && u0 < 0.95f;
    return !insetMayActivate;
}

void XrVideo::applySynthMode()
{
    const bool want = m_SynthWant.load(std::memory_order_acquire);
    if (want == m_Config.synth) {  // m_Config.synth 只有這條執行緒會改
        return;
    }
    if (want) {
        if (m_Dp == nullptr && !m_SynthUnavailable) {
            m_Dp = pl_dispatch_create(m_Log, m_Vulkan->gpu);  // 開場沒開補幀時 init() 不會建
            if (m_Dp == nullptr) {
                m_SynthUnavailable = true;
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SYNTH] pl_dispatch_create failed - frame synthesis stays off");
            }
            else if (m_Config.passTimers) {
                pl_dispatch_callback(m_Dp, this, &XrVideo::passInfoCb);  // §VR-PASS
            }
        }
        if (m_SynthUnavailable || m_SynthFailed) {
            // 這一場補不了（建不起來，或之前失敗過）：不換配置——換了只會少掉緩衝、relatch 與等待，卻沒有補出來的畫面。
            // 把要求清掉，synthBusy() 才不會一直是 true（frame thread 會因此整場不用 relatch 與等待）
            m_SynthWant.store(false, std::memory_order_release);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SYNTH] layout: frame synthesis was asked for but is not available in this session (%s) - layout unchanged",
                        m_SynthUnavailable ? "no dispatch" : "it failed earlier");
            return;
        }
    }
    // §VR-SYNTH-SHARED：四條普通高度 swapchain 共用時，只要高度不因注視點圖層改變就原地切換；
    // 尺寸不同（不能共用）才走原來全部退休重建的路。
    const xrswap::SwitchAction act =
        xrswap::switchAction(m_Config.synth, want, m_SynthCapable, synthGeometryStable());
    const bool inPlace = act == xrswap::SwitchAction::InPlace;
    int retired = 0;
    {
        // 鎖的順序同 ensureSwapchain：先統計鎖再 m_SwMutex（current() 與 10 秒統計都讀這幾欄）
        std::lock_guard<std::mutex> stats(m_StatsMutex);
        std::lock_guard<std::mutex> lk(m_SwMutex);
        m_SwitchStats.beginSwitch();
        if (inPlace) {
            // 四條 swapchain 原樣留著（同尺寸、同格式）。只把發布狀態收乾淨：舊的補出來那一半不再指、
            // 緩衝挑選從頭來；m_RingNext 不動，下一張接著輪才不會蓋到剛顯示的那條
            m_Published.hasSynth = false;
            m_Published.synthSwapchain = XR_NULL_HANDLE;
            m_Published.synthReleaseNo = 0;
            m_Published.synthSlot = -1;
            m_Published.synthGeneration = 0;
        }
        else {
            // 兩種配置的 swapchain 不通用（例如注視點圖層讓高度不同，或是舊版兩倍高的配置）。全部退休：
            // 不退休的話，換回緩衝時舊的那一條會被換進 m_RingSets、再也沒有人銷毀
            retired += m_Sw.swapchain != XR_NULL_HANDLE ? 1 : 0;
            retireSetLocked(m_Sw);
            for (int i = 0; i < kRing; i++) {
                retired += m_RingSets[i].swapchain != XR_NULL_HANDLE ? 1 : 0;
                retireSetLocked(m_RingSets[i]);
            }
            m_RingNext = 0;
        }
        for (Current& c : m_RingPub) {
            c = Current();  // 那幾條退休了（或換配置），current() 不可以再挑到舊的
        }
        m_Published.hasSynth = false;
        m_Published.synthSwapchain = XR_NULL_HANDLE;
        m_Published.synthReleaseNo = 0;
        m_Published.synthSlot = -1;
        m_Published.synthGeneration = 0;
        m_FirstShownSeq = 0;
        m_TlClock.reset();  // §VR-SYNTH-TIMELINE
        m_TlLatch = xrtl::Latch();
        m_TlLast = xrtl::kNone;
        m_TlLastSeq = m_TlSeen = 0;
        m_BufLastShown = 0;
        m_BufShownCount = 0;
        m_BufDepth = 0;  // §VR-BUFFER-AUTO：換回緩衝時從 1 格重新開始
        m_BufDepthLog.store(0, std::memory_order_relaxed);
        if (want) {
            // 上一段補幀留下的統計不算進這一段
            m_SynthDrawn = 0;
            m_SynthGpuUs.clear();
            m_SynthShown.store(0, std::memory_order_relaxed);
        }
        setSynthConfig(want);
        m_SynthOn.store(want, std::memory_order_release);
    }
    // 補幀自己的狀態從頭來：上一張的縮圖、姿態、幀間隔基準都是另一段時間（甚至另一個幀率）的
    m_HavePrevSmall = false;
    m_HavePrevMeta = false;
    m_NominalDelta = 0;
    m_PairSpan = 0.0f;
    m_RawValid = false;      // §VR-SYNTH-TEMPORAL：上一張估的位移場也是另一段時間的
    m_SrvPrevValid = false;
    m_SrvTexValid = false;
    m_LastExtMvValid = false;
    m_ExtMvHoldCount = 0;
    m_ExtMvRun = 0;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-SYNTH] layout: frame synthesis %s (%d video swapchain(s) retired; next frame builds %s; "
                "buffer=%d%s atomicPublish=%d notifyPublish=%d externalMv=%d)",
                want ? "on" : "off", retired,
                inPlace ? "the shared four-swapchain ring in place"
                        : (want ? "the synth layout after rebuilding" : "the full-rate layout"),
                m_Config.buffer, m_Config.bufferAuto ? " auto" : "",
                m_Config.atomicPublish ? 1 : 0, m_Config.notifyPublish ? 1 : 0, m_Config.gameMv ? 1 : 0);
}

XrVideo::~XrVideo()
{
    destroy();
    if (s_PoseFb.owner == this) {  // §VR-POSE-FB：整場統計（render thread 已經停了）
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-POSE-FB] (final) frames without a render pose: reused the last pose %llu (in %u runs), kept at origin %llu",
                    static_cast<unsigned long long>(s_PoseFb.h.substituted), s_PoseFb.h.runs,
                    static_cast<unsigned long long>(s_PoseFb.h.keptOrigin));
        s_PoseFb = PoseFbState {};
    }
}

pl_gpu XrVideo::gpu() const
{
    return m_Vulkan != nullptr ? m_Vulkan->gpu : nullptr;
}

// §VR-PASS：libplacebo 每畫完一個 pass 呼叫一次（影像 render thread，在 pl_dispatch_finish／pl_render_image 裡）。
// last＝這個 pass 最近一次量到的 GPU 時間（奈秒）；結果是晚幾格才查得到的，所以它不是「這一次」的時間，偶爾連續
// 兩次拿到同一筆、或一次進來兩筆只看到後面那一筆——60 秒的平均與極值夠用。num_samples＝0＝還沒有任何結果
// （這顆驅動的佇列不支援時間戳查詢的話永遠是 0）
void XrVideo::passInfoCb(void* priv, const pl_dispatch_info* info)
{
    if (info == nullptr || info->num_samples <= 0) {
        return;
    }
    static_cast<XrVideo*>(priv)->m_PassStats.note(
        PassStats::slotForDescription(info->shader != nullptr ? info->shader->description : nullptr), info->last);
}

void XrVideo::renderInfoCb(void* priv, const pl_render_info* info)
{
    if (info == nullptr || info->pass == nullptr || info->pass->num_samples <= 0) {
        return;
    }
    static_cast<XrVideo*>(priv)->m_PassStats.note(PassStats::slotForConvert(info->index), info->pass->last);
}

bool XrVideo::init(QString* error)
{
    if (m_Config.gameMv && !m_Config.dumpPath.isEmpty()) {
        // 2026-12-04：兩輪實機檢查都拿帶傾印的場次比 GPU 時間，結論是錯的。先講清楚
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FRUC-SRV] frame dump is on: the direct server-MV path is off for this session and dumps stall the "
                    "render thread, so GPU times and overwritten counts are not representative");
    }
    pl_log_params lp = {};
    lp.log_cb = PlvkCommon::logCallback;
    lp.log_level = PL_LOG_WARN;
    m_Log = pl_log_create(PL_API_VER, &lp);

    const std::vector<const char*>& exts = m_Ctx->vkEnabledDeviceExtensions();
    pl_vulkan_import_params ip = {};
    ip.instance = m_Ctx->vkInstance();
    ip.get_proc_addr = m_Ctx->vkGetInstanceProcAddr();
    ip.phys_device = m_Ctx->vkPhysicalDevice();
    ip.device = m_Ctx->vkDevice();
    ip.extensions = exts.empty() ? nullptr : exts.data();
    ip.num_extensions = static_cast<int>(exts.size());
    ip.queue_graphics.index = m_Ctx->vkQueueFamily();
    ip.queue_graphics.count = 1;
    // compute／transfer 留 {0}：libplacebo 會退用 graphics queue（XrContext 只建了一個 queue）
    ip.features = m_Ctx->vkEnabledFeatures();
    ip.lock_queue = lockQueueCb;
    ip.unlock_queue = unlockQueueCb;
    ip.queue_ctx = m_Ctx;
    ip.max_api_version = m_Ctx->vkApiVersion();
    if (ip.features == nullptr) {
        *error = QStringLiteral("Vulkan device is below 1.2 (libplacebo needs 1.2 features)");
        return false;
    }
    m_Vulkan = pl_vulkan_import(m_Log, &ip);
    if (m_Vulkan == nullptr) {
        *error = QStringLiteral("pl_vulkan_import failed");
        return false;
    }
    m_Renderer = pl_renderer_create(m_Log, m_Vulkan->gpu);
    if (m_Renderer == nullptr) {
        *error = QStringLiteral("pl_renderer_create failed");
        return false;
    }
    // §VR-PASS：pl_render_image 一律用這一份參數（內容就是 pl_render_fast_params）；量測開著時多掛一個 callback，
    // libplacebo 每畫完一個 pass 把它的 GPU 計時交給我們
    m_RenderParams = pl_render_fast_params;
    // §VR-UPSCALE（2026-10-29）：串流影像放大改用 Catmull-Rom（pl_render_fast_params 是 GPU 取樣的雙線性）。離線評估
    // （scripts/benchmark/layered/p2_pw_res.py）每眼 1152 放大到 2160 時 Lanczos／bicubic 比雙線性 VMAF 高 4～10、同位元率
    // 追平 2160 原生。Lanczos（libplacebo，全解析度中間圖＋兩趟）頭盔實測 GPU 3.4→7.4 ms、超過 144 Hz 週期，不能用。
    // 注視點路徑（renderUnwarp）的放大在還原 shader 裡做（kUnwarpBody 的 9 次取樣 Catmull-Rom），這裡只管沒開注視點時
    m_RenderParams.upscaler = &pl_filter_catmull_rom;
    if (m_Config.passTimers) {
        m_RenderParams.info_callback = &XrVideo::renderInfoCb;
        m_RenderParams.info_priv = this;
    }
    if (m_Config.synth) {
        m_Dp = pl_dispatch_create(m_Log, m_Vulkan->gpu);
        if (m_Dp == nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SYNTH] pl_dispatch_create failed - frame synthesis off");
            // §VR-SYNTH-AUTO：連同互斥的那幾欄一起還原（render thread 還沒起跑，不必拿鎖）
            m_SynthUnavailable = true;
            m_SynthWant.store(false, std::memory_order_relaxed);
            m_SynthOn.store(false, std::memory_order_relaxed);
            setSynthConfig(false);
        }
        else if (m_Config.passTimers) {
            pl_dispatch_callback(m_Dp, this, &XrVideo::passInfoCb);  // §VR-PASS：我們自己的 pass
        }
    }
    pl_vulkan_sem_params sp = {};
    sp.type = VK_SEMAPHORE_TYPE_TIMELINE;
    sp.initial_value = 0;
    m_Sem = pl_vulkan_sem_create(m_Vulkan->gpu, &sp);
    if (m_Sem == VK_NULL_HANDLE) {
        *error = QStringLiteral("pl_vulkan_sem_create(timeline) failed");
        return false;
    }
    m_SemValue = 0;
#ifdef Q_OS_ANDROID
    m_Ahb = std::make_unique<AhbImporter>();
    if (!m_Ahb->init(m_Ctx, m_Vulkan->gpu, error)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] AhbImporter init failed: %s",
                     error ? qUtf8Printable(*error) : "?");
        // §REVIEW-1215 R075：init 中途失敗時前面建好的 render pass／command pool／fence 要收掉（AhbImporter 沒有解構子）
        m_Ahb->destroy(m_Vulkan->gpu);
        m_Ahb.reset();
        return false;
    }
#endif
    if (!m_Config.testJitter.isEmpty()) {
        // dev（--vr-test-jitter）：格式在命令列解析時已經檢查過，這裡再不對就不注入
        std::string jerr;
        if (m_Jitter.configure(m_Config.testJitter.toStdString(), &jerr)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] dev test jitter: delaying stream frames before render (%s)",
                        m_Jitter.spec().c_str());
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] dev test jitter ignored (%s): %s",
                        qUtf8Printable(m_Config.testJitter), jerr.c_str());
        }
    }
    m_Diag.reserveWindow();  // §VR-XRLOOP：量測的視窗（每 10 s 由 takeStatsDeferred 整包換掉）
    m_Usable.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_MailboxMutex);
        m_StopThread = false;
        m_ThreadDone = false;
    }
    m_RenderDetached.store(false, std::memory_order_release);
    m_ResourcesReleased = false;
    m_Thread = std::thread(&XrVideo::renderThreadMain, this);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] video: libplacebo imported the XR VkDevice (api %u.%u, %d device exts) upscaler=catmull-rom",
                VK_API_VERSION_MAJOR(m_Vulkan->api_version), VK_API_VERSION_MINOR(m_Vulkan->api_version),
                ip.num_extensions);
    return true;
}

void XrVideo::markUnusable(const char* why)
{
    if (m_Usable.exchange(false)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video path disabled: %s", why);
    }
}

void XrVideo::setSession(XrSession session)
{
    std::lock_guard<std::mutex> lk(m_MailboxMutex);
    m_Session = session;
}

void XrVideo::destroySwapchainSet(SwapchainSet& s)
{
    pl_gpu g = gpu();
    for (pl_tex& t : s.wrapped) {
        if (t != nullptr && g != nullptr) {
            pl_tex_destroy(g, &t);
        }
    }
    s.wrapped.clear();
    if (s.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(s.swapchain);
        s.swapchain = XR_NULL_HANDLE;
    }
    s.width = s.height = 0;
    s.pendingWait = -1;  // §REVIEW-1119：swapchain 拆掉之後不能再沿用上次沒等到的索引
    s.reuse.reset(0);    // §VR-SWAP-REUSE
}

void XrVideo::destroyAllSwapchains()
{
    std::vector<SwapchainSet> retired;
    {
        std::lock_guard<std::mutex> lk(m_SwMutex);
        retired.swap(m_Retired);
        m_HavePublished = false;
        m_Published = Current();
    }
    for (SwapchainSet& s : retired) {
        destroySwapchainSet(s);
    }
    destroySwapchainSet(m_Sw);
    for (int i = 0; i < kRing; i++) {  // §VR-BUFFER
        destroySwapchainSet(m_RingSets[i]);
    }
    {
        std::lock_guard<std::mutex> lk(m_SwMutex);
        for (Current& c : m_RingPub) {
            c = Current();
        }
        m_BufLastShown = 0;
        m_BufShownCount = 0;
        m_BufDepth = 0;  // §VR-BUFFER-AUTO：下一場從 1 格重新開始
    }
    m_RingNext = 0;
    m_SwFormat = 0;
    m_ViewFormat = VK_FORMAT_UNDEFINED;
    m_Mode = TargetMode::None;
}

void XrVideo::reapRetired()
{
    std::vector<SwapchainSet> dead;
    {
        std::lock_guard<std::mutex> lk(m_SwMutex);
        for (auto it = m_Retired.begin(); it != m_Retired.end();) {
            // XR thread 已送出引用更新一代的 xrEndFrame：舊的一代不再被任何 layer 引用
            if (it->generation < m_XrAckGeneration) {
                dead.push_back(std::move(*it));
                it = m_Retired.erase(it);
            }
            else {
                ++it;
            }
        }
    }
    if (!dead.empty()) {
        // §REVIEW-1119：pl_tex_destroy 必須和另一條執行緒的 libplacebo 送出互斥。沒有要銷毀的就不拿鎖。
        std::lock_guard<std::mutex> submitLk(m_PlSubmitMutex);
        for (SwapchainSet& s : dead) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video swapchain gen=%llu %dx%d retired and destroyed",
                        static_cast<unsigned long long>(s.generation), s.width, s.height);
            destroySwapchainSet(s);
        }
    }
}

bool XrVideo::stopRenderThread(uint64_t timeoutNs)
{
    if (m_RenderDetached.load(std::memory_order_acquire)) {
        return false;
    }
    m_Usable.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_MailboxMutex);
        m_StopThread = true;
    }
    m_MailboxCv.notify_all();
    if (!m_Thread.joinable()) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeoutNs);
    bool done = false;
    {
        std::unique_lock<std::mutex> lk(m_MailboxMutex);
        done = m_MailboxCv.wait_until(lk, deadline, [this] { return m_ThreadDone; });
        // 期限剛到時 render thread 可能已把 m_ThreadDone 設 true：鎖內再看一次，才不會白白 detach 已結束的執行緒
        done = done || m_ThreadDone;
    }
    if (!done) {
        // 卡在送出或等 fence：不再等，detach。呼叫端留下物件（thread 回來還會碰成員）。
        m_RenderDetached.store(true, std::memory_order_release);
        m_Thread.detach();
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR-EXIT] video render thread did not stop within %.1f ms - detaching it",
                    static_cast<double>(timeoutNs) / 1e6);
        return false;
    }
    if (m_Thread.joinable()) {
        m_Thread.join();
    }
    return true;
}

void XrVideo::releaseResources(bool gpuWedged)
{
    if (m_ResourcesReleased) {
        return;
    }
    if (m_RenderDetached.load(std::memory_order_acquire)) {
        return;  // thread 還活著，不可釋放它會用到的東西
    }
    m_ResourcesReleased = true;
    // §REVIEW-1104：補幀幀間隔基準改成成員，拆掉時歸零，下一場才不會沿用上一場的幀率
    m_NominalDelta = 0;
    m_CurIsRepeat = false;
    m_LastExtMvValid = false;
    m_LastExtMvGain = 0.0f;
    m_ExtMvHoldCount = 0;
    m_LoggedExtMvHold = false;
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_SwitchStats.finish();  // §VR-SYNTH-SHARED：場次結束時還沒關的切換視窗要結算
    }
    if (gpuWedged) {
        // 所有 libplacebo 釋放都會等 GPU：只收掉 XR swapchain handle 與沒被 GPU 參照的 mailbox 幀，其餘洩漏
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] video: GPU wedged - leaking libplacebo objects and %d in-flight frame(s)",
                    static_cast<int>(m_WedgedFrames.size()));
        // §REVIEW-1104：wedge 也要銷毀 ring 與投影 swapchain（session 的 child），只清 handle，不 pl_tex_destroy
        for (SwapchainSet* s : {&m_Sw, &m_Proj}) {
            if (s->swapchain != XR_NULL_HANDLE) {
                xrDestroySwapchain(s->swapchain);
                s->swapchain = XR_NULL_HANDLE;
            }
        }
        for (int i = 0; i < kRing; i++) {
            if (m_RingSets[i].swapchain != XR_NULL_HANDLE) {
                xrDestroySwapchain(m_RingSets[i].swapchain);
                m_RingSets[i].swapchain = XR_NULL_HANDLE;
            }
        }
        for (SwapchainSet& s : m_Retired) {
            if (s.swapchain != XR_NULL_HANDLE) {
                xrDestroySwapchain(s.swapchain);
                s.swapchain = XR_NULL_HANDLE;
            }
        }
        {
            std::lock_guard<std::mutex> lk(m_MailboxMutex);
            av_frame_free(&m_Pending);
            for (JitHeld& h : m_JitHeld) {
                av_frame_free(&h.f);
            }
            m_JitHeld.clear();
        }
        m_WedgedFrames.clear();  // 刻意不 free
#ifdef HAVE_DRM
        m_DrmCache.abandon();    // 匯入的材質也可能還被 GPU 參照
        m_DrmCacheR.abandon();
#endif
#ifdef Q_OS_ANDROID
        // §REVIEW-1215 R075：這裡提前返回，下面那段 m_Ahb 收尾走不到；只交還 AHardwareBuffer 參照（不等 GPU），Vulkan 物件照樣洩漏
        if (m_Ahb != nullptr) {
            m_Ahb->abandon();
            m_Ahb.reset();
        }
#endif
        m_Vulkan = nullptr;
        m_Renderer = nullptr;
        m_Dp = nullptr;  // 刻意洩漏（同上）
        m_Full = m_Flow = nullptr;
        m_Equi[0] = m_Equi[1] = nullptr;
        m_DpFrame = nullptr;
        m_Proj = SwapchainSet();
        m_ProjSem = VK_NULL_HANDLE;
        m_Small[0] = m_Small[1] = nullptr;
        m_Mid[0] = m_Mid[1] = m_FlowC = nullptr;
        m_FlowRaw[0] = m_FlowRaw[1] = nullptr;
        m_Sem = VK_NULL_HANDLE;
        m_PwHwDeviceCtx = nullptr;  // 刻意洩漏（同上）
        m_Log = nullptr;
        return;
    }
    if (m_Vulkan != nullptr) {
        pl_gpu_finish(m_Vulkan->gpu);
    }
#ifdef Q_OS_ANDROID
    if (m_Ahb != nullptr) {
        if (gpuWedged) {
            m_Ahb->abandon();
        }
        else {
            m_Ahb->destroy(m_Vulkan != nullptr ? m_Vulkan->gpu : nullptr);
        }
        m_Ahb.reset();
    }
#endif
    destroyAllSwapchains();
    {
        std::lock_guard<std::mutex> lk(m_MailboxMutex);
        av_frame_free(&m_Pending);
        for (JitHeld& h : m_JitHeld) {
            av_frame_free(&h.f);
        }
        m_JitHeld.clear();
    }
    if (m_Vulkan != nullptr) {
#ifdef HAVE_DRM
        m_DrmCache.clear(m_Vulkan->gpu, "video destroyed");
        m_DrmCacheR.clear(m_Vulkan->gpu, "video destroyed");
#endif
        for (pl_tex& t : m_Tex) {
            pl_tex_destroy(m_Vulkan->gpu, &t);
        }
        for (pl_tex& t : m_TexR) {
            pl_tex_destroy(m_Vulkan->gpu, &t);
        }
        pl_tex_destroy(m_Vulkan->gpu, &m_Full);
        pl_tex_destroy(m_Vulkan->gpu, &m_Equi[0]);
        pl_tex_destroy(m_Vulkan->gpu, &m_Equi[1]);
        destroySwapchainSet(m_Proj);
        if (m_DpFrame != nullptr) {
            pl_dispatch_destroy(&m_DpFrame);
        }
        if (m_ProjSem != VK_NULL_HANDLE) {
            pl_vulkan_sem_destroy(m_Vulkan->gpu, &m_ProjSem);
        }
        pl_tex_destroy(m_Vulkan->gpu, &m_Flow);
        pl_tex_destroy(m_Vulkan->gpu, &m_Small[0]);
        pl_tex_destroy(m_Vulkan->gpu, &m_Small[1]);
        pl_tex_destroy(m_Vulkan->gpu, &m_Mid[0]);
        pl_tex_destroy(m_Vulkan->gpu, &m_Mid[1]);
        pl_tex_destroy(m_Vulkan->gpu, &m_FlowC);
        pl_tex_destroy(m_Vulkan->gpu, &m_FlowRaw[0]);  // §VR-SYNTH-TEMPORAL
        pl_tex_destroy(m_Vulkan->gpu, &m_FlowRaw[1]);
        pl_tex_destroy(m_Vulkan->gpu, &m_ExtMvTex);  // §VR-GAME-MV
        pl_tex_destroy(m_Vulkan->gpu, &m_SrvMvTex);  // §VR-FRUC-SRV
        pl_tex_destroy(m_Vulkan->gpu, &m_ExtMvDummy[0]);
        pl_tex_destroy(m_Vulkan->gpu, &m_ExtMvDummy[1]);
        pl_tex_destroy(m_Vulkan->gpu, &m_BurstAbTex);  // dev 同幀 A/B
        for (pl_tex& t : m_BurstRing) {
            pl_tex_destroy(m_Vulkan->gpu, &t);  // dev 快速連續傾印
        }
        m_BurstRing.clear();
        m_BurstRecs.clear();
        for (pl_tex& t : m_SlotTex) {
            pl_tex_destroy(m_Vulkan->gpu, &t);  // dev（--vr-dump-slots）
        }
        m_SlotTex.clear();
        m_BurstCapLeft = 0;
        m_BurstFlush = false;
        pl_tex_destroy(m_Vulkan->gpu, &m_FlowU);       // §SYNTH-FOV-FOLD
        if (m_Dp != nullptr) {
            pl_dispatch_destroy(&m_Dp);
        }
        {
            std::lock_guard<std::mutex> lk(m_TestMutex);
            for (pl_tex& t : m_TestTex) {
                pl_tex_destroy(m_Vulkan->gpu, &t);
            }
        }
        if (m_Sem != VK_NULL_HANDLE) {
            pl_vulkan_sem_destroy(m_Vulkan->gpu, &m_Sem);
        }
        pl_renderer_destroy(&m_Renderer);
        // 匯入的 device 不會被銷毀（只釋放 libplacebo 自己的資源）
        pl_vulkan_destroy(&m_Vulkan);
    }
    // PyroWave 的幀（frames context）在 decoder 與上面的 mailbox 都放掉了，這裡只剩 device context（不會銷毀 device）
    av_buffer_unref(&m_PwHwDeviceCtx);
    m_Sem = VK_NULL_HANDLE;
    pl_log_destroy(&m_Log);
}

void XrVideo::destroy(bool gpuWedged)
{
    if (m_RenderDetached.load(std::memory_order_acquire)) {
        return;
    }
    if (m_Thread.joinable()) {
        if (!stopRenderThread(2000000000ull)) {
            return;  // 已 detach：呼叫端必須留著這個物件
        }
    }
    releaseResources(gpuWedged);
}

uint64_t XrVideo::waitingAgeUs() const
{
    const uint64_t since = m_WaitSinceUs.load(std::memory_order_relaxed);
    if (since == 0) {
        return 0;
    }
    const uint64_t now = nowUs();
    return now > since ? now - since : 0;
}

void XrVideo::resetBufferShed()
{
    std::lock_guard<std::mutex> lk(m_SwMutex);
    m_BufAuto.resetShed();
}

void XrVideo::setDisplayIdle(bool idle)
{
    if (m_DisplayIdle.exchange(idle, std::memory_order_acq_rel) == idle) {
        return;
    }
    if (!idle) {
        // §PERF-1113：恢復顯示。render thread 的等待條件是在 m_MailboxMutex 內判斷的，所以先拿一次鎖再叫醒，
        // 不會漏掉這一次；mailbox 裡有等著的那一張就馬上畫。「等了多久」從現在重新算——閒置時是故意不取的，
        // 不該被 §VR-RATE-CAUSE 當成頭盔端跟不上
        // 複核（11-13）：記下恢復的時刻——緩衝（§VR-BUFFER）挑到閒置期間畫的那一張時改用最新的（見 current()）
        const uint64_t now = nowUs();
        m_IdleEndUs.store(now, std::memory_order_relaxed);
        // 閒置期間 current() 沒有跑：閒置前數到一半的「多排一張」不可以接著算，否則恢復後第一格就會跳張
        resetBufferShed();
        {
            std::lock_guard<std::mutex> lk(m_MailboxMutex);
            // 有在等的（mailbox 裡，或剛被取走正在畫）都從現在算，不然 §VR-RATE-CAUSE 會多記一次「頭盔端跟不上」
            // §REVIEW-1119：只改 m_WaitSinceUs 不夠。這一張畫完時 WaitReset 會把它寫回閒置期間的
            // m_PendingAtUs，恢復顯示後仍會被當成頭盔端跟不上，mboxUs 也把沒取幀的時間算進去。
            if (m_Pending != nullptr) {
                m_PendingAtUs = now;
            }
            if (m_WaitSinceUs.load(std::memory_order_relaxed) != 0) {
                m_WaitSinceUs.store(now, std::memory_order_relaxed);
            }
        }
        m_MailboxCv.notify_one();
    }
}

void XrVideo::submit(const AVFrame* frame)
{
    if (!usable() || frame == nullptr) {
        return;
    }
    if (m_Config.testStallMs > 0) {
        // dev（--xr-test-stall-ms）：第一幀進來 20 s 後丟掉 testStallMs 毫秒的幀，驗 stale 轉換
        const uint64_t now = nowUs();
        if (m_FirstSubmitUs == 0) {
            m_FirstSubmitUs = now;
        }
        const uint64_t start = m_FirstSubmitUs + 20000000ull;
        if (now >= start && now < start + static_cast<uint64_t>(m_Config.testStallMs) * 1000ull) {
            if (!m_TestStallLogged) {
                m_TestStallLogged = true;
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] dev test stall: dropping frames for %d ms",
                            m_Config.testStallMs);
            }
            m_TestStallDropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    AVFrame* c = av_frame_clone(frame);
    if (c == nullptr) {
        return;
    }
    bool overwrote = false;
    bool notify = true;
    {
        std::lock_guard<std::mutex> lk(m_MailboxMutex);
        if (m_Jitter.arrival()) {
            // dev（--vr-test-jitter wan）：先當成還在路上，時間到了才由 render thread 放進信箱（順序不變）
            const uint64_t now = nowUs();
            const uint64_t due = now + m_Jitter.nextUs(now);
            m_JitHeld.push_back({c, m_JitHeld.empty() ? due : std::max(due, m_JitHeld.back().dueUs)});
            m_MailboxCv.notify_one();
            std::lock_guard<std::mutex> st(m_StatsMutex);
            m_Received++;
            return;
        }
        if (m_Pending != nullptr) {
            av_frame_free(&m_Pending);
            overwrote = true;
        }
        m_Pending = c;
        m_PendingAtUs = nowUs();  // §VR-XRLOOP：放進 mailbox 的時刻（影像 render thread 取出時算等了多久）
        if (m_WaitSinceUs.load(std::memory_order_relaxed) == 0) {
            m_WaitSinceUs.store(m_PendingAtUs, std::memory_order_relaxed);  // §VR-RATE-CAUSE：已經有在等的就保留較早的
        }
        // §REVIEW-1119：閒置時每 200 ms 才取一張。每幀都叫醒，render thread 看條件不成立又睡回去。
        // m_IdleLastTakeUs 只在這把鎖裡寫。恢復顯示時 setDisplayIdle(false) 自己會叫醒。
        notify = !m_DisplayIdle.load(std::memory_order_relaxed) ||
                 m_PendingAtUs - m_IdleLastTakeUs >= kIdleTakeIntervalUs;
    }
    if (notify) {
        m_MailboxCv.notify_one();
    }
    std::lock_guard<std::mutex> lk(m_StatsMutex);
    m_Received++;
#ifdef Q_OS_ANDROID
    m_QuestReceived.fetch_add(1, std::memory_order_relaxed);
#endif
    if (overwrote) {
        m_Overwritten++;
    }
}

void XrVideo::jitterPromoteLocked()
{
    const uint64_t now = nowUs();
    while (!m_JitHeld.empty() && m_JitHeld.front().dueUs <= now) {
        if (m_Pending != nullptr) {
            av_frame_free(&m_Pending);
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_Overwritten++;
        }
        m_Pending = m_JitHeld.front().f;
        m_PendingAtUs = now;
        if (m_WaitSinceUs.load(std::memory_order_relaxed) == 0) {
            m_WaitSinceUs.store(now, std::memory_order_relaxed);
        }
        m_JitHeld.pop_front();
    }
}

template <class Pred>
bool XrVideo::mailboxWaitUntil(std::unique_lock<std::mutex>& lk, uint64_t untilUs, Pred pred)
{
    for (;;) {
        jitterPromoteLocked();  // 平常是空的
        if (pred()) {
            return true;
        }
        const uint64_t now = nowUs();
        if (now >= untilUs) {
            return false;
        }
        const uint64_t next = m_JitHeld.empty() ? untilUs : std::min(untilUs, m_JitHeld.front().dueUs);
        m_MailboxCv.wait_for(lk, std::chrono::microseconds(next > now ? next - now : 1));
    }
}

bool XrVideo::drawVideo(const pl_frame* mapped, const pl_frame* target)
{
    if (m_DualRight == nullptr) {
        return pl_render_image(m_Renderer, mapped, target, &m_RenderParams);
    }
    // §VR-DUAL-EYE：兩張影像各畫一半。範圍沒給＝整張材質（同 pl_render_image）
    const pl_tex tex = target->planes[0].texture;
    const float tw = static_cast<float>(tex->params.w), th = static_cast<float>(tex->params.h);
    pl_rect2df rc = target->crop;
    if (rc.x1 <= rc.x0 || rc.y1 <= rc.y0) {
        rc = {0.0f, 0.0f, tw, th};
    }
    const float mid = 0.5f * (rc.x0 + rc.x1);
    pl_render_params rp = m_RenderParams;
    pl_frame t = *target;
    t.crop = {rc.x0, rc.y0, mid, rc.y1};
    if (rc.x0 <= 0.0f && rc.y0 <= 0.0f && rc.x1 >= tw && rc.y1 >= th) {
        rp.border = PL_CLEAR_SKIP;  // 兩半合起來就是整張，不必先清底色
    }
    if (!pl_render_image(m_Renderer, mapped, &t, &rp)) {
        return false;
    }
    t.crop = {mid, rc.y0, rc.x1, rc.y1};
    rp.border = PL_CLEAR_SKIP;  // 清底色會把剛畫好的左眼蓋掉
    return pl_render_image(m_Renderer, m_DualRight, &t, &rp);
}

// ── §VR-YUV-DIRECT（2026-12-20，xryuvdirect.h）──
// 沒有注視點的影像：真幀原本是 libplacebo 兩趟（每隻眼）；補幀那一批要再轉一次到 m_Full、從那裡縮圖、合成時上半再抄一次。
// 直接讀 YUV 之後，真幀一趟；補幀那一批＝縮圖一趟（小）、上半真幀一趟、下半合成一趟，不經過 m_Full
void XrVideo::yuvFail(const char* pass, const char* why)
{
    m_YuvFailed = true;
    m_YuvUse = false;
    m_YuvWhy = std::string(pass) + ": " + why;
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-YUV] %s pass failed (%s) - libplacebo conversion for this session", pass, why);
}

void XrVideo::yuvPick(const pl_frame* mapped, const pl_frame* targetProto, bool plain)
{
    m_YuvUse = false;
    if (!plain || m_YuvFailed) {
        return;
    }
    const int mode = xrdev::yuvDirect.load(std::memory_order_relaxed);
    const int n = m_DualRight != nullptr ? 2 : 1;
    const int w = m_Sw.width / n, h = m_Sw.height;
    const char* why = nullptr;
    if (mode == xrdev::YuvDirectOff) {
        why = "off by --vr-yuv-direct";
    }
    else if (m_Mode != TargetMode::SrgbMutable) {
        why = "swapchain is not 8-bit sRGB";
    }
    else if (m_Sw.width != w * n) {
        why = "odd swapchain width";
    }
    if (why == nullptr) {
        why = xryuv::whyNot(m_Vulkan->gpu, mapped, w, h);
    }
    if (why == nullptr && n > 1) {
        why = xryuv::whyNot(m_Vulkan->gpu, m_DualRight, w, h);
    }
    if (why == nullptr && m_Dp == nullptr) {
        m_Dp = pl_dispatch_create(m_Log, m_Vulkan->gpu);  // 沒開合成時 init() 不會建
        if (m_Dp != nullptr && m_Config.passTimers) {
            pl_dispatch_callback(m_Dp, this, &XrVideo::passInfoCb);  // §VR-PASS
        }
        why = m_Dp == nullptr ? "no dispatch" : nullptr;
    }
    // 同一個原因只印一次。換尺寸時 swapchain 還是舊的那一張會印一次 not drawn 1:1，下一張又印 direct
    const char* const now = why != nullptr ? why : "";
    if (m_YuvWhy != now) {
        m_YuvWhy = now;
        if (why != nullptr) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-YUV] not used (%s) - libplacebo conversion", why);
        }
        else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-YUV] direct: %d picture(s) of %dx%d drawn 1:1 from the YUV planes, one pass per picture "
                        "(luma %dx%d chroma %dx%d sys=%d levels=%d, synth=%d, mode=%s)",
                        n, w, h, mapped->planes[0].texture->params.w, mapped->planes[0].texture->params.h,
                        mapped->planes[1].texture->params.w, mapped->planes[1].texture->params.h, static_cast<int>(mapped->repr.sys),
                        static_cast<int>(mapped->repr.levels), m_Config.synth ? 1 : 0,
                        mode == xrdev::YuvDirectAb ? "ab" : (mode == xrdev::YuvDirectQuad ? "quad" : "on"));
        }
    }
    if (why != nullptr) {
        return;
    }
    m_YuvUse = true;
    if (mode != xrdev::YuvDirectAb) {
        return;
    }
    const uint64_t t = nowUs();
    if (m_YuvAbStartUs == 0) {
        m_YuvAbStartUs = t;
        yuvCheck(mapped, targetProto);
    }
    else if (t - m_YuvAbStartUs >= xryuv::kAbPeriodUs) {
        const auto pct = [](std::vector<uint32_t>& v, int q) {
            if (v.empty()) {
                return 0u;
            }
            const size_t i = std::min(v.size() - 1, v.size() * static_cast<size_t>(q) / 100);
            std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
            return v[i];
        };
        std::vector<uint32_t>&r = m_YuvAbRealUs, &s = m_YuvAbSynthUs;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-YUV] ab: %s %.0f s real gpu n=%zu p50/p95=%u/%u us, synth gpu n=%zu p50/p95=%u/%u us",
                    m_YuvAbOld ? "libplacebo" : "direct", static_cast<double>(t - m_YuvAbStartUs) / 1e6, r.size(), pct(r, 50), pct(r, 95),
                    s.size(), pct(s, 50), pct(s, 95));
        r.clear();
        s.clear();
        m_YuvAbStartUs = t;
        m_YuvAbOld = !m_YuvAbOld;
        if (!m_YuvAbOld) {
            yuvCheck(mapped, targetProto);
        }
    }
    m_YuvUse = !m_YuvAbOld && !m_YuvFailed;  // yuvCheck 也可能剛畫失敗
}

// 真幀：每張來源一趟，畫在目標的最上面（補幀時是上半）
bool XrVideo::yuvReal(const pl_frame* mapped, const pl_frame* targetProto, pl_tex target)
{
    const pl_frame* const eyes[2] = {mapped, m_DualRight};
    const int n = m_DualRight != nullptr ? 2 : 1;
    const int w = m_Sw.width / n, h = m_Sw.height;
    xryuv::Pass p;
    p.dp = m_Dp;
    p.target = target;
    p.dst = targetProto->color;
    p.quad = xrdev::yuvDirect.load(std::memory_order_relaxed) == xrdev::YuvDirectQuad;
    for (int e = 0; e < n; e++) {
        if (const char* why = xryuv::drawReal(p, xryuv::makeSrc(eyes[e], w, h), e, 0)) {
            yuvFail("real", why);
            return false;
        }
    }
    return true;
}

// 讀回會卡住幾十到一百多毫秒，只在 ab 換到直接畫的那一張做
void XrVideo::yuvCheck(const pl_frame* mapped, const pl_frame* targetProto)
{
    const pl_gpu g = m_Vulkan->gpu;
    pl_tex_params tp = {};
    tp.w = m_Sw.width;
    tp.h = m_Sw.height;
    tp.format = pl_find_fmt(g, PL_FMT_UNORM, 4, 8, 8, static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
    tp.renderable = tp.host_readable = true;
    pl_tex t[2] = {tp.format != nullptr ? pl_tex_create(g, &tp) : nullptr, tp.format != nullptr ? pl_tex_create(g, &tp) : nullptr};
    pl_frame old = *targetProto;
    old.planes[0].texture = t[0];
    old.crop = {};
    std::vector<uint8_t> px[2];
    bool ok = t[0] != nullptr && t[1] != nullptr && drawVideo(mapped, &old) && yuvReal(mapped, targetProto, t[1]);
    for (int i = 0; i < 2 && ok; i++) {
        px[i].resize(static_cast<size_t>(tp.w) * static_cast<size_t>(tp.h) * 4);
        pl_tex_transfer_params d = {};
        d.tex = t[i];
        d.ptr = px[i].data();
        ok = pl_tex_download(g, &d);
    }
    if (!ok) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-YUV] check: could not compare the two paths");
    }
    else {
        int worst = 0;
        size_t over1 = 0;
        for (size_t i = 0; i < px[0].size(); i++) {
            const int d = std::abs(static_cast<int>(px[0][i]) - static_cast<int>(px[1][i]));
            worst = std::max(worst, d);
            over1 += d > 1 ? 1 : 0;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-YUV] check: %dx%d direct vs libplacebo max=%d/255 over1=%zu of %zu samples",
                    tp.w, tp.h, worst, over1, px[0].size());
    }
    pl_tex_destroy(g, &t[0]);
    pl_tex_destroy(g, &t[1]);
}

bool XrVideo::mapFrame(const AVFrame* frame, pl_frame* out, pl_tex* texSet, bool useCache, bool right)
{
    const AVFrame* src = frame;
    AVFrame* split = nullptr;
    bool ok = false;
#ifndef Q_OS_ANDROID
    // 別的 VkDevice 上的影像不能用（送進 GPU 會讓裝置遺失）。PyroWave 零拷貝的那種就在我們的裝置上，照常往下走
    if (frame->format == AV_PIX_FMT_VULKAN && frame->hw_frames_ctx != nullptr) {
        const auto* hwfc = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        const auto* vk = static_cast<const AVVulkanDeviceContext*>(hwfc->device_ctx->hwctx);
        if (vk->act_dev != m_Ctx->vkDevice()) {
            if (!m_LoggedForeignVk) {
                m_LoggedForeignVk = true;
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] decoded picture is on another Vulkan device - not drawn");
            }
            return false;
        }
    }
#endif
#ifdef HAVE_DRM
    if (frame->format == AV_PIX_FMT_DRM_PRIME) {
        const char* outcome = nullptr;
        split = PlvkCommon::splitDrmPrimeLayers(frame, &outcome);
        if (split != nullptr) {
            src = split;
        }
        if (useCache) {
            ok = (right ? m_DrmCacheR : m_DrmCache).map(m_Vulkan->gpu, src, out);
            if (!ok && !m_LoggedCacheFallback) {
                m_LoggedCacheFallback = true;
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-XR] dmabuf cache not applicable, using pl_map_avframe_ex");
            }
        }
    }
#else
    (void)useCache;
#ifndef Q_OS_ANDROID
    (void)right;
#endif
#endif
#ifdef Q_OS_ANDROID
    const bool mappedByAhb = (frame->format == AV_PIX_FMT_MEDIACODEC && m_Ahb != nullptr && frame->data[0] != nullptr);
    if (mappedByAhb) {
        ok = m_Ahb->map(m_Vulkan->gpu, m_Ctx, frame, out, right);
    }
#else
    const bool mappedByAhb = false;
#endif
    if (!ok && !mappedByAhb) {
        pl_avframe_params mp = {};
        mp.frame = src;
        mp.tex = texSet;
        ok = pl_map_avframe_ex(m_Vulkan->gpu, out, &mp);
    }
    // libplacebo 成功時自己 clone 一份持有到 pl_unmap_avframe；快取路徑不持有幀（材質在快取裡，解碼幀由
    // 呼叫端持有到 GPU 做完）。兩種情況這份改寫描述子都可以放掉
    av_frame_free(&split);
    if (ok) {
        if (mappedByAhb) {
#ifdef Q_OS_ANDROID
            m_AhbImported.fetch_add(1, std::memory_order_relaxed);
#endif
        }
        else {
            PlvkCommon::fixupMappedFrame(frame, out, false);
            if (!m_LoggedColor.exchange(true)) {
                const char* rn = av_color_range_name(frame->color_range);
                const char* sn = av_color_space_name(frame->colorspace);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-XR] video color: frame range=%s matrix=%s -> levels=%s",
                            rn ? rn : "?", sn ? sn : "?",
                            out->repr.levels == PL_COLOR_LEVELS_LIMITED ? "limited" : "full");
            }
        }
    }
    return ok;
}

bool XrVideo::pyroWaveInterop(PyroWaveVkInterop* out)
{
    if (m_Vulkan == nullptr || !m_Ctx->pyroWaveReady() || m_Ctx->vkEnabledFeatures() == nullptr) {
        return false;
    }
    const std::vector<const char*>& exts = m_Ctx->vkEnabledDeviceExtensions();
    if (m_PwHwDeviceCtx == nullptr) {
        AVBufferRef* ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
        if (ref == nullptr) {
            return false;
        }
        auto* dev = reinterpret_cast<AVHWDeviceContext*>(ref->data);
        dev->user_opaque = m_Ctx;  // avLockQueueCb
        auto* vk = static_cast<AVVulkanDeviceContext*>(dev->hwctx);
        vk->get_proc_addr = m_Ctx->vkGetInstanceProcAddr();
        vk->inst = m_Ctx->vkInstance();
        vk->phys_dev = m_Ctx->vkPhysicalDevice();
        vk->act_dev = m_Ctx->vkDevice();
        vk->device_features = *m_Ctx->vkEnabledFeatures();
        vk->enabled_inst_extensions = nullptr;  // XrContext 沒有自己開 instance 擴充（runtime 加的我們不知道）
        vk->nb_enabled_inst_extensions = 0;
        vk->enabled_dev_extensions = exts.empty() ? nullptr : exts.data();
        vk->nb_enabled_dev_extensions = static_cast<int>(exts.size());
#if LIBAVUTIL_VERSION_INT > AV_VERSION_INT(58, 9, 100)
        vk->lock_queue = avLockQueueCb;
        vk->unlock_queue = avUnlockQueueCb;
#endif
        // XrContext 只建了一個 graphics queue（同 family 也有 compute／transfer），全部指向它
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
        vk->qf[0].idx = static_cast<int>(m_Ctx->vkQueueFamily());
        vk->qf[0].num = 1;
        vk->qf[0].flags = static_cast<VkQueueFlagBits>(VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT);
        vk->qf[0].video_caps = static_cast<VkVideoCodecOperationFlagBitsKHR>(0);
        vk->nb_qf = 1;
#else
        vk->queue_family_index = static_cast<int>(m_Ctx->vkQueueFamily());
        vk->nb_graphics_queues = 1;
        vk->queue_family_tx_index = static_cast<int>(m_Ctx->vkQueueFamily());
        vk->nb_tx_queues = 1;
        vk->queue_family_comp_index = static_cast<int>(m_Ctx->vkQueueFamily());
        vk->nb_comp_queues = 1;
#endif
        const int err = av_hwdevice_ctx_init(ref);
        if (err < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PYROWAVE-ZC] av_hwdevice_ctx_init on the XR VkDevice failed: %d - copy path", err);
            av_buffer_unref(&ref);
            return false;
        }
        m_PwHwDeviceCtx = ref;
    }

    PyroWaveVkInterop info;
    info.getInstanceProcAddr = m_Ctx->vkGetInstanceProcAddr();
    info.instance = m_Ctx->vkInstance();
    info.physicalDevice = m_Ctx->vkPhysicalDevice();
    info.device = m_Ctx->vkDevice();
    info.apiVersion = m_Ctx->vkApiVersion();
    info.instanceExtensions = nullptr;
    info.numInstanceExtensions = 0;
    info.deviceExtensions = exts.empty() ? nullptr : exts.data();
    info.numDeviceExtensions = static_cast<int>(exts.size());
    info.features = m_Ctx->vkEnabledFeatures();
    // 只有一個 queue：compute／transfer 留空（bridge 依 family 去重、submit 一律用 graphics）
    info.graphics = {m_Ctx->vkQueueFamily(), 1};
    info.lockQueue = lockQueueCb;
    info.unlockQueue = unlockQueueCb;
    info.lockOpaque = m_Ctx;
    info.hwDeviceCtx = m_PwHwDeviceCtx;
    *out = info;
    return true;
}

bool XrVideo::testMap(const AVFrame* frame)
{
    if (m_Vulkan == nullptr || frame == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lk(m_TestMutex);
    // §REVIEW-1119：解碼器重建時這條執行緒和影像／全景送出同時用同一顆 pl_gpu。
    // 只拿 m_TestMutex 擋不住 tu_autotune::on_submit 崩潰。解碼器初始化才走這裡，不是每幀。
    std::lock_guard<std::mutex> submitLk(m_PlSubmitMutex);
#ifdef Q_OS_ANDROID
    // §REVIEW-1213 M20：MediaCodec 的 AHB 原本走 mapFrame → m_Ahb->map，跟 render thread 共用 AhbImporter 唯一的
    // targetTex。render thread 在 finishGpu 等 GPU 時會放掉 m_PlSubmitMutex，而手上的 pl_frame 還指著 targetTex
    // （補幀 renderSynth 回來還要再讀）；這時解碼器重建跑 testMap，同尺寸會把 target 改寫成測試幀，尺寸不同更會
    // destroyTarget → pl_tex_destroy（UAF）。改用一次性的 importer：自己的 target、command buffer、fence、匯入快取，
    // 測完就銷毀，完全不碰 render thread 那一組。解碼器初始化才走這裡，多建一組 pipeline 的成本可以接受。
    if (frame->format == AV_PIX_FMT_MEDIACODEC && m_Ahb != nullptr && frame->data[0] != nullptr) {
        AhbImporter probe{};  // 值初始化：和 make_unique 一樣，成員不留垃圾值
        QString err;
        if (!probe.init(m_Ctx, m_Vulkan->gpu, &err)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] video test map: probe importer init failed: %s",
                        qUtf8Printable(err));
            probe.destroy(m_Vulkan->gpu);
            return false;
        }
        pl_frame mapped;
        std::memset(&mapped, 0, sizeof(mapped));
        const bool ok = probe.map(m_Vulkan->gpu, m_Ctx, frame, &mapped);
        if (probe.anyFencePending()) {
            // 轉換逾時：GPU 可能還在跑那張 command buffer，銷毀它用到的物件不安全，只放掉 AHB 參照（少量洩漏）
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-QUEST-XR] video test map: conversion did not finish - abandoning the probe importer");
            probe.abandon();
            return false;
        }
        pl_gpu_finish(m_Vulkan->gpu);  // libplacebo 端對 probe target 的 hold／release 做完才銷毀
        probe.destroy(m_Vulkan->gpu);
        if (!ok) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video test map failed (format=mediacodec)");
        }
        return ok;
    }
#endif
    pl_frame mapped;
    std::memset(&mapped, 0, sizeof(mapped));
    if (!mapFrame(frame, &mapped, m_TestTex, false)) {
        const char* fmt = av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame->format));
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video test map failed (format=%s)", fmt ? fmt : "?");
        return false;
    }
    pl_unmap_avframe(m_Vulkan->gpu, &mapped);
    pl_gpu_finish(m_Vulkan->gpu);
    return true;
}

bool XrVideo::ensureSwapchain(XrSession session, int width, int height)
{
    if (m_Sw.swapchain != XR_NULL_HANDLE && m_Sw.width == width && m_Sw.height == height) {
        return true;
    }
    if (width <= 0 || height <= 0) {
        return false;
    }
    if (m_Sw.swapchain != XR_NULL_HANDLE) {
        // 解析度改變：舊的一代可能還被 XR thread 的 layer 引用（最後 release 的那張），先退休，
        // 等 XR thread 用新一代送出 xrEndFrame 後由 reapRetired() 銷毀
        // §REVIEW-1119：takeStatsDeferred 在 m_StatsMutex 裡讀 m_Sw 的寬高。這裡把 m_Sw 清成空的也要拿同一把鎖，
        // 否則和 10 秒統計資料競爭。先拿統計鎖再拿 m_SwMutex：frame thread 不會拿著 m_SwMutex 再去拿統計鎖。
        std::lock_guard<std::mutex> stats(m_StatsMutex);
        std::lock_guard<std::mutex> lk(m_SwMutex);
        // §REVIEW-1119：多格緩衝每一條的 generation 是建立時給的。XR thread 送出較新的一條之後，
        // 舊的那條已經小於 m_XrAckGeneration，下一輪 reapRetired 會立刻銷毀，但 m_RingPub 或合成器還指著它。
        // 拉到目前最新的世代，等更新的一代被 xrEndFrame 確認才銷毀；這一條的發布快照清掉，current() 才不會挑到它。
        if (m_NextGeneration > 1 && m_Sw.generation < m_NextGeneration - 1) {
            m_Sw.generation = m_NextGeneration - 1;
        }
        if (m_CurSlot >= 0 && m_CurSlot < kRing) {
            m_RingPub[m_CurSlot] = Current();
        }
        m_Retired.push_back(std::move(m_Sw));
        m_Sw = SwapchainSet();
    }

    uint32_t n = 0;
    // §REVIEW-1111（第二輪）：查不到格式清單時這一次不建（下一張再試），不要拿空清單把每個候選都判成不支援
    if (XR_FAILED(xrEnumerateSwapchainFormats(session, 0, &n, nullptr)) || n == 0) {
        return false;
    }
    std::vector<int64_t> formats(n);
    if (XR_FAILED(xrEnumerateSwapchainFormats(session, n, &n, formats.data()))) {
        return false;
    }
    formats.resize(std::min<size_t>(n, formats.size()));
    auto offered = [&](VkFormat f) {
        return std::find(formats.begin(), formats.end(), static_cast<int64_t>(f)) != formats.end();
    };

    struct Cand { VkFormat sw; VkFormat view; TargetMode mode; };
    const Cand cands[] = {
        {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, TargetMode::SrgbMutable},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM, TargetMode::SrgbMutable},
        {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, TargetMode::Float16Linear},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, TargetMode::Unorm8Linear},
        {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, TargetMode::Unorm8Linear},
    };
    const VkImageUsageFlags vkUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    for (const Cand& c : cands) {
        if (!offered(c.sw)) {
            continue;
        }
        XrSwapchainCreateInfo ci = xrS<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                        XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        if (c.mode == TargetMode::SrgbMutable) {
            ci.usageFlags |= XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
        }
        ci.format = c.sw;
        ci.sampleCount = 1;
        ci.width = static_cast<uint32_t>(width);
        ci.height = static_cast<uint32_t>(height);
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = 1;
        XrSwapchain sc = XR_NULL_HANDLE;
        XrResult r = xrCreateSwapchain(session, &ci, &sc);
        if (r == XR_ERROR_LIMIT_REACHED) {
            // 不是格式的問題，換格式也一樣；舊的銷毀之後下一張再建
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video swapchain %dx%d: runtime limit reached (%d retired still alive); retrying with the next frame",
                        width, height, static_cast<int>(m_Retired.size()));
            return false;
        }
        if (XR_FAILED(r)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video swapchain fmt=%d %s: xrCreateSwapchain=%d; trying next",
                        static_cast<int>(c.sw), modeName(static_cast<int>(c.mode)), static_cast<int>(r));
            continue;
        }
        uint32_t count = 0;
        xrEnumerateSwapchainImages(sc, 0, &count, nullptr);
        std::vector<XrSwapchainImageVulkan2KHR> imgs(count, xrS<XrSwapchainImageVulkan2KHR>(XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR));
        r = xrEnumerateSwapchainImages(sc, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
        // §REVIEW-1215 R075：第一次列舉失敗（count 留在 0）時第二次是「容量 0 的查詢」，會成功並回報實際張數；張數比配好的多就當失敗，不讀空的 imgs
        if (XR_FAILED(r) || count == 0 || count > imgs.size()) {
            xrDestroySwapchain(sc);
            continue;
        }
        std::vector<pl_tex> wrapped;
        bool wrapOk = true;
        {
            // §REVIEW-1119：pl_vulkan_wrap／pl_tex_destroy 和全景那條執行緒的送出互斥。尺寸沒變時函式開頭就返回，不加鎖。
            std::lock_guard<std::mutex> submitLk(m_PlSubmitMutex);
            for (uint32_t i = 0; i < count; i++) {
                pl_vulkan_wrap_params wp = {};
                wp.image = imgs[i].image;
                wp.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
                wp.width = width;
                wp.height = height;
                wp.depth = 0;
                wp.format = c.view;
                wp.usage = vkUsage;
                wp.debug_tag = PL_DEBUG_TAG;
                pl_tex t = pl_vulkan_wrap(m_Vulkan->gpu, &wp);
                if (t == nullptr || !t->params.renderable) {
                    if (t != nullptr) {
                        pl_tex_destroy(m_Vulkan->gpu, &t);
                    }
                    wrapOk = false;
                    break;
                }
                wrapped.push_back(t);
            }
            if (!wrapOk) {
                for (pl_tex& t : wrapped) {
                    pl_tex_destroy(m_Vulkan->gpu, &t);
                }
            }
        }
        if (!wrapOk) {
            xrDestroySwapchain(sc);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video swapchain fmt=%d view=%d %s: pl_vulkan_wrap not renderable; trying next",
                        static_cast<int>(c.sw), static_cast<int>(c.view), modeName(static_cast<int>(c.mode)));
            continue;
        }
        // §REVIEW-1119：寬高與 m_Mode 和上面同一把統計鎖。takeStatsDeferred 才不會讀到寫到一半的尺寸。
        {
            std::lock_guard<std::mutex> stats(m_StatsMutex);
            m_Sw.swapchain = sc;
            m_Sw.width = width;
            m_Sw.height = height;
            m_Sw.wrapped = std::move(wrapped);
            m_Sw.generation = m_NextGeneration++;
            m_SwFormat = c.sw;
            m_ViewFormat = c.view;
            m_Mode = c.mode;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] video swapchain gen=%llu %dx%d fmt=%d view=%d mode=%s images=%u slot=%d",
                    static_cast<unsigned long long>(m_Sw.generation), width, height, static_cast<int>(c.sw),
                    static_cast<int>(c.view), modeName(static_cast<int>(c.mode)), count, m_CurSlot);
        return true;
    }
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] no usable video swapchain format for %dx%d", width, height);
    return false;
}

bool XrVideo::ensureRingSlot(XrSession session, int slot, int width, int height)
{
    if (slot < 0 || slot >= ringSize()) {
        return false;
    }
    const int savedCur = m_CurSlot;
    {
        // 同 renderThreadMain 的換進／換出：m_Sw 只在 render thread 拿著時有效，統計鎖保護尺寸讀取
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        std::swap(m_Sw, m_RingSets[slot]);
        m_CurSlot = slot;
    }
    const bool ok = ensureSwapchain(session, width, height);
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        std::swap(m_Sw, m_RingSets[slot]);
        m_CurSlot = savedCur;
    }
    return ok;
}

void XrVideo::noteSwitchDropped()
{
    std::lock_guard<std::mutex> lk(m_StatsMutex);
    m_SwitchStats.noteDropped();
}

QImage XrVideo::readbackTexture(pl_tex tex, bool forceRgba, int maxEdge)
{
    // §REVIEW-1119：沉浸模式的 dump 材質是另外建的 UNORM8。沿用平面 swapchain 的 m_Mode／m_ViewFormat 會整張跳過，或把 RGBA 當成 BGRA。
    if ((!forceRgba && m_Mode == TargetMode::Float16Linear) || !tex->params.host_readable) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] frame dump skipped (mode=%s hostReadable=%d)",
                    modeName(static_cast<int>(m_Mode)), tex->params.host_readable ? 1 : 0);
        return QImage();
    }
    const int w = tex->params.w;
    const int h = tex->params.h;
    std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    pl_tex_transfer_params tp = {};
    tp.tex = tex;
    tp.ptr = buf.data();
    tp.row_pitch = static_cast<size_t>(w) * 4;
    if (!pl_tex_download(m_Vulkan->gpu, &tp)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] frame dump: pl_tex_download failed");
        return QImage();
    }
    const bool bgra = !forceRgba && m_ViewFormat == VK_FORMAT_B8G8R8A8_UNORM;
    // Format_ARGB32 在 little-endian 記憶體中就是 B,G,R,A
    QImage img(buf.data(), w, h, w * 4, bgra ? QImage::Format_ARGB32 : QImage::Format_RGBA8888);
    if (maxEdge <= 0) {
        return img.copy();  // 原尺寸（.shot 的左眼合成圖）
    }
    // copy()：img 借用的是 buf（區域變數），尺寸沒變時 scaled() 可能直接共用同一塊資料
    return img.scaled(QSize(maxEdge, maxEdge), Qt::KeepAspectRatio, Qt::SmoothTransformation).copy();
}

void XrVideo::saveDump(const QImage& img, const QString& path, int srcW, int srcH)
{
    if (img.isNull()) {
        return;
    }
    if (img.save(path, "PNG")) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] frame dump: %s (%dx%d from %dx%d, mode=%s)",
                    qUtf8Printable(path), img.width(), img.height(), srcW, srcH, modeName(static_cast<int>(m_Mode)));
    }
    else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] frame dump: saving %s failed", qUtf8Printable(path));
    }
}

void XrVideo::dumpTexture(pl_tex tex, const QString& path)
{
    saveDump(readbackTexture(tex), path, tex->params.w, tex->params.h);
}

// §VR-GAME-MV（dev，連續傾印）：swapchain 上半是真幀、下半是合成那一格（兩眼並排）。只留左眼、縮成一半，RGB888 附加到 -burst.raw；
// -burst.txt 每張一行：序號 寬 高 種類 pts（種類：1＝外部 MV 合成、0＝區塊比對合成、2＝沒開補幀，下半是同一張真幀＝頭盔顯示兩次、
// 5＝重送幀沿用上一筆外部 MV 續推）。
// 離線用 scripts/vr/burst_video.py 接成「真、合成、真、合成…」的影片。single＝tex 只有真幀（沒開補幀），上下各放一份。
// abExtra＝同幀 A/B 的另一張（種類 3：同一張真幀、同一份遊戲 MV、不看深度）：序號跟緊接著寫的那一張相同，不算進張數。
void XrVideo::burstWrite(pl_tex tex, bool external, int64_t pts, bool single, bool abExtra, bool hold)
{
    QImage img = readbackTexture(tex);
    if (single && !img.isNull()) {
        QImage two(img.width(), img.height() * 2, img.format());
        for (int y = 0; y < img.height(); y++) {
            const size_t bpl = static_cast<size_t>(img.bytesPerLine());
            std::memcpy(two.scanLine(y), img.constScanLine(y), bpl);
            std::memcpy(two.scanLine(y + img.height()), img.constScanLine(y), bpl);
        }
        img = two;
    }
    if (img.isNull()) {
        m_BurstLeft = 0;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] burst dump: readback failed - stopped");
        return;
    }
    const int ew = m_BurstEyeOnly ? img.width() : img.width() / 2;  // 快速傾印的小圖只有左眼
    const QImage eye = img.copy(0, 0, ew, img.height())
                           .scaled(ew / 2, img.height() / 2, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                           .convertToFormat(QImage::Format_RGB888);
    QFile raw(m_Config.dumpPath + QLatin1String("-burst.raw"));
    QFile idx(m_Config.dumpPath + QLatin1String("-burst.txt"));
    bool ok = raw.open(QIODevice::Append) && idx.open(QIODevice::Append | QIODevice::Text);
    if (ok) {
        for (int y = 0; y < eye.height() && ok; y++) {
            ok = raw.write(reinterpret_cast<const char*>(eye.constScanLine(y)), static_cast<qint64>(eye.width()) * 3) ==
                 static_cast<qint64>(eye.width()) * 3;
        }
        ok = ok && idx.write(QStringLiteral("%1 %2 %3 %4 %5\n")
                                 .arg(m_BurstDone)
                                 .arg(eye.width())
                                 .arg(eye.height())
                                 .arg(m_BurstKindOverride >= 0 ? m_BurstKindOverride : (abExtra ? 3 : (single ? 2 : (hold ? 5 : (external ? 1 : 0)))))
                                 .arg(static_cast<long long>(pts))
                                 .toLatin1()) > 0;
    }
    if (!ok) {
        m_BurstLeft = 0;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] burst dump: write failed - stopped");
        return;
    }
    if (abExtra) {
        return;
    }
    m_BurstDone++;
    if (--m_BurstLeft == 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] burst dump: done (%d frames)", m_BurstDone);
    }
}

// dev：截一張（見 xrvideo.h 的 m_ShotName）。呼叫端在 burstCheckFlag 之前呼叫，共用它「每 60 張看一次」的節拍
// §REVIEW-1215 R075：不修——連續傾印進行中 burstCheckFlag 不推進 m_BurstNextCheck，這裡會每張試開一次 .shot。
// 只在帶 --xr-dump-frame 的 dev 場次、傾印期間發生（一次開檔失敗）；加上同樣的閘門會讓傾印期間截不到 .shot，改了驗測工具的行為。
void XrVideo::shotCheckFlag()
{
    if (m_Config.dumpPath.isEmpty() || !m_ShotName.isEmpty() || m_TotalDrawn < m_BurstNextCheck) {
        return;
    }
    QFile flag(m_Config.dumpPath + QLatin1String(".shot"));
    if (!flag.open(QIODevice::ReadOnly)) {
        return;
    }
    const QString raw = QString::fromLatin1(flag.readAll()).trimmed();
    flag.close();
    flag.remove();
    QString name;
    for (const QChar c : raw) {
        if ((c.isLetterOrNumber() && c.unicode() < 128) || c == QLatin1Char('-') || c == QLatin1Char('_')) {
            name += c;
        }
        if (name.size() >= 40) {
            break;
        }
    }
    m_ShotName = name.isEmpty() ? QStringLiteral("x") : name;
}

void XrVideo::shotSaveIfPending(pl_tex tex, int eyeH)
{
    if (m_ShotName.isEmpty() || tex == nullptr) {
        return;
    }
    QString p = m_Config.dumpPath;
    const int dot = p.lastIndexOf(QLatin1Char('.'));
    const int sep = std::max(p.lastIndexOf(QLatin1Char('/')), p.lastIndexOf(QLatin1Char('\\')));
    if (dot > sep) {
        p.truncate(dot);
    }
    p += QStringLiteral("-shot-") + m_ShotName;
    const QString base = p;
    p += QStringLiteral(".png");
    dumpTexture(tex, p);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] shot: %s (%dx%d)", qUtf8Printable(p), tex->params.w, tex->params.h);
    if (m_Config.shotLeftEye && eyeH > 0) {
        const QImage full = readbackTexture(tex, false, 0);
        if (!full.isNull()) {
            m_Config.shotLeftEye(full.copy(0, 0, full.width() / 2, std::min(eyeH, full.height())), base + QStringLiteral("-status.png"));
        }
    }
    m_ShotName.clear();
}

// dev（--vr-dump-slots）：左眼（分塊時是左上那塊全視野）縮成一半留一份在 GPU。材質在開始的那一刻一次建好，錄的時候每張只多一個 blit
void XrVideo::slotCapture(pl_tex tex, int eyeH, int64_t pts, int step, const VIPLE_VR_FRAME_META& meta)
{
    if (xrdev::slotDumpPath.empty() || m_SlotDone || tex == nullptr) {
        return;
    }
    const uint64_t now = nowUs();
    if (m_SlotT0Us == 0) {
        m_SlotT0Us = now;
    }
    if (now - m_SlotT0Us < static_cast<uint64_t>(xrdev::slotDumpStartSec) * 1000000ull) {
        return;
    }
    pl_gpu g = m_Vulkan->gpu;
    const int ew = m_Config.flatSynth ? tex->params.w : tex->params.w / 2;  // 平面桌面沒有左右眼：整張
    if (m_SlotTex.empty()) {
        pl_tex_params tp = {};
        tp.w = ew / 2;
        tp.h = eyeH / 2;
        tp.format = tex->params.format;
        tp.blit_dst = true;
        tp.host_readable = true;
        for (int i = 0; i < xrdev::slotDumpCount && tex->params.blit_src; i++) {
            pl_tex t = pl_tex_create(g, &tp);
            if (t == nullptr) {
                break;
            }
            m_SlotTex.push_back(t);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] slot dump: %d images of %dx%d", static_cast<int>(m_SlotTex.size()), tp.w, tp.h);
        if (m_SlotTex.empty()) {
            m_SlotDone = true;
            return;
        }
    }
    if (m_SlotRecs.size() >= m_SlotTex.size()) {
        return;  // 錄滿了，下一張影像開始時寫檔
    }
    pl_tex_blit_params bp = {};
    bp.src = tex;
    bp.dst = m_SlotTex[m_SlotRecs.size()];
    bp.src_rc = {0, 0, 0, ew, eyeH, 1};
    bp.dst_rc = {0, 0, 0, bp.dst->params.w, bp.dst->params.h, 1};
    bp.sample_mode = PL_TEX_SAMPLE_LINEAR;
    pl_tex_blit(g, &bp);
    SlotRec rec = {pts, step, meta};
    if (m_Config.flatSynth) {
        const bool pushed = step > 0 || m_FlatBase > 0 || m_FlatLead > 0.02f;
        rec.push = pushed ? xrflat::pushAt(m_FlatLead, m_FlatSlotK.load(std::memory_order_relaxed), m_FlatBase + step) : 0.0f;
        if (step == 0) {
            rec.field = m_FlatField;
        }
    }
    m_SlotRecs.push_back(std::move(rec));
}

// <路徑>.raw＝RGB888 接在一起；<路徑>.txt 每張一行：寬 高 pts 步數 方向（x y z w）位置（x y z）。平面桌面每行最後多一欄＝往前推了
// 幾個向量，另存 <路徑>.mv：每張真的影像一筆，int32 的 第幾張、格數寬、高、每格像素、影像寬、高，接著 float32 的位移（同 FlatMv::Field::xy）
void XrVideo::slotFlush()
{
    m_SlotDone = true;
    const QString base = QString::fromStdString(xrdev::slotDumpPath);
    QFile raw(base + QLatin1String(".raw")), idx(base + QLatin1String(".txt"));
    QFile mvs(base + QLatin1String(".mv"));
    const bool ok = raw.open(QIODevice::WriteOnly) && idx.open(QIODevice::WriteOnly | QIODevice::Text) &&
                    (!m_Config.flatSynth || mvs.open(QIODevice::WriteOnly));
    for (size_t i = 0; ok && i < m_SlotRecs.size(); i++) {
        const QImage img = readbackTexture(m_SlotTex[i], false, 0).convertToFormat(QImage::Format_RGB888);
        const SlotRec& r = m_SlotRecs[i];
        for (int y = 0; y < img.height(); y++) {
            raw.write(reinterpret_cast<const char*>(img.constScanLine(y)), static_cast<qint64>(img.width()) * 3);
        }
        idx.write(QString::asprintf("%d %d %lld %d %.7f %.7f %.7f %.7f %.5f %.5f %.5f", img.width(), img.height(),
                                    static_cast<long long>(r.pts), r.step, r.meta.renderRot[0], r.meta.renderRot[1], r.meta.renderRot[2],
                                    r.meta.renderRot[3], r.meta.renderPos[0], r.meta.renderPos[1], r.meta.renderPos[2]).toLatin1());
        idx.write(m_Config.flatSynth ? QString::asprintf(" %.4f\n", static_cast<double>(r.push)).toLatin1() : QByteArray("\n"));
        if (!r.field.xy.empty()) {
            const int32_t head[6] = {static_cast<int32_t>(i), r.field.gridW, r.field.gridH, r.field.cell, r.field.srcW, r.field.srcH};
            mvs.write(reinterpret_cast<const char*>(head), sizeof(head));
            mvs.write(reinterpret_cast<const char*>(r.field.xy.data()), static_cast<qint64>(r.field.xy.size() * sizeof(float)));
        }
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] slot dump: %s, %d images", ok ? "done" : "cannot write", static_cast<int>(m_SlotRecs.size()));
    for (pl_tex& t : m_SlotTex) {
        pl_tex_destroy(m_Vulkan->gpu, &t);
    }
    m_SlotTex.clear();
    m_SlotRecs.clear();
}

// 連續傾印的開始訊號（約每 60 張看一次 <dump 路徑>.burst，內容＝張數）。fast＝這一張走 renderSynth（補幀、不分塊）：用快速傾印
void XrVideo::burstCheckFlag(bool fast)
{
    if (m_Config.dumpPath.isEmpty() || m_BurstLeft != 0 || m_BurstCapLeft != 0 || m_BurstFlush || m_TotalDrawn < m_BurstNextCheck) {
        return;
    }
    m_BurstNextCheck = m_TotalDrawn + 60;
    QFile flag(m_Config.dumpPath + QLatin1String(".burst"));
    if (!flag.open(QIODevice::ReadOnly)) {
        return;
    }
    bool ok = false;
    const int n = QString::fromLatin1(flag.readAll()).trimmed().toInt(&ok);
    flag.close();
    flag.remove();
    if (!ok || n <= 0) {
        return;
    }
    if (fast) {
        m_BurstCapLeft = std::min(n, 500);  // 每張 0.8 MB 的 GPU 記憶體
    }
    else {
        m_BurstLeft = std::min(n, 2000);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] burst dump: %d frames (%s) -> %s-burst.raw", fast ? m_BurstCapLeft : m_BurstLeft,
                fast ? "gpu ring" : "readback", qUtf8Printable(m_Config.dumpPath));
}

// §VR-GAME-MV（dev，快速連續傾印）：補幀（不分塊）時不在每一張讀回整張 swapchain 影像（74 MB、約 55 ms，會把頭盔拖到每秒十幾張，
// 跳幀之後重送幀續推、MV 採用率這些與節拍有關的行為都量不到）。改成每一張用同一支合成 shader 多畫一張左眼小圖（320x640）留在 GPU，
// 張數到了再一次讀回寫檔（這時才卡住 render thread 一下）。輸出格式與 burstWrite 的完全相同。
void XrVideo::burstFlush()
{
    m_BurstFlush = false;
    int mains = 0;
    for (const BurstRec& r : m_BurstRecs) {
        mains += (r.kind != 3 && r.kind != 6) ? 1 : 0;
    }
    m_BurstLeft = mains;
    m_BurstEyeOnly = true;
    for (const BurstRec& r : m_BurstRecs) {
        if (m_BurstLeft <= 0 && r.kind != 3 && r.kind != 6) {
            break;  // burstWrite 失敗時會把 m_BurstLeft 歸零
        }
        m_BurstKindOverride = r.kind == 6 ? 6 : -1;
        burstWrite(m_BurstRing[static_cast<size_t>(r.tex)], r.kind == 1, r.pts, false, r.kind == 3 || r.kind == 6, r.kind == 5);
        m_BurstKindOverride = -1;
    }
    m_BurstEyeOnly = false;
    m_BurstLeft = 0;
    for (pl_tex& t : m_BurstRing) {
        pl_tex_destroy(m_Vulkan->gpu, &t);
    }
    m_BurstRing.clear();
    m_BurstRecs.clear();
}

void XrVideo::dumpSynthInputs(const QString& prevPath, const QString& curPath, const QString& flowPath)
{
    pl_gpu g = m_Vulkan->gpu;
    // renderSynth 結束時 m_SmallCur 已經換到下一張要寫的那一格：它現在指的是上一張，另一格才是這一張
    const pl_tex smalls[2] = {m_Small[m_SmallCur], m_Small[m_SmallCur ^ 1]};
    const QString* paths[2] = {&prevPath, &curPath};
    pl_tex flow = m_Flow;
    for (pl_tex t : {smalls[0], smalls[1], flow}) {
        if (t == nullptr || !t->params.host_readable) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] synth input dump skipped (texture not readable)");
            return;
        }
    }
    auto download = [g](pl_tex t, std::vector<uint8_t>* buf) {
        const size_t texel = t->params.format->texel_size;
        buf->resize(static_cast<size_t>(t->params.w) * static_cast<size_t>(t->params.h) * texel);
        pl_tex_transfer_params tp = {};
        tp.tex = t;
        tp.ptr = buf->data();
        tp.row_pitch = static_cast<size_t>(t->params.w) * texel;
        return pl_tex_download(g, &tp);
    };
    for (int i = 0; i < 2; i++) {
        pl_tex t = smalls[i];
        std::vector<uint8_t> buf;
        if (t->params.format->texel_size != 4 || !download(t, &buf)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] synth input dump: reading the 1/8 image failed");
            return;
        }
        // 色版順序照材質的格式（多半是 RGBA）；離線只拿它算亮度，順序不影響比對
        const QImage img(buf.data(), t->params.w, t->params.h, t->params.w * 4, QImage::Format_RGBA8888);
        if (!img.save(*paths[i], "PNG")) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] synth input dump: saving %s failed", qUtf8Printable(*paths[i]));
            return;
        }
    }
    std::vector<uint8_t> fbuf;
    QFile out(flowPath);
    if (!download(flow, &fbuf) || !out.open(QIODevice::WriteOnly) ||
        out.write(reinterpret_cast<const char*>(fbuf.data()), static_cast<qint64>(fbuf.size())) != static_cast<qint64>(fbuf.size())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] synth input dump: saving %s failed", qUtf8Printable(flowPath));
        return;
    }
    float fv[4];
    float fvCyR;
    float fvU0;
    loadFoveation(fv, &fvCyR, &fvU0);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] synth input dump: %s small=%dx%d(%s) flow=%dx%d(%s, %d bytes/texel) fv=(%.4f,%.4f,%.4f,%.4f,%.4f) u0=%.4f ext=%d",
                qUtf8Printable(flowPath), smalls[1]->params.w, smalls[1]->params.h, smalls[1]->params.format->name,
                flow->params.w, flow->params.h, flow->params.format->name, static_cast<int>(flow->params.format->texel_size),
                fv[0], fv[1], fv[2], fv[3], fvCyR, fvU0, m_FlowExternal ? 1 : 0);
}

// §FLAT-SYNTH（2026-12-27）：每張真實影像開頭（renderNewFrame 任何提早返回之前）做一次。
// expected 為假就只把補幀要求關掉；否則取走這一張的向量、用上一張的結果向 FlatMv 狀態機問這一張要不要補。
void XrVideo::flatBeginRealFrame(uint64_t t0, int64_t pts90, uint32_t frameNo, bool haveFrameNo, bool idle)
{
    m_FlatInterpolate = false;
    m_FlatMvUploaded = false;
    m_FlatFullValid = false;
    m_FlatDraw = false;
    m_FlatBase = 0;
    m_FlatLead = 0.0f;
    if (!FlatMv::expected()) {
        setSynthWanted(false);
        m_FlatLastRealStartUs = 0;
        m_FlatPrevSynthMs = 0.0;
        m_FlatPrevGotVector = false;
        m_FlatPrevUsedVector = false;
        m_FlatCadence.reset();
        return;
    }
    FlatMv::Field field;
    const bool got = FlatMv::take(pts90, field);
    // 同 vkfruc 的 m_SrvGotVector：帶 host_off 或 reset 的不算收到可用向量
    const bool gotVec = got && (field.flags & (flat_mv_wire::k_flag_host_off | flat_mv_wire::k_flag_reset)) == 0;
    if (idle) {
        // 頭盔沒戴（200 ms 才取一張）：只取走向量、不呼叫 evaluateFrame，間隔歸零（下一張恢復時 realGapMs=0）
        m_FlatLastRealStartUs = 0;
        m_FlatPrevSynthMs = 0.0;
        m_FlatPrevGotVector = gotVec;
        m_FlatPrevUsedVector = false;
        m_FlatCadence.reset();
        return;
    }
    FlatMv::FrameFacts facts;
    if (m_FlatLastRealStartUs != 0 && t0 > m_FlatLastRealStartUs) {
        facts.realGapMs = static_cast<double>(t0 - m_FlatLastRealStartUs) / 1000.0;
    }
    facts.warpMs = m_FlatPrevSynthMs;
    facts.gotVector = m_FlatPrevGotVector;
    facts.usedVectors = m_FlatPrevUsedVector;
    facts.userPaused = m_FlatUserPaused.load(std::memory_order_relaxed);
    facts.resourcesOk = !m_SynthFailed.load(std::memory_order_relaxed) && !m_SynthUnavailable.load(std::memory_order_relaxed);
    facts.playRatio = 2;
    const FlatMv::FrameDecision d = FlatMv::evaluateFrame(facts);
    FlatMv::setEffectiveRatio(2);
    m_FlatInterpolate = d.interpolate;
    if (m_Config.onFlatDecision) {
        m_Config.onFlatDecision(d);
    }
    if (d.interpolate != m_SynthWant.load(std::memory_order_relaxed)) {
        setSynthWanted(d.interpolate);
    }
    if (m_FlatLoggedActive && d.interpolate != m_FlatActiveState) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FLAT-SYNTH] %s (state=%s, reason=%s)",
                    d.interpolate ? "resumed" : "stopped", FrucSession::stateCode(FlatMv::interpolationState()),
                    FrucSession::reasonCode(FlatMv::interpolationReason()));
    }
    m_FlatActiveState = d.interpolate;

    // 10 秒視窗的四類與 FlatMv::stats()（照 vkfruc 的規則：只有這一張要補時才記 used／fallback／low）
    if (got && (field.flags & flat_mv_wire::k_flag_low_confidence)) {
        m_FlatLow.fetch_add(1, std::memory_order_relaxed);
        if (d.interpolate) {
            FlatMv::stats().lowConfidence.fetch_add(1, std::memory_order_relaxed);
        }
    }
    else if (got && (field.flags & (flat_mv_wire::k_flag_host_off | flat_mv_wire::k_flag_reset))) {
        m_FlatNone.fetch_add(1, std::memory_order_relaxed);
        if (d.interpolate) {
            FlatMv::stats().fallbackBlend.fetch_add(1, std::memory_order_relaxed);
        }
    }
    else if (got && (field.flags & flat_mv_wire::k_flag_static)) {
        m_FlatStatic.fetch_add(1, std::memory_order_relaxed);
    }
    else if (got && xrflat::wantsSynth(field)) {
        m_FlatVec.fetch_add(1, std::memory_order_relaxed);
    }
    else {
        m_FlatNone.fetch_add(1, std::memory_order_relaxed);
        if (d.interpolate && !got) {
            FlatMv::stats().fallbackBlend.fetch_add(1, std::memory_order_relaxed);
        }
    }

    m_FlatLastRealStartUs = t0;
    m_FlatPrevSynthMs = 0.0;  // 這一張補成功時才設回去
    m_FlatPrevGotVector = gotVec;
    m_FlatPrevUsedVector = false;
    // 節奏：沒在補的時候也照看，恢復時才接得上
    if (m_FlatCadence == nullptr) {
        m_FlatCadence = std::make_unique<xrflat::Cadence>();
    }
    const bool still = gotVec && (field.flags & flat_mv_wire::k_flag_static) != 0;
    const bool moving = got && xrflat::wantsSynth(field);
    const xrflat::Plan plan = m_FlatCadence->onFrame(
        moving ? xrflat::Kind::Moving : still ? xrflat::Kind::Still : xrflat::Kind::Other,
        pts90 != AV_NOPTS_VALUE ? pts90 : -1, haveFrameNo, frameNo, m_TlAt,
        static_cast<double>(m_Grid.load(std::memory_order_relaxed) >> 32) * 0.09);
    if (moving) {
        m_FlatBgMoves = xrflat::backgroundMoves(field, m_FlatBgMoves);  // §FLAT-OCCLUDE
        m_FlatField = std::move(field);  // 重複的影像接著推時還要用
        m_FlatSlotK.store(plan.k, std::memory_order_relaxed);
    }
    m_FlatDraw = plan.draw && d.interpolate;
    m_FlatBase = m_FlatDraw ? plan.base : 0;
    m_FlatLead = m_FlatDraw ? plan.lead : 0.0f;
    m_FlatHold.fetch_add(m_FlatBase > 0 ? 1 : 0, std::memory_order_relaxed);
    m_FlatSlow.fetch_add(moving && m_FlatCadence->slow() ? 1 : 0, std::memory_order_relaxed);
}

bool XrVideo::renderNewFrame(AVFrame* frame, uint32_t mboxUs, bool immersive)
{
    const uint64_t t0 = nowUs();
    // §VR-LDIAG：發布紀錄要帶 pts（host 的 Present 時刻，90 kHz）；發布時 frame 可能已經放掉，先抄下來
    const int64_t pts90 = frame->pts;
    // M4a R1/R4：PCVR 的 render pose（decoder 以 pts 查到後放進 VrRenderMetaRing）。只在這裡查一次：
    // render 要 10～20 ms，期間 ring 會被後面的幀寫入，R1 在 render 之後才查，碰撞時查不到 → 發布成
    // 無 meta → XR thread 當成 no-video 閃一幀 loading（R4 實測每 10 s 約 2 次）。
    bool hasMeta = false;
    VIPLE_VR_FRAME_META meta = {};
    uint64_t decodeNs = 0;  // §VR-MTP-SPLIT：解碼完成時刻（ns steady；只用來拆 MTP）
    if (frame->pts != AV_NOPTS_VALUE && VrRenderMetaRing::lookup(frame->pts, &meta, &decodeNs)) {
        hasMeta = meta.present != 0;
    }
    // §VR-POSE-FB（2026-12-15）：server 對不到算圖姿態的那一張（POSE_FALLBACK，姿態是原點）不要放到原點去投影——
    // 那一張會被擺到和前後幀差整個頭的位置與朝向，頭盔上就是「物件一閃到別的地方又回來」。有過有效姿態就沿用它
    // （見 vrposefallback.h）。之後 projection、補幀、POSEERR 用的都是發布出去的這份 meta
    if (hasMeta) {
        if (s_PoseFb.owner != this) {
            s_PoseFb = PoseFbState {};
            s_PoseFb.owner = this;
        }
        VrPoseFallback::Holder& pf = s_PoseFb.h;
        const VrPoseFallback::Result r = VrPoseFallback::apply(pf, meta.vrFlags, meta.renderRot, meta.renderPos, t0);
        if (r == VrPoseFallback::Result::Substituted && pf.run == 1 && (pf.runs <= 40 || pf.runs % 50 == 0)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-POSE-FB] frame %lld has no render pose (host fallback) after a valid one %.1f ms earlier - "
                        "reusing that pose instead of the origin (run #%u, %llu frames so far, %llu kept at origin)",
                        static_cast<long long>(frame->best_effort_timestamp), static_cast<double>(t0 - pf.atUs) / 1000.0, pf.runs,
                        static_cast<unsigned long long>(pf.substituted), static_cast<unsigned long long>(pf.keptOrigin));
        }
        else if (r == VrPoseFallback::Result::Valid && s_PoseFb.lastRun > 0 && (pf.runs <= 40 || pf.runs % 50 == 0)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-POSE-FB] render pose back after %u frame(s) without one", s_PoseFb.lastRun);
        }
        s_PoseFb.lastRun = pf.run;
    }
    // §VR-RATE-CAUSE-HOST：host 累計少出了幾個顯示格（xrrateauto.h 的 HostCadence）。每一張到這裡的影像都要餵
    // （下面因為沒有 meta 被丟掉的也算，所以放在那個 return 之前）；在 mailbox 被蓋掉的那幾張到不了這裡，
    // 幀號會不連號，那一組就不算 host。
    // 幀號的來源：解碼端送進解碼器時 pts＝幀號（ffmpeg.cpp 的 m_Pkt->pts），libavcodec 解出來時把它抄進
    // best_effort_timestamp；之後 frame->pts 被改成 RTP 時戳，best_effort_timestamp 沒有人動，
    // av_frame_clone／av_frame_copy_props 也會帶著。不經 libavcodec 的路徑（PyroWave）這一欄是 AV_NOPTS_VALUE＝
    // 拿不到幀號，這一場就不會有任何一格算成 host（行為同舊版）。
    // §VR-GAME-MV（M-MV2）：這一張的 videoFrameIndex（0x81 的 frameIndex＝解碼端的 DU.frameNumber）。
    // 拿不到幀號（PyroWave 等）就沒有外部 MV，照原本走 synthFlow
    uint32_t mvFrameIndex = 0;
    bool haveMvFrameIndex = false;
    if (pts90 != AV_NOPTS_VALUE) {
        const int64_t frameNo =
            frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : xrrate::HostCadence::kNoFrameNo;
        if (frameNo >= 0 && frameNo <= 0xffffffffll) {
            mvFrameIndex = static_cast<uint32_t>(frameNo);
            haveMvFrameIndex = true;
        }
        // §RATE-CAUSE-HOST-IDR：關鍵幀（host 收到 IDR 要求時可能直接重編上一張、也帶 REPEATED）不算 host 逾時重編。
        // §RATE-CAUSE-HOST-REPEAT：REPEATED 那一張的時戳不是 Present，另外要「到這裡的時刻」：比上一張晚 80 ms 以上才當成
        // host 逾時重編（解碼器沒標關鍵幀的 IDR 重編通常緊接著上一張到，不會被誤記）
#ifdef AV_FRAME_FLAG_KEY
        const bool keyframe = (frame->flags & AV_FRAME_FLAG_KEY) != 0;
#else
        const bool keyframe = frame->key_frame != 0;
#endif
        m_HostCadence.onFrame(frameNo, pts90, static_cast<double>(m_RatePeriodUs.load(std::memory_order_relaxed)),
                              m_StreamDiv.load(std::memory_order_relaxed),
                              hasMeta && (meta.vrFlags & VIPLE_VR_FF_REPEATED) != 0, keyframe,
                              t0 > mboxUs ? t0 - mboxUs : t0);  // 放進 mailbox 的時刻（不含 render thread 忙的時間）
        m_HostFnPairs.store(m_HostCadence.pairs(), std::memory_order_relaxed);
        m_HostFnBreaks.store(m_HostCadence.breaks(), std::memory_order_relaxed);
    }
    // §VR-SYNTH-TIMELINE。顯示週期用每格都更新的格點：m_RatePeriodUs 與 m_StreamDiv 只有自動更新率的場次才有值，手動半速沒有
    const double tlSlot90 = static_cast<double>(m_Grid.load(std::memory_order_relaxed) >> 32) * 0.09;
    int64_t tlPts = pts90 != AV_NOPTS_VALUE ? pts90 : -1;
    if (m_FlatCadence != nullptr) {
        tlPts = m_FlatCadence->stamp(tlPts, haveMvFrameIndex, mvFrameIndex, tlSlot90);  // §FLAT-SYNTH
    }
    m_TlAt = m_TlIndex.onFrame(tlPts, tlSlot90, m_Config.synth ? 2 : 1);
    if (m_Config.flatSynth) {
        // §FLAT-SYNTH：任何提早返回之前，每張真實影像做一次
        flatBeginRealFrame(t0, pts90, haveMvFrameIndex ? mvFrameIndex : 0u, haveMvFrameIndex,
                           m_DisplayIdle.load(std::memory_order_acquire));
    }
    if (m_Config.requireMeta && !hasMeta) {
        av_frame_free(&frame);
        noteSwitchDropped();
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_NoMetaDropped++;
        return false;
    }
    // §VR-GAME-MV（M-MV2）：以幀號查這一張的外部遊戲 MV（renderSynth／renderTilesSynth 合成那一格用）。
    // 查不到（沒協商、遊戲沒開超解析度、分片掉包、解碼失敗或還沒到）就照原本走 synthFlow；
    // 連續可用張數在這裡累加，中斷、RESET、網格或 frameStep 改變都會歸零（§8.3 的 30 張穩定期）。
    // server 是「這一幀的影像封包送完之後才送 MV」（§8.2），偶爾會比第一次查詢晚到：合成之前再查一次（extMvTryLookup）
    if (m_BurstFlush) {
        burstFlush();  // dev：快速連續傾印錄滿了，這裡一次讀回寫檔
    }
    if (!m_SlotTex.empty() && m_SlotRecs.size() >= m_SlotTex.size()) {
        slotFlush();  // dev（--vr-dump-slots）
    }
    // §VR-SRVMV-AUTO：先結算上一張（m_CurExtMv 還是上一張的）再重置。這一張只在模式上需要時才等結算：
    // 平面補幀（flatSynth）、全景（immersive）、補幀關著或沒有幀號時不計——那些路徑不走 serverMvOnly 也不查主機向量；
    // 沒有 meta 被丟掉的張在上面就回去了、不會進來結算也不會被排上，上一張的結算留到下一張進來時做（結果還是上一張的）。
    settleSrvAutoSample(t0);
    m_CurExtMv.reset();
    m_CurIsRepeat = false;
    m_ExtMvFrameIndex = mvFrameIndex;
    m_HaveExtMvFrameIndex = haveMvFrameIndex;
    m_SrvAutoPending = m_Config.gameMv && m_Config.synth && !m_Config.flatSynth && !immersive && haveMvFrameIndex &&
                       m_Config.synthServerOnly && m_SrvMvAgreed.load(std::memory_order_relaxed) &&
                       m_SrvMvNeedsHit.load(std::memory_order_relaxed);
    extMvTryLookup();
    if (m_Config.gameMv) {
        vrgamemv::Ring::instance().logIfDue(t0);
    }
    // §REVIEW-1119：模式由 renderThreadMain 讀一次傳進來。這裡再讀，切回平面的空窗會跳過 ensureSwapchain 仍走平面路徑。
    if (immersive) {
        return renderEquiFrame(frame, t0);  // §VR-PLAYER（V2）
    }

    // §REVIEW-1104：平面路徑錄製與送出 libplacebo 時拿送出鎖，和全景投影互斥，否則驅動會在 tu_autotune::on_submit 崩潰
    std::unique_lock<std::mutex> submitLock(m_PlSubmitMutex);

    pl_gpu g = m_Vulkan->gpu;
    // §VR-XRLOOP（量測）：這一張影像的 swapchain 呼叫花多久。先記在這裡，等下面本來就要拿 m_StatsMutex 的地方
    // 一起寫回（flushSwLocked）——不為了量測多拿一次鎖
    struct {
        uint32_t waitUs[2] = {};  // xrWaitSwapchainImage；補幀開著時一張影像 acquire 兩次
        int waits = 0;
        uint32_t notOk = 0;       // 回的不是 XR_SUCCESS 的次數
        uint32_t relMaxUs = 0;    // xrReleaseSwapchainImage 的最大值
    } swm;
    auto sat32 = [](uint64_t v) { return static_cast<uint32_t>(std::min<uint64_t>(v, 0xffffffffu)); };
    auto flushSwLocked = [&]() {  // 呼叫端持 m_StatsMutex
        for (int i = 0; i < swm.waits; i++) {
            m_Diag.swWaitUs.push_back(swm.waitUs[i]);
        }
        m_Diag.swNotOk += swm.notOk;
        m_Diag.relMaxUs = std::max(m_Diag.relMaxUs, swm.relMaxUs);
        swm.waits = 0;
        swm.notOk = 0;
        swm.relMaxUs = 0;
    };
    // 取一張 swapchain 影像並交給 libplacebo。OpenXR（Vulkan）：acquire 後彩色影像在 COLOR_ATTACHMENT_OPTIMAL，
    // release 前也要回到這個 layout
    // §VR-SWAP-REUSE（2026-12-05 晚）：補幀的配置下，拿到的這一張影像如果剛剛才可能被 xrEndFrame 送出去（兩張串流影像
    // 擠在一起到時，3 張輪流的 swapchain 影像 2～5 ms 就輪回來），runtime 不會替我們擋（xrWaitSwapchainImage 從不等），
    // 太早改寫的話那一格顯示的可能是新內容配舊姿態（推論，頭盔上還沒有證實）。補幀那一半在 acquire 之前就先看過
    //（不夠久就不畫，見下面 §VR-SYNTH-BUSY 那一段）；真的那一半不能不畫，這裡只量測、不等。規則見 xrsynthguard.h
    // lowerValid＝這張影像的下半是補出來的畫面；writesLower＝這一次連下半也要畫
    auto reuseReleased = [&](bool lowerValid, uint64_t relNo) { m_Sw.reuse.onRelease(nowUs(), lowerValid, relNo); };
    auto reusePeriodUs = [&]() { return static_cast<uint32_t>(m_Grid.load(std::memory_order_relaxed) >> 32); };
    // 量測：這一次改寫距離「最後一次可能被送出去」多久，分四級記（不到 0.5／0.75／1／1.25 個顯示週期）
    auto reuseNoteGap = [&](uint64_t goneUs, uint32_t periodUs) {
        const int c = xrsynth::SwapReuse::gapClass(goneUs, periodUs);
        if (c < 4) {
            m_ReuseGap[c].fetch_add(1, std::memory_order_relaxed);
        }
    };
    auto acquire = [&](pl_tex* texOut, bool writesLower = false) {
        uint32_t idx = 0;
        // §REVIEW-1119：逾時時影像仍是 acquired。再 acquire 會拿到新索引，接下來的 wait 等的卻是較舊的那張，
        // 寫進 wrapped[新索引] 就和 wait／release 錯位。沿用同一個索引繼續等。
        if (m_Sw.pendingWait >= 0) {
            idx = static_cast<uint32_t>(m_Sw.pendingWait);
            if (m_Sw.swapchain == XR_NULL_HANDLE || idx >= m_Sw.wrapped.size()) {
                m_Sw.pendingWait = -1;
                return false;
            }
        } else {
            if (m_Sw.swapchain == XR_NULL_HANDLE) {
                return false;
            }
            XrSwapchainImageAcquireInfo ai = xrS<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
            XrResult r;
            {
                std::lock_guard<std::mutex> lk(m_Ctx->queueMutex());
                r = xrAcquireSwapchainImage(m_Sw.swapchain, &ai, &idx);
            }
            if (XR_FAILED(r) || idx >= m_Sw.wrapped.size()) {
                return false;
            }
            m_Sw.pendingWait = static_cast<int>(idx);
        }
        XrSwapchainImageWaitInfo wi = xrS<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
        wi.timeout = 100000000;  // 100 ms
        // §VR-XRLOOP：只量這個呼叫花多久、回的是不是 XR_SUCCESS（等到逾時回 XR_TIMEOUT_EXPIRED，也是成功碼）。
        const uint64_t tw0 = nowUs();
        XrResult wr = xrWaitSwapchainImage(m_Sw.swapchain, &wi);
        // §REVIEW-1111（第二輪）：逾時（合成器還沒放掉這張）照規格可以再等——最多再等 4 次（共 500 ms），
        // 不要在合成器還在讀的影像上畫。到目前為止的 log 裡沒有發生過（swNotOk 一直是 0）。
        for (int again = 0; wr == XR_TIMEOUT_EXPIRED && again < 4; again++) {
            wr = xrWaitSwapchainImage(m_Sw.swapchain, &wi);
        }
        if (swm.waits < 2) {
            swm.waitUs[swm.waits++] = sat32(nowUs() - tw0);
        }
        swm.notOk += wr != XR_SUCCESS ? 1u : 0u;
        // §REVIEW-1119：XR_TIMEOUT_EXPIRED 是成功類回傳值（XR_FAILED 為 false），但影像還在合成器手上，不可以畫。
        // 逾時留著 pendingWait。硬失敗才 release：不放的話這張影像會一直佔著，下一張 acquire 又對不齊。
        if (wr != XR_SUCCESS) {
            if (XR_FAILED(wr)) {
                XrSwapchainImageReleaseInfo ri = xrS<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
                std::lock_guard<std::mutex> lk(m_Ctx->queueMutex());
                xrReleaseSwapchainImage(m_Sw.swapchain, &ri);
                m_Sw.pendingWait = -1;
                m_Sw.reuse.reset(m_Sw.wrapped.size());  // 這張沒畫就放掉了：紀錄從頭來
            }
            return false;
        }
        m_Sw.pendingWait = -1;
        if (m_Sw.reuse.img.size() != m_Sw.wrapped.size()) {
            m_Sw.reuse.reset(m_Sw.wrapped.size());
        }
        if (m_Config.synth) {
            // 只量測、不等（複核後的決定）：在這裡等會把影像 render thread 佔住最長一個顯示週期——真的影像晚一格顯示，
            // 等的時候再到的影像會在信箱裡被蓋掉（§VR-SYNTH-BUSY 就是為了避免這件事）。「送出後太快被改寫」本身還沒有
            // 在頭盔上證實，不拿確定的延遲去換。這裡記下「照規則本來要等」的次數與最長要等多久（行尾的 reuseEarly）：
            // 補幀那一半已經在 acquire 之前擋掉了，會記到這裡的是真的那一半（三張影像擠在一起）與輪流順序猜錯的時候。
            // 12-06 配戴落在判定表第三格（閃格還在、這一欄每 10 秒 9～41）→ 2026-12-06 起補幀時兩條 swapchain 輪流
            //（§VR-SYNTH-RING，見 xrsynthguard.h 的 SubmitLog 上方），兩張擠在一起時這一欄應該歸零
            const uint32_t periodUs = reusePeriodUs();
            const uint64_t tNow = nowUs();
            reuseNoteGap(m_Sw.reuse.goneUs(static_cast<int>(idx), tNow, periodUs, writesLower), periodUs);
            const uint32_t waitUs = m_Sw.reuse.waitUs(static_cast<int>(idx), tNow, periodUs, writesLower);
            if (waitUs > 0) {
                m_ReuseEarly.fetch_add(1, std::memory_order_relaxed);
                if (waitUs > m_ReuseEarlyMaxUs.load(std::memory_order_relaxed)) {
                    m_ReuseEarlyMaxUs.store(waitUs, std::memory_order_relaxed);
                }
            }
            // §VR-SYNTH-RING（量測）：上面是「可能被送出」的上界；這裡查 frame thread 的送出紀錄，這一張上一次 release 之後
            // 真的被 xrEndFrame 送出過、而且離最後一次送出不到一個顯示週期，才記進 reuseReal（分三級，同 reuseGap 的前三級）。
            // frame thread 是在 xrEndFrame 返回、放掉 queue 鎖之後才記，中間這幾微秒內的改寫會漏記（只會少算）
            const uint64_t relNo = m_Sw.reuse.relNoOf(static_cast<int>(idx));
            uint64_t usedUs = 0;
            if (relNo != 0) {
                std::lock_guard<std::mutex> lk(m_SwMutex);
                usedUs = m_SubLog.lastUse(m_Sw.generation, relNo, writesLower);
            }
            int realClass = 4;
            if (usedUs != 0 && periodUs != 0) {
                realClass = xrsynth::SwapReuse::gapClass(tNow > usedUs ? tNow - usedUs : 0, periodUs);
                if (realClass < 3) {
                    m_ReuseReal[realClass].fetch_add(1, std::memory_order_relaxed);
                }
            }
            // 事件行（每秒最多一筆，給之後配戴逐次對時）：t＝steady 時鐘（µs，和 [VIPLE-VR-GUARD-EV]、--dump-bitstream 的
            // 顯示紀錄同一個鐘）；frame＝要寫進去的那一張串流影像的發布序號
            uint32_t evSkipped = 0;
            if ((realClass < 3 || waitUs > 0) && m_ReuseEv.due(tNow, &evSkipped)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-REUSE-EV] t=%llu kind=%s frame=%llu slot=%d img=%u half=%s sinceSubmit=%lld us early=%u us "
                            "period=%u us (+%u not printed)",
                            static_cast<unsigned long long>(tNow), realClass < 3 ? "real" : "early",
                            static_cast<unsigned long long>(m_Published.seq + (writesLower ? 0u : 1u)), m_CurSlot, idx,
                            writesLower ? "both" : "top",
                            usedUs != 0 ? static_cast<long long>(tNow > usedUs ? tNow - usedUs : 0) : -1LL, waitUs, periodUs,
                            evSkipped);
            }
        }
        m_Sw.reuse.onAcquire(static_cast<int>(idx));
        pl_vulkan_release_params rp = {};
        rp.tex = m_Sw.wrapped[idx];
        rp.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        rp.qf = VK_QUEUE_FAMILY_IGNORED;
        pl_vulkan_release_ex(g, &rp);
        *texOut = m_Sw.wrapped[idx];
        return true;
    };
    // GPU 做完才 release 給 runtime、才放掉解碼幀。X3 起這裡是影像 render thread，不再阻塞 XR frame thread。
    // M4a 收尾：先以有上限的 timeline 等待確認 hold 的 semaphore 到了（pl_gpu_finish 沒有逾時；runtime 串流
    // 中死掉時 GPU 工作可能永遠等不到結果，R4 在 S1 卡了 7 分鐘），到了再 pl_gpu_finish（此時立即返回）。
    // 回傳 1＝做完、0＝hold 失敗（照舊 pl_gpu_finish）、-1＝GPU 卡住
    // §VR-XRLOOP：submitUs 帶回 hold 返回的時刻——這張影像的每一筆 GPU 工作到這裡都送出去了（hold 失敗時不動它）
    // §VR-LATCH-FLIGHT：flight＝這一批做完就會發布成新的一張（第一批、畫成功了、而且這一場開了 flightNotify）。
    // 送出之後、等 GPU 之前就標成「在途」——等 GPU 做完才標就沒有意義了。先存時刻、再存序號（兩個是一對，見 xrvideo.h）；
    // m_Published.seq 只有這條執行緒會寫，不必拿 m_SwMutex 讀。標了之後只有兩條路：發布（下面清掉），或 GPU 卡住
    // （wedged 清掉）。這兩個 atomic 一律用預設的順序（seq_cst），flightInfo() 的讀法靠它
    auto finishGpu = [&](pl_tex tex, uint64_t& submitUs, bool flight) {
        pl_vulkan_hold_params hp = {};
        hp.tex = tex;
        hp.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        hp.qf = VK_QUEUE_FAMILY_IGNORED;
        hp.semaphore.sem = m_Sem;
        hp.semaphore.value = ++m_SemValue;
        if (!pl_vulkan_hold_ex(g, &hp)) {
            // §REVIEW-1104：hold 失敗時 pl_gpu_finish 會等 GPU，這段不持送出鎖
            submitLock.unlock();
            pl_gpu_finish(g);
            submitLock.lock();
            return 0;
        }
        submitUs = nowUs();
        if (flight) {
            m_FlightSubmitUs.store(submitUs);
            m_FlightSeq.store(m_Published.seq + 1);
        }
        // §REVIEW-1104：等 GPU 最長 1 秒，這段不持送出鎖，返回後的 unmap 與補幀才再互斥
        submitLock.unlock();
        const bool gpuDone = m_Ctx->waitSemaphoreBounded(m_Sem, hp.semaphore.value, 1000000000ull);
        submitLock.lock();
        if (!gpuDone) {
            return -1;
        }
        pl_gpu_finish(g);
        return 1;
    };
    auto releaseImage = [&](bool lowerValid = false) {
        if (m_Config.synth && m_CurSlot >= 0) {
            // §VR-SYNTH-TIMELINE：這一條馬上換成別張，frame thread 不可以再照舊的內容時刻挑它（發布時才填新的）
            std::lock_guard<std::mutex> lk(m_SwMutex);
            m_RingPub[m_CurSlot].at = xrtl::kNone;
        }
        XrSwapchainImageReleaseInfo ri = xrS<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
        std::lock_guard<std::mutex> lk(m_Ctx->queueMutex());
        const uint64_t tr0 = nowUs();  // §VR-XRLOOP：這個呼叫本身花多久（前後各取一次時鐘，都在 queue 鎖內）
        xrReleaseSwapchainImage(m_Sw.swapchain, &ri);
        swm.relMaxUs = std::max(swm.relMaxUs, sat32(nowUs() - tr0));
        const uint64_t no = m_ReleaseNo.fetch_add(1, std::memory_order_relaxed) + 1;
        reuseReleased(lowerValid, no);  // §VR-SWAP-REUSE（§VR-SYNTH-RING：連 release 序號一起記）
        m_RingLastWriteSlot = m_CurSlot;
        if (m_CurSlot >= 0) {
            m_RingRel[m_CurSlot].store(no, std::memory_order_relaxed);  // §VR-BUFFER
        }
        return no;
    };
    // §VR-DUAL-EYE：右眼跟著 frame 一起來（掛在左眼上），和左眼一起 map、離開這個函式時放掉。平常 m_DualRight 是 nullptr、
    // fw 就是 frame->width，下面每一條路都和以前一樣
    const AVFrame* const rightFrame = VrDualEye::rightOf(frame);
    const int fw = VrDualEye::packedWidth(frame);
    struct RightMap {
        pl_gpu g;
        const pl_frame** slot;
        pl_frame f = {};
        bool on = false;
        RightMap(pl_gpu gpu, const pl_frame** s) : g(gpu), slot(s) {}
        ~RightMap()
        {
            *slot = nullptr;
            if (on) {
                pl_unmap_avframe(g, &f);
            }
        }
        RightMap(const RightMap&) = delete;
        RightMap& operator=(const RightMap&) = delete;
    } rightMap(g, &m_DualRight);
    auto wedged = [&](const char* why) {
        rightMap.on = false;  // GPU 可能還在讀，不 unmap（同左眼）
        if (m_Config.flightNotify) {
            // §VR-LATCH-FLIGHT：這一張不會發布了。先清在途的標記，frame thread 才不會繼續為它等（下面印 log 要時間）
            m_FlightSeq.store(0);
        }
        m_WedgedFrames.push_back(frame);  // 仍被 GPU 參照：不 unmap、不 free
        m_Ctx->markGpuWedged(why);
        markUnusable("GPU wedged");
        noteSwitchDropped();
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_RenderErrors++;
        flushSwLocked();
    };

#ifdef Q_OS_ANDROID
    if (rightFrame == nullptr && m_Ahb != nullptr) {
        m_Ahb->releaseRightSlot(g);
    }
#endif
    pl_frame mapped;
    std::memset(&mapped, 0, sizeof(mapped));
    const bool leftOk = mapFrame(frame, &mapped, m_Tex, true);
    bool rightOk = false;
    if (leftOk && rightFrame != nullptr) {
        rightOk = mapFrame(rightFrame, &rightMap.f, m_TexR, true, true);
    }
    const VrDualEye::DualMapOutcome mapRes = VrDualEye::dualMapOutcome(rightFrame != nullptr, leftOk, rightOk);
    if (mapRes.unmapLeft) {
        pl_unmap_avframe(g, &mapped);
    }
    if (mapRes.useRight) {
        rightMap.on = true;
        m_DualRight = &rightMap.f;
        m_DualSeen = true;
    }
    const bool mappedOk = mapRes.draw;
    if (!mappedOk) {
        // §REVIEW-1119：acquire 成功之後就必須 release。map 失敗時若已經取過影像，
        // 會把沒畫過的那張 release 出去，合成器改顯示殘留畫面，releaseNo 也和快照差 1。
        // map 不依賴 swapchain，失敗就不要碰它。
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
        if (!m_LoggedFormat) {
            const char* fmt = av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame->format));
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video frame map failed (format=%s)", fmt ? fmt : "?");
            m_LoggedFormat = true;
        }
        av_frame_free(&frame);
        noteSwitchDropped();
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_RenderErrors++;
        return false;
    }

    if (m_DualSwitch.onFrame(rightFrame != nullptr)) {
        // §VR-SYNTH-DUAL：一張影像與兩張影像之間換了（一卡一眼的第一張，或右眼不在的那一張）：縮圖的內容對不上，這一張不和上一張比
        // 主機給的向量也一樣：不可以拿換之前的那一筆續推（下面的 holdN）或核對
        m_HavePrevSmall = false;
        m_HavePrevMeta = false;
        m_RawValid = false;
        m_SrvPrevValid = false;
        m_SrvTexValid = false;
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
    }
    if (rightFrame != nullptr) {
        m_PassStats.twoEyes = true;
    }

    int insetW = 0, insetH = 0;
    // §VR-FOVEA-LAYERS：swapchain 的高度＝影像＋中央區那一條（outputSize 用同一個條件算的）。高度對不上（條件剛變、
    // swapchain 還是舊的）就這張不畫中央區
    // §VR-DUAL-EYE：一幀兩張影像時沒有變形曲線（協商時就排除了）；這裡再擋一次，那幾條路只會讀左眼那一張
    const bool wantInset = rightFrame == nullptr && insetSize(fw, frame->height, &insetW, &insetH) &&
                           m_Sw.height == frame->height + insetH && m_Sw.width >= 2 * insetW;
    // §VR-FOVEA-TILES：解碼出來的是分塊的畫面（上排全視野、下排注視點）。swapchain 用同樣的排法、同樣的尺寸
    // （outputSize 這時不放大）；尺寸對不上（swapchain 還是舊的）就這張當一般影像畫，下一張就對了
    int tileW = 0, tileH = 0, tileRW = 0, tileRH = 0;
    // 開著補幀時 swapchain 還是普通高度（真的與補出的各用一條，見 xrswapring.h）
    // §VR-DUAL-TILES：一卡一眼時每隻眼那段是 packed 的一欄（tileW x 2·tileH），兩眼各畫一半就拼回分塊的 packed
    const bool tiles = tilesFor(fw, frame->height, &tileW, &tileH, &tileRW, &tileRH) &&
                       m_Sw.width == fw && m_Sw.height == frame->height &&
                       (rightFrame == nullptr ||
                        VrDualEye::eyesFormTiles(frame->width, frame->height, rightFrame->width, rightFrame->height, tileW, tileH));
    // §VR-SYNTH-SHARED：補幀與真的同一尺寸（普通高度），分塊的兩列還是各佔上半一半高度
    float tileOrg[4] = {0.0f, 0.0f, 0.0f, 0.0f};  // 兩眼注視點那塊左上角的算圖像素（補幀要用）
    // swapchain 裡一張影像的顯示高度（分塊時投影只取上排全視野那一列；注視點那塊由 quad 圖層疊）
    const int frameH = tiles ? tileH : (wantInset ? m_Sw.height - insetH : m_Sw.height);
    m_PendInset = false;
    const bool fovea = m_FvA.load(std::memory_order_relaxed) < 0.999f && rightFrame == nullptr;  // 協商到雙眼時本來就沒有注視點
    pl_frame target;
    std::memset(&target, 0, sizeof(target));
    target.num_planes = 1;
    target.planes[0].components = 4;
    target.planes[0].component_mapping[0] = PL_CHANNEL_R;
    target.planes[0].component_mapping[1] = PL_CHANNEL_G;
    target.planes[0].component_mapping[2] = PL_CHANNEL_B;
    target.planes[0].component_mapping[3] = PL_CHANNEL_A;
    target.repr = pl_color_repr_rgb;
    target.color = pl_color_space_srgb;
    if (m_Mode != TargetMode::SrgbMutable) {
        target.color.transfer = PL_COLOR_TRC_LINEAR;
    }
    yuvPick(&mapped, &target, !tiles && !fovea && !wantInset);

    // §VR-LATCH-FLIGHT：在途標記的保險。該清的地方（發布之後、wedged）都明確清了；這個物件保證不管之後從哪一條路
    // 離開這個函式，標記都不會留著——留著的話 frame thread 會為一張不會來的影像每一格等到上限。
    // 要宣告在函式的作用域（不可以放進 finishGpu：lambda 一返回就清掉了）。這一場沒開 flightNotify 時什麼都不做
    struct FlightClear {
        explicit FlightClear(std::atomic<uint64_t>* s) : seq(s) {}
        ~FlightClear()
        {
            if (seq != nullptr) {
                seq->store(0);
            }
        }
        FlightClear(const FlightClear&) = delete;
        FlightClear& operator=(const FlightClear&) = delete;
        std::atomic<uint64_t>* seq;
    } flightClear(m_Config.flightNotify ? &m_FlightSeq : nullptr);

    // 發布（呼叫端持 m_SwMutex）：frame thread 的 current() 從這裡開始看得到這張影像
    auto publishLocked = [&](uint64_t releaseNo, uint64_t tPub, uint64_t gpuEndUs, uint64_t submitUs) {
        m_Published.releaseNo = releaseNo;
        m_Published.subImage.swapchain = m_Sw.swapchain;
        m_Published.subImage.imageRect.offset = {0, 0};
        m_Published.subImage.imageRect.extent = {m_Sw.width, frameH};
        m_Published.subImage.imageArrayIndex = 0;
        m_Published.aspect = static_cast<float>(m_Sw.width) / static_cast<float>(frameH);
        m_Published.hasSynth = false;
        m_Published.synthRect.offset = {0, 0};
        m_Published.synthRect.extent = {m_Sw.width, frameH};
        m_Published.synthMeta = {};
        m_Published.synthSwapchain = XR_NULL_HANDLE;
        m_Published.synthGeneration = 0;
        m_Published.synthReleaseNo = 0;
        m_Published.synthSlot = -1;
        m_Published.hasInset = m_PendInset;  // §VR-FOVEA-LAYERS
        for (int e = 0; e < 2; e++) {
            m_Published.insetRect[e] = m_PendInsetRect[e];
            for (int k = 0; k < 4; k++) {
                m_Published.insetOut[e][k] = m_PendInsetOut[e][k];
            }
        }
        m_Published.generation = m_Sw.generation;
        m_Published.lastDrawnUs = gpuEndUs;
        m_Published.seq++;
        m_Published.renderUs = static_cast<uint32_t>(std::min<uint64_t>(gpuEndUs - t0, 0xffffffffu));
        m_Published.hasMeta = hasMeta;
        m_Published.meta = meta;
        m_HavePublished = true;
        m_Published.publishedUs = tPub;
        m_Published.decodedUs = decodeNs / 1000ull;  // §VR-MTP-SPLIT
        m_Published.hostFrame = haveMvFrameIndex ? mvFrameIndex : 0u;  // §VR-LATCH-ONTIME
        m_Published.hostGapCum = m_HostCadence.cumulative();  // §VR-RATE-CAUSE-HOST
        m_Published.slot = m_CurSlot;  // §VR-BUFFER
        m_Published.at = m_TlAt;       // §VR-SYNTH-TIMELINE
        m_Published.step = 0;
        // §VR-LDIAG：每一張發布的影像記一筆（被跳過、沒顯示的也有），frame thread 用 drainPublished() 抄走
        m_PubRing[m_PubHead++ % kPubRing] = {m_Published.seq, pts90, t0, gpuEndUs, tPub, submitUs};
        if (m_CurSlot >= 0) {
            m_RingPub[m_CurSlot] = m_Published;  // §VR-BUFFER
        }
    };

    // §VR-SYNTH-SHARED：暫時把 m_Sw 換到另一條 RingSet（補幀那一條），離開時一定換回真的那一條。
    // m_Sw 只在 render thread 拿著時有效，m_StatsMutex 保護 takeStatsDeferred 讀到的尺寸。
    struct SlotSwap {
        XrVideo* v;
        int slot = -1;
        int savedCur = -1;
        void enter(int s)
        {
            std::lock_guard<std::mutex> lk(v->m_StatsMutex);
            savedCur = v->m_CurSlot;
            std::swap(v->m_Sw, v->m_RingSets[s]);
            v->m_CurSlot = s;
            slot = s;
        }
        void leave()
        {
            if (slot < 0) {
                return;
            }
            std::lock_guard<std::mutex> lk(v->m_StatsMutex);
            std::swap(v->m_Sw, v->m_RingSets[slot]);
            v->m_CurSlot = savedCur;
            slot = -1;
        }
        ~SlotSwap() { leave(); }
    };
    auto ensureSynthRing = [&](int slot, int w, int h) -> bool {
        if (slot < 0 || slot >= ringSize()) {
            return false;
        }
        // ensureSwapchain 自己會拿 m_PlSubmitMutex 包新材質；這裡放掉送出鎖再叫
        submitLock.unlock();
        const bool ok = ensureRingSlot(m_Session, slot, w, h);
        submitLock.lock();
        return ok;
    };

    // §VR-GAMEMV-HOLD：判定這一張重送幀是否沿用上一筆外部遊戲 MV 續推（方案 A：不畫第一張，只畫並發布一次續推影像）。
    // 再查一次環以接住 mapFrame 期間才到的重送標記；任一條件不成立就走現有流程並把 m_LastExtMvValid 清掉。
    extMvTryLookup();
    int holdN = 0;
    if (m_Config.synth && m_Config.gameMv && m_Config.gameMvHold && !tiles && m_CurIsRepeat &&
        m_LastExtMvValid && m_LastExtMvGain > 0.0f && m_LastExtMvGain < kExtMvHoldMaxGain &&
        m_ExtMvHoldCount < kExtMvHoldMax && !m_SynthFailed && !m_ExtMvFailed && hasMeta &&
        m_Flow != nullptr && m_FrameH == frame->height &&
        // 必須緊接在上一張處理過的串流幀之後：render thread 落後時 mailbox 只留最新一張，中間跳過的話 m_Flow 是更早的遊戲幀的位移、
        // 續推次數也對不上（傾印讀回很慢時幾乎每張都跳）
        m_HaveExtMvFrameIndex && m_ExtMvFrameIndex == m_LastExtMvChainIndex + 1u) {
        const float* qa = m_LastExtMvRot;
        const float* qb = meta.renderRot;
        const float cosHalf = std::fabs(qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3]);
        if (cosHalf > kExtMvHoldMinCosHalf) {
            holdN = ++m_ExtMvHoldCount;
            m_LastExtMvChainIndex = m_ExtMvFrameIndex;
        }
    }
    if (holdN == 0) {
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
    }
    if (holdN > 0) {
        // §VR-SYNTH-SHARED：續推幀真的那一張（k0 外插）與補出來的那一張分寫兩條普通高度 swapchain
        const int holdRealSlot = m_CurSlot;
        const int holdSynthSlot = xrswap::synthSlotFor(holdRealSlot, ringSize());
        pl_tex tex = nullptr;
        if (!acquire(&tex)) {
            m_LastExtMvValid = false;
            m_ExtMvHoldCount = 0;
            pl_unmap_avframe(g, &mapped);
            av_frame_free(&frame);
            noteSwitchDropped();
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_RenderErrors++;
            flushSwLocked();
            return false;
        }
        const int holdW = m_Sw.width, holdH = m_Sw.height;
        pl_tex tex2 = nullptr;
        SlotSwap synthSwap{this};
        if (holdSynthSlot >= 0 && ensureSynthRing(holdSynthSlot, holdW, holdH)) {
            synthSwap.enter(holdSynthSlot);
            if (!acquire(&tex2, true)) {
                synthSwap.leave();
                tex2 = nullptr;
            }
        }
        XrSwapchain synthSc = XR_NULL_HANDLE;
        uint64_t synthGen = 0;
        int synthW = 0;
        if (tex2 != nullptr) {
            synthSc = m_Sw.swapchain;
            synthGen = m_Sw.generation;
            synthW = m_Sw.width;
        }
        pl_frame t2 = target;
        t2.planes[0].texture = tex2 != nullptr ? tex2 : tex;
        bool synthOk = false;
        VIPLE_VR_FRAME_META synthMeta = {};
        const bool r2 = renderSynth(&mapped, &t2, tex2, fw, frame->height, hasMeta, meta, frame->pts,
                                    &synthOk, &synthMeta, holdN, tex);
        if (r2 && synthOk) {
            vrgamemv::Ring::instance().noteHold();
            if (!m_LoggedExtMvHold) {
                m_LoggedExtMvHold = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-GAMEMV] hold: active (gain=%.3f n=%d k0=%.1f k1=%.1f)",
                            m_LastExtMvGain, holdN, static_cast<float>(holdN), static_cast<float>(holdN) + 0.5f);
            }
        }
        m_TotalDrawn += r2 ? 1 : 0;
        shotCheckFlag();
        burstCheckFlag(m_Config.synth && !tiles);
        if (r2) {
            shotSaveIfPending(tex, frameH);  // 必須在 finishGpu／release 之前
            slotCapture(tex, tiles ? tileH : frameH, frame->pts, 0, meta);
            if (synthOk) {
                slotCapture(tex2, tiles ? tileH : frameH, frame->pts, 1, synthMeta);
            }
        }
        if (r2 && synthOk && m_BurstLeft > 0) {
            burstWrite(tex, true, frame->pts, false, false, true);  // 種類 5：重送幀續推（必須在 finishGpu／release 之前）
        }
        m_BurstAbReady = false;
        const uint64_t tCpuEnd = nowUs();
        uint64_t tSubmit = 0;
        const int fin2 = finishGpu(tex, tSubmit, m_Config.flightNotify && r2);
        if (fin2 < 0) {
            wedged("synthesized hold frame did not finish within 1 s");
            return false;
        }
        if (tex2 != nullptr) {
            uint64_t tSynthSubmit = 0;
            const int finSynth = finishGpu(tex2, tSynthSubmit, false);
            if (finSynth < 0) {
                wedged("synthesized hold frame (second half) did not finish within 1 s");
                return false;
            }
        }
        const bool held = fin2 > 0;
        const uint64_t tGpuEnd = nowUs();
        pl_unmap_avframe(g, &mapped);
        av_frame_free(&frame);
        uint64_t releaseNo2 = 0;
        if (tex2 != nullptr) {
            releaseNo2 = releaseImage(r2 && synthOk);  // 還是 synth slot
        }
        synthSwap.leave();
        const uint64_t releaseNo = releaseImage(false);
        if (tex2 != nullptr) {
            m_RingLastWriteSlot = holdSynthSlot;  // 下一張從補幀那條的下一條開始，不蓋剛 release 的合成幀
        }
        const uint64_t tPub = nowUs();
        m_NoSynthWhy.store(static_cast<uint8_t>(r2 && synthOk ? xrsynth::NoSynth::None : xrsynth::NoSynth::Other),
                           std::memory_order_relaxed);
        if (fin2 >= 0) {
            std::lock_guard<std::mutex> lk(m_SwMutex);
            if (r2) {
                publishLocked(releaseNo, tPub, tGpuEnd, tSubmit);
                m_Published.synthMeta = synthMeta;
                m_Published.hasSynth = tex2 != nullptr && synthOk;
                if (tex2 != nullptr && synthOk) {
                    m_Published.synthSwapchain = synthSc;
                    m_Published.synthGeneration = synthGen;
                    m_Published.synthReleaseNo = releaseNo2;
                    m_Published.synthSlot = holdSynthSlot;
                    m_Published.synthRect = {{0, 0}, {synthW, frameH}};
                    if (m_Published.slot >= 0) {
                        m_RingPub[m_Published.slot] = m_Published;
                    }
                    Current disp = m_Published;
                    disp.subImage.swapchain = synthSc;
                    disp.subImage.imageRect = m_Published.synthRect;
                    disp.meta = synthMeta;
                    disp.releaseNo = releaseNo2;
                    disp.generation = synthGen;
                    disp.slot = holdSynthSlot;
                    disp.synthShown = true;
                    disp.hasSynth = false;
                    disp.at = m_TlAt + 1;  // §VR-SYNTH-TIMELINE
                    disp.step = 1;
                    if (holdSynthSlot >= 0) {
                        m_RingPub[holdSynthSlot] = disp;
                    }
                }
            }
            else if (m_HavePublished) {
                // §VR-SYNTH-RING：輪流時最新發布的那張可能在另一條——那一條沒有 release，不可以把這一條的序號寫給它
                //（否則 frame thread 每一格都判成錯配，直到下一張發布）
                if (m_CurSlot < 0 || m_Published.slot == m_CurSlot) {
                    m_Published.releaseNo = releaseNo;
                    m_Published.hasSynth = false;
                }
                if (m_CurSlot >= 0) {
                    m_RingPub[m_CurSlot].releaseNo = releaseNo;
                    m_RingPub[m_CurSlot].hasSynth = false;
                }
            }
        }
        if (m_Config.flightNotify) {
            m_FlightSeq.store(0);
        }
        if ((m_Config.notifyPublish || m_Config.flightNotify) && r2 && fin2 >= 0) {
            m_PubCv.notify_all();
        }
        const uint64_t grid = m_Grid.load(std::memory_order_relaxed);
        const uint32_t gridPeriodUs = static_cast<uint32_t>(grid >> 32);
        const uint64_t gridUs = grid & 0xffffffffull;
        const bool phaseOk = gridPeriodUs != 0 && r2 && held;
        const uint32_t subPhase = phaseOk ? xrphase::phaseUs(tSubmit, gridUs, gridPeriodUs) : 0u;
        const uint32_t donePhase = phaseOk ? xrphase::phaseUs(tGpuEnd, gridUs, gridPeriodUs) : 0u;
#ifdef Q_OS_ANDROID
        const bool classify = false;
#else
        const bool classify = phaseOk && xrphase::is120Hz(gridPeriodUs);
#endif
        const xrphase::Handoff handoff = classify ? xrphase::handoffClass(xrphase::ldiagToVblankUs(subPhase, gridPeriodUs))
                                                  : xrphase::Handoff::Clear;
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            if (r2 && fin2 >= 0) {
                m_Drawn++;
                m_SynthDrawn += synthOk ? 1 : 0;
                m_CpuUs.push_back(static_cast<uint32_t>(std::min<uint64_t>(tCpuEnd - t0, 0xffffffffu)));
                m_GpuUs.push_back(static_cast<uint32_t>(std::min<uint64_t>(tGpuEnd - tCpuEnd, 0xffffffffu)));
                m_Diag.mboxUs.push_back(mboxUs);
                if (phaseOk) {
                    m_Diag.subPhaseUs.push_back(subPhase);
                    m_Diag.donePhaseUs.push_back(donePhase);
                    m_Diag.phasePeriodUs = gridPeriodUs;
                }
                if (classify) {
                    m_Diag.handoffN++;
                    m_Diag.handoffPreempt += handoff == xrphase::Handoff::Preempt ? 1u : 0u;
                    m_Diag.handoffQueued += handoff == xrphase::Handoff::Queued ? 1u : 0u;
                }
                m_SwitchStats.notePublished();
            }
            else {
                m_RenderErrors++;
                m_SwitchStats.noteDropped();
            }
            flushSwLocked();
        }
        return r2 && held;
    }

    pl_tex tex = nullptr;
    if (!acquire(&tex)) {
        pl_unmap_avframe(g, &mapped);
        av_frame_free(&frame);
        noteSwitchDropped();
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_RenderErrors++;
        // §REVIEW-1119：不是 XR_SUCCESS 才會從 acquire 回來。漏掉 flush 的話 swNotOk 永遠是 0，逾時的等待也不進統計。
        flushSwLocked();
        return false;
    }
    bool rendered = false;
    if (mappedOk) {
        target.planes[0].texture = tex;
        // 第一張：只畫真的那一張（§VR-SYNTH-SHARED 之後 swapchain 是普通高度，和沒開合成時一樣的工作量；
        // 補出的那一張之後寫另一條 swapchain）。真的那一張不會被合成的運算拖慢。
        pl_frame t1 = target;
        if (m_Config.synth || wantInset) {
            t1.crop.x0 = 0.0f;
            t1.crop.y0 = 0.0f;
            t1.crop.x1 = static_cast<float>(m_Sw.width);
            t1.crop.y1 = static_cast<float>(frameH);
        }
        if (tiles) {
            // §VR-DUAL-TILES-YUV：直接讀 YUV（羽化＋銳化）。一卡一眼時 renderTiles 每隻眼畫一趟，其餘和單顯卡相同
            const VrDualEye::TileDraw how = VrDualEye::tileDraw(rightFrame != nullptr, m_TilesFailed);
            if (how == VrDualEye::TileDraw::Direct || how == VrDualEye::TileDraw::DirectPerEye) {
                const char* why = nullptr;
                rendered = renderTiles(&mapped, &target, tex, tileW, tileH, &why);
                if (!rendered) {
                    m_TilesFailed = true;
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-FOVEA] tiles: direct pass not used (%s) - plain conversion for this session, the gaze tile keeps a hard edge",
                                why ? why : "?");
                }
            }
            if (!rendered) {
                // 一般轉換，排法不變：一張影像＝整張 1:1，兩張影像＝兩眼各畫一半（一隻眼失敗也是兩隻都重畫，兩眼的處理才會一樣）。
                // 開著補幀時只畫上半
                pl_frame tp = target;
                if (m_Config.synth || rightFrame != nullptr) {
                    tp.crop.x0 = 0.0f;
                    tp.crop.y0 = 0.0f;
                    tp.crop.x1 = static_cast<float>(m_Sw.width);
                    tp.crop.y1 = static_cast<float>(2 * tileH);
                }
                rendered = drawVideo(&mapped, &tp);  // 沒有右眼時就是 pl_render_image
            }
            if (rightFrame != nullptr && !m_LoggedDualTiles) {
                m_LoggedDualTiles = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-DUAL] foveation tiles: each eye %dx%d (full view on top, gaze tile below), drawn side by side into %dx%d; render %dx%d (%s)",
                            frame->width, frame->height, m_Sw.width, 2 * tileH, tileRW, tileRH,
                            m_TilesFailed ? "plain conversion" : "direct YUV pass, one per eye");
            }
            if (rendered && hasMeta && meta.foveated) {
                // 0x82 的四欄在分塊時是注視點那塊左上角的算圖像素座標（common-c 轉成 ／65535 的 float，乘回去就是原值）
                m_PendInset = true;
                for (int e = 0; e < 2; e++) {
                    const long px = std::clamp(std::lround(meta.foveaCentre[e][0] * 65535.0f), 0L, static_cast<long>(tileRW - tileW));
                    const long py = std::clamp(std::lround(meta.foveaCentre[e][1] * 65535.0f), 0L, static_cast<long>(tileRH - tileH));
                    m_PendInsetRect[e].offset = {e * tileW, tileH};
                    m_PendInsetRect[e].extent = {tileW, tileH};
                    m_PendInsetOut[e][0] = static_cast<float>(px) / static_cast<float>(tileRW);
                    m_PendInsetOut[e][1] = static_cast<float>(py) / static_cast<float>(tileRH);
                    m_PendInsetOut[e][2] = static_cast<float>(px + tileW) / static_cast<float>(tileRW);
                    m_PendInsetOut[e][3] = static_cast<float>(py + tileH) / static_cast<float>(tileRH);
                    tileOrg[e * 2] = static_cast<float>(px);
                    tileOrg[e * 2 + 1] = static_cast<float>(py);
                }
            }
        }
        else if (fovea && !m_UnwarpFailed) {
            rendered = renderUnwarp(&mapped, &t1, tex, frame->width, frame->height, hasMeta, meta);
            if (rendered && wantInset && !m_UnwarpYuvFailed) {
                float fv[4];
                float cyR;
                float u0;
                loadFoveation(fv, &cyR, &u0);
                if (hasMeta && meta.foveated) {
                    fv[1] = meta.foveaCentre[0][0];
                    fv[2] = meta.foveaCentre[1][0];
                    fv[3] = meta.foveaCentre[0][1];
                    cyR = meta.foveaCentre[1][1];
                }
                // §REVIEW-1119：圖層位置下面才夾到 [0.05, 0.95]，取樣卻用未夾的中心。
                // 注視點貼邊時中央區的內容和 quad 的位置會錯開。和周邊還原用同一組界限。
                fv[1] = std::clamp(fv[1], 0.05f, 0.95f);
                fv[2] = std::clamp(fv[2], 0.05f, 0.95f);
                fv[3] = std::clamp(fv[3], 0.05f, 0.95f);
                cyR = std::clamp(cyR, 0.05f, 0.95f);
                if (renderInsets(&mapped, tex, frameH, insetW, insetH, fv, cyR, u0)) {
                    m_PendInset = true;
                    // 中央區在每眼影像裡的範圍：[c−a·u0·c, c+a·u0·(1−c)]（x、y 各自；c＝這張的注視中心）
                    const float au = fv[0] * u0;
                    for (int e = 0; e < 2; e++) {
                        m_PendInsetRect[e].offset = {e * insetW, frameH};
                        m_PendInsetRect[e].extent = {insetW, insetH};
                        const float cx = std::clamp(e == 0 ? fv[1] : fv[2], 0.05f, 0.95f);
                        const float cy = std::clamp(e == 0 ? fv[3] : cyR, 0.05f, 0.95f);
                        m_PendInsetOut[e][0] = cx * (1.0f - au);
                        m_PendInsetOut[e][1] = cy * (1.0f - au);
                        m_PendInsetOut[e][2] = cx + au * (1.0f - cx);
                        m_PendInsetOut[e][3] = cy + au * (1.0f - cy);
                    }
                }
                else {
                    // 這一張的上方已經是解碼原尺寸的周邊（不會自己變清楚）：照樣發布，下一張起 outputSize 改回單一大圖
                    m_InsetFailed = true;
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VR-FOVEA] centre layer pass failed - back to one full-size image for this session");
                }
            }
        }
        else {
            // §VR-YUV-DIRECT：直接讀 YUV 一趟畫完；失敗就同一張用原本的路整張重畫
            // §FLAT-SYNTH：重複的影像接在補過的後面、或內容比節拍早時，真的這一格也要往前推，不然畫面會退回去或忽快忽慢
            if ((m_FlatBase > 0 || m_FlatLead > 0.02f) && m_Config.flatSynth && m_Config.synth) {
                bool okHeld = false;
                VIPLE_VR_FRAME_META metaHeld = {};
                m_SynthStep = 0;
                rendered = renderFlatSynth(&mapped, &t1, tex, fw, frame->height, &okHeld, &metaHeld) && okHeld;
            }
            rendered = rendered || (m_YuvUse && yuvReal(&mapped, &target, tex));
            if (!rendered) {
                rendered = drawVideo(&mapped, &t1);
            }
        }
        if (!rendered) {
            static ThrottledFailLog s_RenderFail;  // §REVIEW-1127 qt_xr #12：原本每幀一行
            if (throttledFailShouldLog(s_RenderFail)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] pl_render_image failed (total %llu)",
                             (unsigned long long)s_RenderFail.total);
            }
        }
    }

    m_TotalDrawn += rendered ? 1 : 0;
    // §VR-SYNTH：開著合成時等到第 2400 張之後、而且那一張真的有合成影像才存（存第二張：上半真的、下半合成）。
    // 2026-10-10：開著合成時一共存 kSynthDumpPairs 組、每 480 張一組（半速 60 Hz 是每 8 秒）——只看一組抓不到偶發的錯；
    // 第 2 組起檔名在副檔名之前加 -2、-3…。沒開合成時照舊只存一張。
    const int dumpGoal = m_Config.synth ? kSynthDumpPairs : 1;
    const uint64_t dumpAt = m_Config.synth ? 2400u + 480u * static_cast<uint64_t>(m_DumpsDone)
                                           : static_cast<uint64_t>(std::max(1, m_Config.dumpAfterFrames));
    const bool wantDump = rendered && m_DumpsDone < dumpGoal && !m_Config.dumpPath.isEmpty() && m_TotalDrawn >= dumpAt;
    // 這一組的檔名：第 1 組用原本的路徑，之後在副檔名之前插 -<第幾組>；suffix 再接在後面（第一次發布的那一張是 -first）
    auto dumpPathFor = [&](const char* suffix) {
        QString p = m_Config.dumpPath;
        QString ins = m_DumpsDone > 0 ? QStringLiteral("-%1").arg(m_DumpsDone + 1) : QString();
        ins += QLatin1String(suffix);
        const int dot = p.lastIndexOf(QLatin1Char('.'));
        // §REVIEW-1119：Windows 路徑用反斜線。目錄名裡的點（例如 C:\out.v1\frame）不能當成副檔名，否則後綴會插進資料夾名稱。
        const int sep = std::max(p.lastIndexOf(QLatin1Char('/')), p.lastIndexOf(QLatin1Char('\\')));
        if (dot > sep) {
            p.insert(dot, ins);
        }
        else {
            p += ins;
        }
        return p;
    };
    // §VR-GAME-MV（dev）：連續傾印的開始訊號（約每秒看一次檔案）
    shotCheckFlag();
    burstCheckFlag(m_Config.synth && !tiles);
    if (rendered) {
        shotSaveIfPending(tex, frameH);  // 必須在 hold 之前（同下面的 dumpTexture）
        slotCapture(tex, tiles ? tileH : frameH, frame->pts, 0, meta);
    }
    if (rendered && !m_Config.synth && m_BurstLeft > 0) {
        burstWrite(tex, false, frame->pts, true);  // 不補幀：同一張顯示兩次（必須在 hold 之前）
    }
    if (wantDump && !m_Config.synth) {
        dumpTexture(tex, dumpPathFor(""));  // 必須在 hold 之前（download 需要 libplacebo 仍持有影像）
        m_DumpsDone++;
    }
    // §VR-SYNTH 的檢查（dev）：開著合成時，第一次發布的這一張（只有真的）也讀回來，等下面確定這一幀有合成影像
    // 再和第二張一起存——兩張的上半應該一樣。2026-10-10：注視點還原＋合成一起開時這一張畫錯過（renderUnwarp），
    // 只存第二張看不出來。讀回會卡住這一幀幾十毫秒，只在帶了 --xr-dump-frame 的那一張做。
    // 2026-11-27：開著遊戲 MV 時只存「用遊戲 MV 合成」的那一張，原本每一張都先讀回（約 55 ms）再看要不要存。等待期間
    // 串流掉到每秒十幾張，帶 MV 的張數間隔超過 kExtMvGapMs、穩定期一直歸零，永遠等不到要存的那一張（死結）。
    // 改成這一張已經查到 MV、而且過了穩定期才讀回（MV 晚到的那幾張略過，下一張再試）。
    const bool dumpCandidate = wantDump && m_Config.synth &&
                               (!m_Config.gameMv || m_SynthFailed || (m_CurExtMv && m_ExtMvRun >= kExtMvWarmup));
    QImage firstDump;
    const int firstDumpW = tex->params.w, firstDumpH = tex->params.h;
    if (dumpCandidate) {
        firstDump = readbackTexture(tex);
    }

    const uint64_t tCpuEnd = nowUs();
    uint64_t tSubmit = 0;  // §VR-XRLOOP：送出的時刻（hold 返回）
    const int fin = finishGpu(tex, tSubmit, m_Config.flightNotify && rendered);
    if (fin < 0) {
        wedged("video render did not finish within 1 s");
        return false;
    }
    const bool held = fin > 0;  // 1＝hold 成功，有送出時刻。0＝hold 失敗但 pl_gpu_finish 已等完，影像仍是畫好的
    const uint64_t tGpuEnd = nowUs();
    // 第二張要再用一次解碼幀（mapped）：做合成時先不放掉
    // 分塊但直接讀 YUV 的那一趟用不了時不做合成（合成的那一半也要靠它）；分塊卻沒帶位置的幀也不做
    // §VR-SYNTH-DUAL（2026-12-20）：一卡一眼也補——renderSynth 只經過 drawVideo 讀影像，那裡兩隻眼各畫一半，之後的縮圖、位移場、
    // 合成吃的都是左右並排的一張，和單顯卡一樣。分塊的排法（renderTilesSynth）每隻眼各畫一趟、位移場共用一張。
    // 能不能補、為什麼不能集中在 xrsynth::synthBlock()；整場的原因發布給 frame thread（它決定補幀的配置開不開）
    xrsynth::SynthBlockIn blockIn;
    // 看這一張有沒有右眼，不看整場的旗標：之後若改成一張影像送兩眼，就照單張的路補，不會整場都算成「右眼不在」。
    // 偶爾一張沒有掛上右眼的也走這裡，但上面的 m_DualSwitch 已經清掉上一張，那一張沒有東西可比、不會補
    blockIn.dual = rightFrame != nullptr;
    blockIn.tiles = tiles;
    if (rightFrame != nullptr && !tiles) {
        // swapchain 還是舊的尺寸時 tiles 是 false，但這一場是分塊：一樣算分塊（直接讀的那一趟失敗過就還是不能補，不要先開再關）。
        // 這一張本身當一般影像畫了，排法不對，下面不補
        int bw = 0, bh = 0, brw = 0, brh = 0;
        blockIn.tiles = tilesFor(fw, frame->height, &bw, &bh, &brw, &brh) &&
                        VrDualEye::eyesFormTiles(frame->width, frame->height, rightFrame->width, rightFrame->height, bw, bh);
    }
    blockIn.unavailable = m_SynthUnavailable.load(std::memory_order_relaxed);
    blockIn.synthFailed = m_SynthFailed.load(std::memory_order_relaxed);
    blockIn.directFailed = m_TilesFailed;
    blockIn.hostVectorsMissing = m_HostVectorsMissing.load(std::memory_order_relaxed);
    blockIn.loadOff = m_SynthLoadOff.load(std::memory_order_relaxed);
    blockIn.rightPresent = true;  // 只有這一張的原因不發布
    m_SynthBlock.store(static_cast<uint8_t>(xrsynth::synthBlock(blockIn)), std::memory_order_relaxed);
    blockIn.rightPresent = m_DualRight != nullptr;
    const xrsynth::SynthBlock block = xrsynth::synthBlock(blockIn);
    if (m_Config.synth && block == xrsynth::SynthBlock::RightMissing) {
        m_SynthRightMissing.fetch_add(1, std::memory_order_relaxed);
    }
    const bool doSynth = m_Config.synth && mappedOk && rendered && held &&
                         xrsynth::synthThisPicture(block, blockIn.tiles, tiles, m_PendInset) &&
                         (!m_Config.flatSynth || m_FlatDraw);
    if (doSynth && rightFrame != nullptr && !m_LoggedDualSynth) {
        m_LoggedDualSynth = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SYNTH] dual: one pass per eye, shared motion field (tiles=%d, %dx%d per eye)",
                    tiles ? 1 : 0, frame->width, frame->height);
    }
    if (!doSynth) {
        if (mappedOk) {
            pl_unmap_avframe(g, &mapped);
        }
        // hasMeta／meta 已在函式開頭查好，跟著這張影像一起發布
        av_frame_free(&frame);
    }
    // §VR-MODES：這一張發布之後、補出來的那一半做好之前，frame thread 輪到第二格就是「還沒做完」；這一張不能補就是「其他」
    const uint32_t srvNoRefBefore = m_SrvNoRef.load(std::memory_order_relaxed);
    // §FLAT-SYNTH：不補的那一張走既有 !doSynth 路徑；原因用既有之分項（沒有向量／其他）
    uint8_t noSynthWhy = static_cast<uint8_t>(doSynth ? xrsynth::NoSynth::Pending : xrsynth::NoSynth::Other);
    if (m_Config.flatSynth && !doSynth && m_FlatInterpolate && !m_FlatDraw) {
        noSynthWhy = static_cast<uint8_t>(xrsynth::NoSynth::Vectors);
    }
    m_NoSynthWhy.store(noSynthWhy, std::memory_order_relaxed);

    if (m_Config.atomicPublish) {
        // §VR-LATCH-RELATCH：release 與發布放進同一段 queue 鎖。原本 release 之後、發布之前有一小段空窗——frame thread
        // 在 xrEndFrame 的 queue 鎖內看到 releaseNo 變了，快照卻可能還是舊的；放在一起就保證 peek() 拿到的是新的那一張。
        // 唯一的巢狀鎖：queueMutex → m_SwMutex（見 xrvideo.h 檔頭的執行緒模型）。
        XrSwapchainImageReleaseInfo ri = xrS<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
        std::lock_guard<std::mutex> q(m_Ctx->queueMutex());
        const uint64_t tr0 = nowUs();  // §VR-XRLOOP：release 這個呼叫本身花多久（「之後」的時刻就用下面的 tPub）
        xrReleaseSwapchainImage(m_Sw.swapchain, &ri);
        const uint64_t releaseNo = m_ReleaseNo.fetch_add(1, std::memory_order_relaxed) + 1;
        reuseReleased(false, releaseNo);  // §VR-SWAP-REUSE（補幀的配置不走這一段）
        if (m_CurSlot >= 0) {
            m_RingRel[m_CurSlot].store(releaseNo, std::memory_order_relaxed);  // §VR-BUFFER
        }
        const uint64_t tPub = nowUs();
        // §REVIEW-1119：hold 失敗（fin==0）時 GPU 工作已經做完。不發布的話合成器顯示這張新影像，current() 卻留著上一張的姿態。
        if (rendered && fin >= 0) {
            std::lock_guard<std::mutex> lk(m_SwMutex);
            publishLocked(releaseNo, tPub, tGpuEnd, tSubmit);
        }
        swm.relMaxUs = std::max(swm.relMaxUs, sat32(tPub - tr0));
    }
    else {
        const uint64_t releaseNo = releaseImage();
        const uint64_t tPub = nowUs();
        // §REVIEW-1119：同上，fin==0 也要發布，releaseNo 才跟得上這次 release。
        if (rendered && fin >= 0) {
            std::lock_guard<std::mutex> lk(m_SwMutex);
            publishLocked(releaseNo, tPub, tGpuEnd, tSubmit);
        }
    }
    if (m_Config.flightNotify) {
        // §VR-LATCH-FLIGHT：發布了（seq 已經加一），或這一張沒有發布：不再是「在途」。排在發布之後才清——frame thread
        // 若剛好在這兩步之間讀，看到的是 flightSeq == latestSeq，判成沒有在途、不等，接著本來就挑得到新的那一張
        m_FlightSeq.store(0);
    }
    if ((m_Config.notifyPublish || m_Config.flightNotify) && rendered && fin >= 0) {
        // §VR-LATCH-WAIT／§VR-LATCH-FLIGHT：frame thread 可能正在等這一格的影像（waitNewerThan）。鎖都放掉了才叫醒。
        // 以「有發布」為準（上面的 release 是無條件的，沒畫成功的那一張 seq 不會變）。
        // §VR-SYNTH 的第二次發布（下面）沿用同一個 seq，不叫
        m_PubCv.notify_all();
    }
    if (m_Config.flightNotify && rendered && held) {
        // §VR-LATCH-FLIGHT：這一張的 GPU 時間（送出 → 做完）餵給典型值的估計。排在叫醒之後，不拖慢等著的 frame thread；
        // hold 失敗的那一張沒有送出的時刻，不餵（held 為假）。補幀那一批不算
        if (m_GpuTyp.push(sat32(tGpuEnd > tSubmit ? tGpuEnd - tSubmit : 0))) {
            m_GpuTypUs.store(m_GpuTyp.typUs(), std::memory_order_relaxed);
        }
    }
    // §VR-XRLOOP（量測，這一張已經發布了才算）：送出與 GPU 做完的時刻換成相位。顯示格點由 frame thread 每格更新；
    // 沒有格點（非 PCVR、frame thread 還沒跑到，或這一格的預測顯示時刻換算不出來）就不記。兩批 GPU 工作落在哪個
    // 相位、有沒有壓到合成器，以前只有頭盔的 gpu-trace 看得到
    const uint64_t grid = m_Grid.load(std::memory_order_relaxed);  // （週期 << 32）｜（格點對週期的餘數），見 setDisplayGrid
    const uint32_t gridPeriodUs = static_cast<uint32_t>(grid >> 32);
    const uint64_t gridUs = grid & 0xffffffffull;
    const bool phaseOk = gridPeriodUs != 0 && rendered && held;
    const uint32_t subPhase = phaseOk ? xrphase::phaseUs(tSubmit, gridUs, gridPeriodUs) : 0u;
    const uint32_t donePhase = phaseOk ? xrphase::phaseUs(tGpuEnd, gridUs, gridPeriodUs) : 0u;
    // 送出的相位會不會撞上合成器自己那一筆：相位窗只量過 120 Hz，別的更新率不分類
#ifdef Q_OS_ANDROID
    const bool classify = false;
#else
    const bool classify = phaseOk && xrphase::is120Hz(gridPeriodUs);
#endif
    const xrphase::Handoff handoff = classify ? xrphase::handoffClass(xrphase::ldiagToVblankUs(subPhase, gridPeriodUs))
                                              : xrphase::Handoff::Clear;
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        if (rendered && fin >= 0) {
            m_Drawn++;
            m_CpuUs.push_back(static_cast<uint32_t>(std::min<uint64_t>(tCpuEnd - t0, 0xffffffffu)));
            m_GpuUs.push_back(static_cast<uint32_t>(std::min<uint64_t>(tGpuEnd - tCpuEnd, 0xffffffffu)));
            m_Diag.mboxUs.push_back(mboxUs);
            if (phaseOk) {
                m_Diag.subPhaseUs.push_back(subPhase);
                m_Diag.donePhaseUs.push_back(donePhase);
                m_Diag.phasePeriodUs = gridPeriodUs;  // 印的時候要知道這些相位是對哪個週期取的（環狀的中位數）
            }
            if (classify) {
                m_Diag.handoffN++;
                m_Diag.handoffPreempt += handoff == xrphase::Handoff::Preempt ? 1u : 0u;
                m_Diag.handoffQueued += handoff == xrphase::Handoff::Queued ? 1u : 0u;
            }
            m_SwitchStats.notePublished();
        }
        else {
            m_RenderErrors++;
            m_SwitchStats.noteDropped();
        }
        flushSwLocked();
    }
    const bool yuvAb = m_YuvAbStartUs != 0 && !m_YuvFailed;
    if (yuvAb && rendered && held) {
        m_YuvAbRealUs.push_back(sat32(tGpuEnd - tCpuEnd));
    }
    if (!doSynth) {
        return rendered && held;
    }
    // §VR-SYNTH-BUSY（2026-12-05）：下一張影像已經在信箱裡等＝這一張補出來的那一半不會被顯示（下一格輪到的是那一張
    // 真的），卻要讓這條執行緒再忙 3～7 ms，期間再到的影像會把等著的那張蓋掉（12-05 外地半速場次：不補幀時
    // overwritten＝0，補幀後每 10 秒 36～89 張；被蓋掉一張＝畫面停一格再跳兩格，下一張又因為「不連續」不補）。
    // 這一張就只留真的那一半；下一張和上一次估過的那一張差兩個週期，照 §VR-SYNTH-GAP 補。
    // §VR-SYNTH-SHARED：補出的那一張寫下一條 swapchain（普通高度，真的已經發布在上面）；這一格是那一條。
    const int synthSlot = xrswap::synthSlotFor(m_CurSlot, ringSize());
    // §VR-SYNTH-TIMELINE：第一張要補的往前推幾格——平常一格；這一張來晚了就直接補趕得上的那一格
    const bool timeline = timelineOn();
    // 比「剛好來得及」再提早多少開始：等待本身會睡過頭（Windows 約 1～2 ms）
#ifdef Q_OS_WIN32
    constexpr uint32_t kTlMarginUs = 2500;
#else
    constexpr uint32_t kTlMarginUs = 1000;
#endif
    // 補一格要多久：變慢馬上跟上、變快慢慢放（抓偏高的值，晚一點點就整格白畫）
    const auto noteSynthUs = [this](uint32_t us) {
        const uint32_t v = std::clamp<uint32_t>(us, 500u, 8000u);
        m_SynthTypUs = v > m_SynthTypUs ? m_SynthTypUs + (v - m_SynthTypUs + 1u) / 2u : m_SynthTypUs - (m_SynthTypUs - v) / 32u;
    };
    const auto firstStep = [&]() {
        const xrtl::Latch l = timelineLatch();
        const uint64_t now = nowUs();
        return timeline && l.fresh(now) ? xrtl::nextStep(m_TlAt, 0, l.wantAfter(now + m_SynthTypUs)) : 1;
    };
    if (timeline && !dumpCandidate) {
        // §VR-MV-WAIT：主機的向量在影像封包之後才送，外地線路上常常晚幾毫秒到。等到這一格非開始畫不可為止
        const xrtl::Latch l = timelineLatch();
        const uint64_t now = nowUs();
        const uint64_t due = l.fresh(now) ? l.whenUs(m_TlAt + firstStep()) : 0;
        const uint64_t need = static_cast<uint64_t>(m_SynthTypUs) + kTlMarginUs;
        submitLock.unlock();
        waitServerMv(std::min<uint64_t>(due > now + need ? due - need : now + 1000, now + 12000));
        submitLock.lock();
    }
    const int testStep = xrdev::testSynthStep.load(std::memory_order_relaxed);
    const int synthStep = testStep > 0 ? testStep : firstStep();
    bool newerPending = false;
    {
        std::lock_guard<std::mutex> lk(m_MailboxMutex);
        jitterPromoteLocked();
        newerPending = m_Pending != nullptr;
    }
    if (m_Config.flatSynth && timeline && synthStep == 1) {
        // §FLAT-SYNTH：緊接的那一格還趕得上就補。上面的規則是替 VR 補一張 3～7 ms 訂的，平面約 1.5 ms，下一張等得起；
        // 外地線路常常兩張一起到，每次都不補就是停一格
        newerPending = false;
    }
    // §VR-SWAP-REUSE：目標 swapchain 的下一張影像剛剛才可能被送出去時，這一張不補，那一格重複顯示真的
    xrsynth::SwapReuse* const targetReuse =
        (synthSlot >= 0 && synthSlot < kRing) ? &m_RingSets[synthSlot].reuse : nullptr;
    int nextIdx = -1;
    uint32_t waitTarget = 0;
    const uint64_t reuseNow = nowUs();
    if (targetReuse != nullptr && !targetReuse->img.empty()) {
        nextIdx = targetReuse->predictNext();
        if (nextIdx >= 0) {
            waitTarget = targetReuse->waitUs(nextIdx, reuseNow, reusePeriodUs(), true);
        }
    }
    const bool synthRightMissing = rightFrame != nullptr && m_DualRight == nullptr;
    const xrswap::SynthDecision synthDec =
        xrswap::synthDecision(newerPending && !dumpCandidate, false, waitTarget > 0, synthRightMissing);
    if (synthDec == xrswap::SynthDecision::SkipBusy) {
        pl_unmap_avframe(g, &mapped);
        av_frame_free(&frame);
        m_SynthBusySkip.fetch_add(1, std::memory_order_relaxed);
        m_NoSynthWhy.store(static_cast<uint8_t>(xrsynth::NoSynth::Skipped), std::memory_order_relaxed);
        return true;
    }
    if (synthDec == xrswap::SynthDecision::SkipReuse) {
        reuseNoteGap(targetReuse->goneUs(nextIdx, reuseNow, reusePeriodUs(), true), reusePeriodUs());
        pl_unmap_avframe(g, &mapped);
        av_frame_free(&frame);
        m_ReuseSkip.fetch_add(1, std::memory_order_relaxed);
        // 和 §VR-SYNTH-BUSY 分開記：這一格不算進模式表的判斷（xrsynth::bareJudged）
        m_NoSynthWhy.store(static_cast<uint8_t>(xrsynth::NoSynth::Reuse), std::memory_order_relaxed);
        return true;
    }
    if (synthDec == xrswap::SynthDecision::SkipRightMissing) {
        // §VR-SYNTH-DUAL：右眼的 mapping 中途不在了（目前只有 GPU 卡死會，那條路已經先返回）。整張不補——只補左眼，
        // 兩隻眼睛看到的就不是同一個時刻
        pl_unmap_avframe(g, &mapped);
        av_frame_free(&frame);
        m_SynthRightMissing.fetch_add(1, std::memory_order_relaxed);
        m_NoSynthWhy.store(static_cast<uint8_t>(xrsynth::NoSynth::Other), std::memory_order_relaxed);
        return true;
    }

    // 第二張（§VR-SYNTH-SHARED）：補出來的那一張寫下一條 RingSet（普通高度）。做完以同一個 seq 更新
    // m_Published 的 synth 欄位——frame thread 第一次顯示這一張用真的那一條，第二次用補出的那一條；
    // 來不及（下一張已在等、目標太早、右眼不在、acquire/ensure 失敗）就重複顯示真的，不會送出沒寫完的影像。
    pl_tex tex2 = nullptr;
    bool synthOk = false;
    VIPLE_VR_FRAME_META synthMeta = {};
    SlotSwap synthSwap{this};
    const int synthW0 = m_Sw.width, synthH0 = m_Sw.height;
    bool synthReady = synthSlot >= 0 && synthSlot < ringSize() && ensureSynthRing(synthSlot, synthW0, synthH0);
    if (synthReady) {
        synthSwap.enter(synthSlot);
        if (!acquire(&tex2, true)) {
            synthSwap.leave();
            tex2 = nullptr;
            synthReady = false;
        }
    }
    if (!synthReady) {
        if (mappedOk) {
            pl_unmap_avframe(g, &mapped);
        }
        av_frame_free(&frame);
        m_NoSynthWhy.store(static_cast<uint8_t>(xrsynth::NoSynth::Other), std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        // §REVIEW-1119：第二次 acquire 逾時也走這條提早返回，等待時間同樣要寫進統計。
        flushSwLocked();
        return true;
    }
    const int synthSlotNow = m_CurSlot;
    const XrSwapchain synthSc = m_Sw.swapchain;
    const uint64_t synthGen = m_Sw.generation;
    const int synthW = m_Sw.width;
    const uint64_t tSynthStart = nowUs();  // 補一格的時間從這裡算（前面可能在等向量）
    pl_frame t2 = target;
    t2.planes[0].texture = tex2;
    m_SynthStep = synthStep;
    bool r2 = false;
    if (m_Config.flatSynth) {
        r2 = renderFlatSynth(&mapped, &t2, tex2, fw, frame->height, &synthOk, &synthMeta);
    }
    else {
        r2 = tiles ? renderTilesSynth(&mapped, &t2, tex2, tileW, tileH, tileRW, tileRH, tileOrg, hasMeta, meta, frame->pts,
                                      &synthOk, &synthMeta)
                   : renderSynth(&mapped, &t2, tex2, fw, frame->height, hasMeta, meta, frame->pts, &synthOk, &synthMeta);
    }
    if (!r2 && tiles) {
        // renderTilesSynth 合成失敗（或沒有位移場以外的最後一步）時退回把真的畫進這條 tex2，
        // 下面仍會 release 才不會讓合成器顯示沒寫完的影像；真的那一張已經在另一條發布。
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            if (!m_SynthFailed) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-SYNTH] tiles synth pass failed - frame synthesis off for this session");
                m_SynthFailed = true;
            }
        }
        pl_frame tp = t2;
        tp.crop.x0 = 0.0f;
        tp.crop.y0 = 0.0f;
        tp.crop.x1 = static_cast<float>(m_Sw.width);
        tp.crop.y1 = static_cast<float>(2 * tileH);
        r2 = drawVideo(&mapped, &tp);  // 沒有右眼時就是原本的 pl_render_image
    }
    // §VR-GAME-MV：開了遊戲 MV 時只存「用遊戲 MV 合成」的那幾張（M-MV2 畫面正確性比對用；區塊比對的照舊不存）
    if (r2 && synthOk && m_BurstLeft > 0) {
        if (m_BurstAbReady) {
            burstWrite(m_BurstAbTex, true, frame->pts, false, true);  // 同幀 A/B：不看深度的那一張先寫（序號同下一筆）
        }
        burstWrite(tex2, m_FlowExternal, frame->pts, false);  // 必須在 finishGpu／release 之前（同 dumpTexture）
    }
    m_BurstAbReady = false;
    if (r2 && dumpCandidate && (synthOk || m_SynthFailed) && (!m_Config.gameMv || m_FlowExternal || m_SynthFailed)) {
        dumpTexture(tex2, dumpPathFor(""));
        // 第一次發布的那一張存成 <路徑>-first.png（副檔名之前插 -first）
        saveDump(firstDump, dumpPathFor("-first"), firstDumpW, firstDumpH);
        if (synthOk && !m_Config.flatSynth) {  // §FLAT-SYNTH 不用縮圖與位移場，沒有東西可存
            // 估位移用到的兩張縮圖與位移場：<路徑>-prev8.png、-cur8.png、-flow.bin
            QString flowPath = dumpPathFor("-flow");
            if (flowPath.endsWith(QLatin1String(".png"), Qt::CaseInsensitive)) {
                flowPath.chop(4);
            }
            flowPath += QLatin1String(".bin");
            dumpSynthInputs(dumpPathFor("-prev8"), dumpPathFor("-cur8"), flowPath);
            if (m_FlowExternal) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-GAMEMV] dump %d: mvMean=(%.6f, %.6f) gCentre=(%.6f, %.6f) gain=%.3f gs=%.3f prevPts=%lld pts=%lld samePose=%u/%u",
                            m_DumpsDone + 1, m_DbgMv[0], m_DbgMv[1], m_DbgMv[2], m_DbgMv[3], m_DbgMv[4], m_DbgMv[5],
                            static_cast<long long>(m_DbgPrevPts), static_cast<long long>(frame->pts), m_DbgPoseSame, m_DbgPoseN);
            }
        }
        m_DumpsDone++;
    }
    if (r2 && synthOk) {
        slotCapture(tex2, tiles ? tileH : frameH, frame->pts, synthStep, synthMeta);
    }
    uint64_t tSynthSubmit = 0;  // §VR-XRLOOP：補幀那一批送出的時刻
    // §VR-LATCH-FLIGHT：這一批不標在途——它做完之後的第二次發布不改 seq，frame thread 等不到它
    const int fin2 = finishGpu(tex2, tSynthSubmit, false);
    if (fin2 < 0) {
        wedged("synthesized frame did not finish within 1 s");
        return false;
    }
    const uint64_t tSynthEnd = nowUs();
    const uint32_t synthUs = sat32(tSynthEnd - tSynthStart);
    noteSynthUs(synthUs);
    if (m_Config.flatSynth) {
        if (r2 && synthOk) {
            m_FlatPrevSynthMs = static_cast<double>(synthUs) / 1000.0;
            m_FlatPrevUsedVector = true;
            auto& fs = FlatMv::stats();
            fs.used.fetch_add(1, std::memory_order_relaxed);
            fs.interpFrames.fetch_add(1, std::memory_order_relaxed);
            fs.gpuUsX100.store(static_cast<uint32_t>(std::min<uint64_t>(synthUs / 10u, 0xffffffffu)), std::memory_order_relaxed);
            FlatMv::noteFrucGpuMs(static_cast<double>(synthUs) / 1000.0);
        }
        else {
            m_FlatPrevSynthMs = 0.0;
        }
    }
    // §VR-MODES：沒補成的原因——host 的向量沒到（這一張的，或前一張的所以沒得核對）還是別的
    m_NoSynthWhy.store(static_cast<uint8_t>(xrsynth::noSynthAfterPass(
                           r2 && synthOk, m_Config.gameMv && serverMvOnly(), m_CurExtMv != nullptr && !m_CurExtMv->hostOffMarker,
                           m_CurIsRepeat, m_SrvNoRef.load(std::memory_order_relaxed) != srvNoRefBefore)),
                       std::memory_order_relaxed);
    const uint64_t releaseNo2 = releaseImage(r2 && synthOk);  // 還是補幀那一條
    synthSwap.leave();  // 換回真的那一條（m_Published 的真的欄位保持不動）
    // §REVIEW-1119：fin2==0 是 hold 失敗但 pl_gpu_finish 已等完，影像畫好了；release 已經做了才更新。
    // 真的那一張的 releaseNo 留在 m_Published（first show 用）；補出的那一張記在 synth 欄位（second show 用）。
    if (fin2 >= 0) {
        std::lock_guard<std::mutex> lk(m_SwMutex);
        if (r2 && synthOk) {
            m_Published.hasSynth = true;
            m_Published.synthMeta = synthMeta;
            m_Published.synthSwapchain = synthSc;
            m_Published.synthGeneration = synthGen;
            m_Published.synthReleaseNo = releaseNo2;
            m_Published.synthSlot = synthSlotNow;
            m_Published.synthRect = {{0, 0}, {synthW, frameH}};
            if (m_Published.slot >= 0) {
                m_RingPub[m_Published.slot] = m_Published;  // 真的那一條的快照（含 hasSynth）
            }
            if (synthSlotNow >= 0) {
                // 補出的那一條自己的顯示快照：peekSettled(slot) 與 releaseNoFor 對的是 xrEndFrame 會用的那條
                Current disp = m_Published;
                disp.subImage.swapchain = synthSc;
                disp.subImage.imageRect = m_Published.synthRect;
                disp.meta = synthMeta;
                disp.releaseNo = releaseNo2;
                disp.generation = synthGen;
                disp.slot = synthSlotNow;
                disp.synthShown = true;
                disp.hasSynth = false;
                disp.at = m_TlAt + synthStep;  // §VR-SYNTH-TIMELINE
                disp.step = synthStep;
                m_RingPub[synthSlotNow] = disp;
            }
        }
        else {
            m_Published.hasSynth = false;
            m_Published.synthMeta = {};
            m_Published.synthSwapchain = XR_NULL_HANDLE;
            m_Published.synthGeneration = 0;
            m_Published.synthReleaseNo = 0;
            m_Published.synthSlot = -1;
            if (m_Published.slot >= 0) {
                m_RingPub[m_Published.slot] = m_Published;
            }
            if (synthSlotNow >= 0) {
                m_RingPub[synthSlotNow] = Current();
            }
        }
    }
    // §VR-XRLOOP：補幀那一批的兩個相位（格點沿用這一張第一批讀到的那一組；hold 失敗就沒有送出的時刻，不記）
    if (yuvAb && r2 && synthOk && fin2 > 0) {
        m_YuvAbSynthUs.push_back(synthUs);
    }
    const bool synthPhaseOk = gridPeriodUs != 0 && r2 && fin2 > 0;
    const uint32_t synthSubPhase = synthPhaseOk ? xrphase::phaseUs(tSynthSubmit, gridUs, gridPeriodUs) : 0u;
    const uint32_t synthDonePhase = synthPhaseOk ? xrphase::phaseUs(tSynthEnd, gridUs, gridPeriodUs) : 0u;
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        if (!r2) {
            m_RenderErrors++;
        }
        m_SynthDrawn += synthOk ? 1 : 0;
        m_SynthGpuUs.push_back(synthUs);
        m_SynthTimes.add(synthUs);  // §VR-SYNTH-SLOTS：5 秒視窗用的另一份
        if (synthPhaseOk) {
            m_Diag.synthSubPhaseUs.push_back(synthSubPhase);
            m_Diag.synthDonePhaseUs.push_back(synthDonePhase);
            m_Diag.phasePeriodUs = gridPeriodUs;
        }
        flushSwLocked();
    }
    // §VR-SYNTH-TIMELINE：下一張還沒到、時間軸已經快走到下一格 → 用同一張再多推一格（最多 kMaxStep＝5 格，執行期由 maxStep 限制）。
    // 等到非開始畫不可才畫；期間有新影像就馬上放掉這一張。dev 傾印的場次不做（讀回的時機以每張一次為準）
    bool alive = true;
    if (timeline && r2 && synthOk && fin2 > 0 && m_Config.dumpPath.isEmpty()) {
        {
            // 這一張已經發布完了，不算「在等的影像」（waitingAgeUs 會把它當成頭盔端跟不上）
            std::lock_guard<std::mutex> lk(m_MailboxMutex);
            m_WaitSinceUs.store(m_Pending != nullptr ? m_PendingAtUs : 0, std::memory_order_relaxed);
        }
        submitLock.unlock();
        for (int done = synthStep; alive;) {
            const xrtl::Latch l = timelineLatch();
            const uint64_t now = nowUs();
            const int step = l.fresh(now) ? xrtl::nextStep(m_TlAt, done, l.wantAfter(now + m_SynthTypUs)) : 0;
            // §FLAT-SYNTH：已經推到下一張該在的位置，再畫也一樣
            const bool pushed = m_Config.flatSynth &&
                                xrflat::pushAt(m_FlatLead, m_FlatSlotK.load(std::memory_order_relaxed), m_FlatBase + done - 1) >= xrflat::kMaxPush;
            if (step == 0 || pushed) {
                break;
            }
            const uint64_t due = l.whenUs(m_TlAt + step);
            const uint64_t start = due > m_SynthTypUs + kTlMarginUs ? due - m_SynthTypUs - kTlMarginUs : 0;
            bool stop = false;
            bool fillGap = false;
            {
                // 一次最多等一個顯示週期就重看一次時間軸（D 可能剛改）
                std::unique_lock<std::mutex> lk(m_MailboxMutex);
                stop = mailboxWaitUntil(lk, std::min<uint64_t>(start, now + l.periodUs),
                                        [this] { return m_StopThread || m_Pending != nullptr; });
                // §FLAT-SYNTH：內容比主機快時（例如 100 fps 用 72 送），兩張之間是 1～3 格，到達卻固定隔 2 格。下一張已經到了、內容卻在更後面時，
                // 中間那一格仍要補，不然是停一格再跳兩格。只補一格，下一張等得起
                fillGap = stop && m_FlatCadence != nullptr && !m_FlatCadence->repeats() && !m_StopThread && m_Pending != nullptr && step == done + 1 &&
                          l.wantAfter(now + m_SynthTypUs) <= m_TlAt + step &&
                          m_TlIndex.peek(m_Pending->pts, static_cast<double>(m_Grid.load(std::memory_order_relaxed) >> 32) * 0.09, 2) > step;
                stop = stop && !fillGap;
            }
            if (stop || !usable() || m_Ctx->gpuWedged() || !m_SynthWant.load(std::memory_order_acquire) ||
                m_DisplayIdle.load(std::memory_order_relaxed)) {
                break;
            }
            if (start > nowUs() && !fillGap) {
                continue;
            }
            const int slot = (m_RingLastWriteSlot + 1) % ringSize();
            submitLock.lock();
            const uint64_t tx0 = nowUs();
            pl_tex tx = nullptr;
            SlotSwap sw{this};
            bool ready = ensureSynthRing(slot, synthW0, synthH0);
            if (ready) {
                sw.enter(slot);
                ready = acquire(&tx, true);
            }
            if (!ready) {
                sw.leave();
                submitLock.unlock();
                break;
            }
            pl_frame t3 = target;
            t3.planes[0].texture = tx;
            VIPLE_VR_FRAME_META metaX = {};
            bool okX = false;
            m_SynthStep = step;
            m_SynthRedraw = true;
            bool rx = false;
            if (m_Config.flatSynth) {
                rx = renderFlatSynth(&mapped, &t3, tx, fw, frame->height, &okX, &metaX);
            }
            else {
                rx = tiles ? renderTilesSynth(&mapped, &t3, tx, tileW, tileH, tileRW, tileRH, tileOrg, hasMeta, meta,
                                              frame->pts, &okX, &metaX)
                           : renderSynth(&mapped, &t3, tx, fw, frame->height, hasMeta, meta, frame->pts, &okX, &metaX);
            }
            m_SynthRedraw = false;
            if (rx && okX) {
                slotCapture(tx, tiles ? tileH : frameH, frame->pts, step, metaX);
            }
            uint64_t subX = 0;
            if (finishGpu(tx, subX, false) < 0) {
                alive = false;
                break;
            }
            const uint64_t relX = releaseImage(rx && okX);
            Current disp;
            disp.subImage.swapchain = m_Sw.swapchain;
            disp.generation = m_Sw.generation;
            const int wX = m_Sw.width;
            sw.leave();
            submitLock.unlock();
            if (!rx || !okX) {
                break;  // 那一條的內容時刻已經清掉，不會被挑到
            }
            {
                std::lock_guard<std::mutex> lk(m_SwMutex);
                const XrSwapchain sc = disp.subImage.swapchain;
                const uint64_t gen = disp.generation;
                disp = m_Published;
                disp.subImage.swapchain = sc;
                disp.subImage.imageRect = {{0, 0}, {wX, frameH}};
                disp.meta = metaX;
                disp.releaseNo = relX;
                disp.generation = gen;
                disp.slot = slot;
                disp.synthShown = true;
                disp.hasSynth = false;
                disp.at = m_TlAt + step;
                disp.step = step;
                m_RingPub[slot] = disp;
            }
            done = step;
            m_TlExtra.fetch_add(1, std::memory_order_relaxed);
            const uint32_t usX = sat32(nowUs() - tx0);
            noteSynthUs(usX);
            if (m_Config.flatSynth && rx && okX) {
                m_FlatPrevSynthMs = static_cast<double>(usX) / 1000.0;
                auto& fs = FlatMv::stats();
                fs.used.fetch_add(1, std::memory_order_relaxed);
                fs.interpFrames.fetch_add(1, std::memory_order_relaxed);
                fs.gpuUsX100.store(static_cast<uint32_t>(std::min<uint64_t>(usX / 10u, 0xffffffffu)), std::memory_order_relaxed);
                FlatMv::noteFrucGpuMs(static_cast<double>(usX) / 1000.0);
            }
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_SynthGpuUs.push_back(usX);
            m_SynthTimes.add(usX);
            flushSwLocked();
        }
        if (!alive) {
            wedged("synthesized frame did not finish within 1 s");
            return false;
        }
        submitLock.lock();
    }
    pl_unmap_avframe(g, &mapped);
    av_frame_free(&frame);
    return true;
}

bool XrVideo::bufferTotals(uint32_t* lag1, uint32_t* lag0) const
{
    // §VR-SYNTH-AUTO：看這一場有沒有開緩衝（建構後不變），不看此刻的配置——frame thread 每秒讀，m_Config.buffer 會被
    // 影像 render thread 中途改；而且累計值是給 host 相減用的，補幀那一段回 0 再跳回原值會被當成一大筆。
    // 補幀開著的那一段兩個值不動＝這段沒有挑選，host 不會因此補送
    if (m_BaseBuffer <= 0) {
        return false;
    }
    *lag1 = m_BufLag1Total.load(std::memory_order_relaxed);
    *lag0 = m_BufLag0Total.load(std::memory_order_relaxed);
    return true;
}

// §VR-BUFFER：每 10 s 印一行 frame thread 的挑選結果（影像 render thread 呼叫，不佔 frame thread 的時間）
void XrVideo::bufferMaybeLog()
{
    const uint64_t now = nowUs();
    if (m_BufLogUs == 0) {
        m_BufLogUs = now;
        return;
    }
    if (now - m_BufLogUs < 10000000ull) {
        return;
    }
    m_BufLogUs = now;
    const uint32_t lag1 = m_BufLag1.exchange(0), lag0 = m_BufLag0.exchange(0);
    const uint32_t rep = m_BufRepeat.exchange(0), skip = m_BufSkipped.exchange(0);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-BUFFER] 10s buffer=%d%s depth=%d up=%u down=%u shown lag1=%u lag0=%u repeat=%u skipped=%u shed=%u cap=%d lag2=%u",
                m_Config.buffer, m_Config.bufferAuto ? " auto" : "", m_BufDepthLog.load(std::memory_order_relaxed),
                m_BufUp.exchange(0), m_BufDown.exchange(0), lag1, lag0, rep, skip, m_BufShed.exchange(0),
                m_BufCap.load(std::memory_order_relaxed), m_BufLag2.exchange(0));
}

void XrVideo::renderThreadMain()
{
#ifdef __linux__
    // §PERF-1113：同 XrContext::frameThreadMain——把這條執行緒的定時器放寬量從預設 50 µs 降到最小，讓有期限的等待
    // （全景影片的 500 µs 輪詢、GPU 等待的逾時）準時醒。只影響這條執行緒、不需要權限
    prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
#endif
    while (true) {
        AVFrame* f = nullptr;
        XrSession session = XR_NULL_HANDLE;
        uint64_t pendingAtUs = 0;
        {
            std::unique_lock<std::mutex> lk(m_MailboxMutex);
            // §PERF-1113：畫面沒在顯示時（setDisplayIdle）每 kIdleTakeIntervalUs 才取一張，其餘留在 mailbox 讓更新的
            // 蓋掉——沒有任何一格會引用的影像不必每張都轉換、等 GPU、release。平常 m_DisplayIdle 是 false，
            // 這個判斷只多讀一個 atomic；恢復顯示時 setDisplayIdle(false) 會叫醒這裡
            const auto idleHold = [this] {
                return m_DisplayIdle.load(std::memory_order_acquire) && nowUs() - m_IdleLastTakeUs < kIdleTakeIntervalUs;
            };
            mailboxWaitUntil(lk, nowUs() + 100000, [&] { return m_StopThread || (m_Pending != nullptr && !idleHold()); });
            if (m_StopThread) {
                break;
            }
            if (m_Pending != nullptr && !idleHold()) {
                f = m_Pending;
                m_Pending = nullptr;
                pendingAtUs = m_PendingAtUs;
                if (m_DisplayIdle.load(std::memory_order_acquire)) {
                    m_IdleLastTakeUs = nowUs();
                }
            }
            session = m_Session;
        }
        // §VR-XRLOOP：這一幀在 mailbox 裡等了多久（放進去 → 取出）；只進統計。dev 的抖動注入睡在這之後，不算在內
        uint32_t mboxUs = 0;
        if (f != nullptr) {
            const uint64_t takenUs = nowUs();
            mboxUs = static_cast<uint32_t>(std::min<uint64_t>(takenUs > pendingAtUs ? takenUs - pendingAtUs : 0, 0xffffffffu));
        }
        reapRetired();
        if (f == nullptr) {
            continue;
        }
        // §VR-RATE-CAUSE：這一張處理完（發布、丟掉或失敗都一樣）之後，「在等的」換成 mailbox 裡那一張（沒有＝0）
        struct WaitReset {
            XrVideo* v;
            ~WaitReset()
            {
                std::lock_guard<std::mutex> lk(v->m_MailboxMutex);
                v->m_WaitSinceUs.store(v->m_Pending != nullptr ? v->m_PendingAtUs : 0, std::memory_order_relaxed);
            }
        } waitReset{this};
        if (m_Ctx->gpuWedged()) {
            // M4a 收尾：已判定 GPU 卡住——不再送新工作（新工作只會跟著卡住）
            av_frame_free(&f);
            noteSwitchDropped();
            continue;
        }
        // dev（--vr-test-jitter）：先睡一下再畫，等同這一張晚到（到達時刻在 renderNewFrame 才取）。不持任何鎖；
        // 睡的時候進來的幀照舊放進 mailbox（latest wins）
        if (const uint32_t jitUs = jitterNextUs()) {
            std::this_thread::sleep_for(std::chrono::microseconds(jitUs));
        }
        // §VR-SYNTH-AUTO：補幀的開關在兩張影像之間換（平常只比一個 atomic 就返回）。要排在算尺寸與挑 swapchain 之前——
        // outputSize（中央區那一條）、緩衝輪到哪一條、swapchain 的高度都看它
        applySynthMode();
        const int packedW = VrDualEye::packedWidth(f);  // §VR-DUAL-EYE：掛著右眼時是兩倍寬，平常就是 f->width
        int outW = packedW, outH = f->height;
        outputSize(packedW, f->height, &outW, &outH);
        // §VR-BUFFER：這一張寫進下一條 swapchain（換進 m_Sw，畫完換回去；見 xrvideo.h 的 m_RingSets）
        // §VR-SYNTH-SHARED：補幀會話有四條普通高度的 swapchain 共用；真的寫下一條，補出的再寫下一條；全速時照樣四條輪流
        int slot = ringOn() ? xrswap::realSlotFor(m_RingNext, ringSize()) : -1;
        if (slot >= 0 && m_RingSets[slot].swapchain == XR_NULL_HANDLE) {
            // 換配置（全速↔補幀）之後舊的那幾條要等新的一張送出才會銷毀，這時再建第二條會撞到 runtime 的數量上限
            //（頭盔上是 5 條，XR_ERROR_LIMIT_REACHED），連著掉好幾張。舊的還在就先沿用剛建好的那一條，下一張再建。
            const int prev = (slot + ringSize() - 1) % ringSize();
            const int wantH = outH;
            std::lock_guard<std::mutex> lk(m_SwMutex);
            if (!m_Retired.empty() && m_RingSets[prev].swapchain != XR_NULL_HANDLE && m_RingSets[prev].width == outW &&
                m_RingSets[prev].height == wantH) {
                slot = prev;
            }
        }
        if (slot >= 0) {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            std::swap(m_Sw, m_RingSets[slot]);
            m_CurSlot = slot;
        }
        // 只有真的發布了才換下一條：沒畫成功時下一張還是寫這一條（它仍是第三新的），不會輪到正要顯示的那一條。
        // m_Published.seq 只有這條執行緒會寫，不必拿鎖讀。§VR-SYNTH-SHARED：這一張最後 release 的是補出的那一條時，
        // 下一張從那條的下一條開始（真的與補出的各佔一條；補幀遲到只有真的發布就往後一條）。
        m_RingLastWriteSlot = slot;
        struct RingRestore {
            XrVideo* v;
            int slot;
            uint64_t seqBefore;
            ~RingRestore()
            {
                if (slot >= 0) {
                    std::lock_guard<std::mutex> lk(v->m_StatsMutex);
                    std::swap(v->m_Sw, v->m_RingSets[slot]);
                    v->m_CurSlot = -1;
                    if (v->m_Published.seq != seqBefore) {
                        const int from = v->m_RingLastWriteSlot >= 0 ? v->m_RingLastWriteSlot : slot;
                        v->m_RingNext = xrswap::nextSlotAfter(from, false, v->ringSize());
                    }
                }
            }
        } ringRestore{this, slot, m_Published.seq};
        // §REVIEW-1119：沉浸模式走 renderEquiFrame，不用平面 swapchain。先建它失敗會 markUnusable，全景也跟著停。
        const bool immersiveNow = m_Immersive.load(std::memory_order_acquire);
        if (session != XR_NULL_HANDLE && usable() &&
            (immersiveNow || ensureSwapchain(session, outW, outH))) {
            m_SwFailStreak = 0;
            renderNewFrame(f, mboxUs, immersiveNow);
            if (m_Config.passTimers) {
                // §VR-PASS：每 60 秒印一行各個 pass 的 GPU 時間（這一張已經發布了，不佔它的時間）
                const std::string line = m_PassStats.takeLine(nowUs());
                if (!line.empty()) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", line.c_str());
                }
            }
        }
        else {
            av_frame_free(&f);
            noteSwitchDropped();
            // §REVIEW-1207：ensureSwapchain 對暫時性失敗（runtime 一時查不到格式清單、這張算出的尺寸是 0）也回 false，
            // 它自己的註解是「下一張再試」。原本一次失敗就永久停用影像；改成連續失敗約 1 秒才放棄。
            if (!immersiveNow && session != XR_NULL_HANDLE && usable() && m_Sw.swapchain == XR_NULL_HANDLE &&
                ++m_SwFailStreak >= kSwFailGiveUp) {
                markUnusable("no usable video swapchain");
            }
        }
        if (slot >= 0 && m_Config.buffer > 0) {
            // §PERF-1113（A33）：10 秒行等這一張發布（或放棄）之後才印，和上面的 [VIPLE-VR-PASS] 一樣不佔它的時間
            bufferMaybeLog();
        }
    }
    {
        // §XR-EXIT-ORDER：離開迴圈時叫醒 stopRenderThread() 的等待者（正常結束或中途停止都走這裡）。
        std::lock_guard<std::mutex> lk(m_MailboxMutex);
        m_ThreadDone = true;
    }
    m_MailboxCv.notify_all();
}

bool XrVideo::timelineOn() const
{
    return m_Config.synth && m_SynthCapable && xrdev::synthTimeline.load(std::memory_order_relaxed);
}

xrtl::Latch XrVideo::timelineLatch()
{
    std::lock_guard<std::mutex> lk(m_SwMutex);
    return m_TlLatch;
}

void XrVideo::waitServerMv(uint64_t untilUs)
{
    if (!m_Config.gameMv || m_ExtMvFailed || !m_HaveExtMvFrameIndex || !serverMvOnly() || m_SrvMvHostOff) {
        return;
    }
    extMvTryLookup();
    if (m_CurExtMv || m_CurIsRepeat) {
        return;
    }
    const uint64_t t0 = nowUs();
    bool hit = false;
    while (!hit && nowUs() < untilUs) {
        {
            std::lock_guard<std::mutex> lk(m_MailboxMutex);
            jitterPromoteLocked();
            if (m_StopThread || m_Pending != nullptr) {
                break;  // 有更新的影像了，這一張補不補都不重要
            }
        }
        hit = vrgamemv::Ring::instance().waitFor(m_ExtMvFrameIndex, 500);
    }
    m_MvWaitN.fetch_add(1, std::memory_order_relaxed);
    if (hit) {
        m_MvWaitHit.fetch_add(1, std::memory_order_relaxed);
        const uint32_t us = static_cast<uint32_t>(std::min<uint64_t>(nowUs() - t0, 0xffffffffu));
        if (us > m_MvWaitMaxUs.load(std::memory_order_relaxed)) {
            m_MvWaitMaxUs.store(us, std::memory_order_relaxed);
        }
        extMvTryLookup();
    }
}

bool XrVideo::current(Current* out, int64_t predNs, int64_t periodNs)
{
    std::lock_guard<std::mutex> lk(m_SwMutex);
    // §VR-REC：開了 --dump-bitstream 時記下這一格顯示的是哪一張（從發布紀錄查它的 rtpTimestamp），給離線重建用
    // §REVIEW-1215 R075：不修——logDisplay 的 fprintf 在 m_SwMutex 內。只有帶 --dump-bitstream 的錄影場次才走到；搬到鎖外要改
    // current() 每格路徑上的鎖範圍（三個返回點都要先抄值再解鎖），沒有頭盔驗不了，代價只是錄影場次偶爾多等一次寫檔。
    const auto logShown = [this](uint64_t seq, uint64_t newest, int synth) {
        int64_t pts = -1;
        const uint64_t n = std::min<uint64_t>(m_PubHead, kPubRing);
        for (uint64_t i = 0; i < n; ++i) {
            const PubRec& p = m_PubRing[(m_PubHead - 1 - i) % kPubRing];
            if (p.seq == seq) {
                pts = p.pts90;
                break;
            }
        }
        BitstreamDump::logDisplay(nowUs(), seq, pts, newest, synth);
    };
    if (!m_HavePublished || m_Published.aspect <= 0.0f) {
        return false;
    }
    *out = m_Published;
    out->fbSeq = m_Published.seq;  // §VR-BUFFER：host 節拍一律照最新的一張
    out->fbDrawnUs = m_Published.lastDrawnUs;
    out->fbHostFrame = m_Published.hostFrame;
    if (m_Config.buffer > 0) {
        // §VR-BUFFER：要顯示的序號＝max(上次顯示的下一張, 最新往前數 buffer 張)，不超過最新。那幾張必定還在各自的
        // swapchain 上（寫入的是第 buffer+2 新的那一條）；找不到（那一張沒畫成功）就退回最新的一張
        const uint64_t newest = m_Published.seq;
        if (m_BufDepth == 0) {
            m_BufAuto.reset(m_Config.buffer);
            m_BufDepth = m_Config.bufferAuto ? m_BufAuto.depth : m_Config.buffer;
            m_BufDepthLog.store(m_BufDepth, std::memory_order_relaxed);
        }
        // §VR-MODES：面板被自動階梯降到比開場低時，自動緩衝的上限照時間換算（見 setBufferDepthCap）。上限變小而現在的
        // 深度超過它 → 馬上降（下面的 pick 會跳過多排的那一張，一次）；上限放寬後照原本的規則，缺貨夠多才再加
        if (m_Config.bufferAuto) {
            const int cap = m_BufCap.load(std::memory_order_relaxed);
            const int maxD = cap > 0 ? (std::min)(m_Config.buffer, cap) : m_Config.buffer;
            if (m_BufAuto.maxDepth != maxD) {
                m_BufAuto.maxDepth = maxD;
                if (m_BufAuto.depth > maxD) {
                    m_BufAuto.depth = maxD;
                    m_BufAuto.winUs = 0;
                    m_BufAuto.starve = 0;
                    m_BufAuto.resetShed();
                    m_BufDepth = maxD;
                    m_BufDepthLog.store(m_BufDepth, std::memory_order_relaxed);
                    m_BufDown.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // §VR-RATE-AUTO：半速時每張本來就佔兩格。11-08 第一版「緩衝少一格」實際等於沒有緩衝（每 10 秒 720 格裡 713 格
        // 顯示最新的那張），稍微晚到就變成「一張 3 格、下一張 1 格」的節奏抖動（每 10 秒 5～15 次）。改成：自動緩衝到
        // 2 格時鎖住節奏——這一張還沒顯示滿 div 格就繼續顯示它（就算新的一張已經到了）。晚到一次節奏就往後挪一格，
        // 之後的每一張都多一格餘裕；積到落後兩張以上才跳過追上。1 格時照舊一到就顯示（延遲最低）
        const int streamDiv = m_StreamDiv.load(std::memory_order_relaxed);
        uint64_t want;
        if (streamDiv >= 2 && m_BufDepth >= 2 && m_BufLastShown != 0 && m_BufShownCount < static_cast<uint32_t>(streamDiv) &&
            newest > m_BufLastShown && newest - m_BufLastShown <= 1) {
            want = m_BufLastShown;
        }
        else {
            int pickDepth = streamDiv >= 2 ? (m_BufDepth >= 2 ? 1 : 0) : m_BufDepth;
            // §VR-BUFFER-SHED：深度 2 卻連續幾秒都排兩張（斷線後一口氣補進來）→ 這一格跳一張、回到落後 1 張
            if (m_Config.bufferAuto && m_BufAuto.wantShed(m_BufLastShown, newest, nowUs(), streamDiv)) {
                pickDepth = 1;
                m_BufShed.fetch_add(1, std::memory_order_relaxed);
            }
            want = xrbuf::pick(m_BufLastShown, newest, pickDepth);
        }
        if (want > newest) {
            want = newest;
        }
        bool found = false;
        if (want != newest) {
            for (const Current& c : m_RingPub) {
                if (c.seq == want && c.aspect > 0.0f && c.generation != 0) {
                    // 複核（11-13）：這一張是畫面沒在顯示時（每 200 ms 一張）畫的 → 不當緩衝用，直接顯示最新的。
                    // 不然重新戴上的頭幾格會顯示 200～600 ms 前的影像
                    if (c.lastDrawnUs < m_IdleEndUs.load(std::memory_order_relaxed)) {
                        break;
                    }
                    *out = c;
                    out->fbSeq = m_Published.seq;
                    out->fbDrawnUs = m_Published.lastDrawnUs;
                    out->fbHostFrame = m_Published.hostFrame;
                    found = true;
                    break;
                }
            }
        }
        const uint64_t shown = found ? want : newest;
        if (shown == m_BufLastShown) {
            m_BufRepeat.fetch_add(1, std::memory_order_relaxed);
        }
        else {
            (shown == newest ? m_BufLag0 : m_BufLag1).fetch_add(1, std::memory_order_relaxed);
            (shown == newest ? m_BufLag0Total : m_BufLag1Total).fetch_add(1, std::memory_order_relaxed);
            if (newest >= shown + 2) {
                m_BufLag2.fetch_add(1, std::memory_order_relaxed);
            }
            if (m_BufLastShown != 0 && shown > m_BufLastShown + 1) {
                m_BufSkipped.fetch_add(static_cast<uint32_t>(shown - m_BufLastShown - 1), std::memory_order_relaxed);
            }
        }
        m_BufShownCount = shown == m_BufLastShown ? m_BufShownCount + 1 : 1;  // §VR-RATE-AUTO：這一張顯示了幾格
        if (m_Config.bufferAuto) {
            const int before = m_BufAuto.depth;
            if (m_BufAuto.step(shown, m_BufLastShown, newest, nowUs(), streamDiv)) {
                m_BufDepth = m_BufAuto.depth;
                m_BufDepthLog.store(m_BufDepth, std::memory_order_relaxed);
                (m_BufDepth > before ? m_BufUp : m_BufDown).fetch_add(1, std::memory_order_relaxed);
            }
        }
        m_BufLastShown = shown;
        if (BitstreamDump::isEnabled()) {
            logShown(shown, newest, 0);
        }
        return true;
    }
    if (timelineOn() && periodNs > 0) {
        // §VR-SYNTH-TIMELINE（xrtimeline.h）：從手上的四條裡挑內容時刻最接近這一格的；不回到更早的影像
        m_TlClock.onSlot(predNs, periodNs);
        if (m_Published.seq != m_TlSeen) {
            const uint64_t skipped = m_TlSeen != 0 && m_Published.seq > m_TlSeen ? m_Published.seq - m_TlSeen - 1 : 0;
            m_TlClock.onArrival(m_Published.at, static_cast<int>(std::min<uint64_t>(skipped, 4)), 2);
            m_TlSeen = m_Published.seq;
        }
        m_TlLatch.us = nowUs();
        m_TlLatch.periodUs = static_cast<uint32_t>(periodNs / 1000);
        m_TlLatch.want = m_TlClock.want();
        const uint64_t idleEnd = m_IdleEndUs.load(std::memory_order_relaxed);
        xrtl::Image im[kRing];
        for (int i = 0; i < kRing; i++) {
            const Current& c = m_RingPub[i];
            // 畫面沒在顯示時畫的舊影像不用（最新的那一張除外）
            if (c.aspect > 0.0f && c.generation != 0 && c.seq >= m_TlLastSeq && (c.seq == m_Published.seq || c.lastDrawnUs >= idleEnd)) {
                im[i] = {c.at, c.step};
            }
        }
        const int best = xrtl::pick(im, kRing, m_TlLatch.want, m_TlLast);
        if (best >= 0) {
            *out = m_RingPub[best];
            out->fbSeq = m_Published.seq;
            out->fbDrawnUs = m_Published.lastDrawnUs;
            out->fbHostFrame = m_Published.hostFrame;
        }
        if (out->step > 0) {
            m_SynthShown.fetch_add(1, std::memory_order_relaxed);
        }
        else if (out->seq == m_TlLastSeq) {
            out->noSynthWhy = m_NoSynthWhy.load(std::memory_order_relaxed);
        }
        m_TlCad.onShown(out->at, out->step, m_TlClock.slot());
        m_TlLast = out->at;
        m_TlLastSeq = out->seq;
        m_FirstShownSeq = out->seq;
    }
    else if (m_Config.synth) {
        // §VR-SYNTH：一張新影像第一次被顯示用真的那一半；同一張再被顯示（半速串流時每張會顯示兩次）就換成
        // 合成的那一半與外插的姿態。沒有合成影像（第一張、掉過幀、合成失敗）時照舊重送真的那一半。
        if (m_Published.seq != m_FirstShownSeq) {
            m_FirstShownSeq = m_Published.seq;
        }
        else if (m_Published.hasSynth && m_Published.synthSwapchain != XR_NULL_HANDLE) {
            // §VR-SYNTH-SHARED：補出來的那一格在另一條 swapchain（普通高度，同一組四條輪流）。
            // 這裡把顯示身分換成那條的 release 序號與世代，releaseNoFor(vcur) 才會對到 xrEndFrame 用的那條。
            out->subImage.swapchain = m_Published.synthSwapchain;
            out->subImage.imageRect = m_Published.synthRect;
            out->meta = m_Published.synthMeta;
            out->releaseNo = m_Published.synthReleaseNo;
            out->generation = m_Published.synthGeneration;
            out->slot = m_Published.synthSlot;
            out->synthShown = true;
            m_SynthShown.fetch_add(1, std::memory_order_relaxed);
        }
        else {
            out->noSynthWhy = m_NoSynthWhy.load(std::memory_order_relaxed);  // §VR-MODES：這一格重複顯示真的那一半
        }
    }
    if (BitstreamDump::isEnabled()) {
        logShown(out->seq, m_Published.seq, out->synthShown ? std::max(1, out->step) : 0);
    }
    return true;
}

uint64_t XrVideo::releaseNoFor(const Current& cur) const
{
    if (cur.slot >= 0 && cur.slot < kRing) {
        return m_RingRel[cur.slot].load(std::memory_order_relaxed);
    }
    return releaseNo();
}

bool XrVideo::peek(Current* out)
{
    std::lock_guard<std::mutex> lk(m_SwMutex);
    if (!m_HavePublished || m_Published.aspect <= 0.0f) {
        return false;
    }
    *out = m_Published;
    return true;
}

bool XrVideo::peekSettled(Current* out, uint32_t maxWaitUs, bool* timedOut, int slot)
{
    const uint64_t t0 = nowUs();
    const bool bySlot = slot >= 0 && slot < kRing;
    if (timedOut != nullptr) {
        *timedOut = false;
    }
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(m_SwMutex);
            if (!m_HavePublished || m_Published.aspect <= 0.0f) {
                return false;
            }
            // §VR-SYNTH-RING：輪流時看 slot 那一條最後發布的那張（還沒發布過就退回最新的一張）
            *out = bySlot && m_RingPub[slot].aspect > 0.0f ? m_RingPub[slot] : m_Published;
        }
        // 快照的 releaseNo 等於最後一次 release 的序號＝這次 release 已經發布（或同一張的第二次發布已經寫回）。
        // 沒畫成功的那一張不會發布，等到期限就照當下的快照處理
        const uint64_t rel = bySlot ? m_RingRel[slot].load(std::memory_order_relaxed) : m_ReleaseNo.load(std::memory_order_relaxed);
        if (out->releaseNo == rel) {
            return true;
        }
        if (nowUs() - t0 >= maxWaitUs) {
            if (timedOut != nullptr) {
                *timedOut = true;
            }
            return true;
        }
        std::this_thread::yield();
    }
}

void XrVideo::markFirstShown(uint64_t seq)
{
    std::lock_guard<std::mutex> lk(m_SwMutex);
    if (m_Config.synth && m_HavePublished && m_Published.seq == seq) {
        m_FirstShownSeq = seq;
    }
}

bool XrVideo::latest(uint64_t* seq, uint64_t* pubUs)
{
    std::lock_guard<std::mutex> lk(m_SwMutex);
    if (!m_HavePublished) {
        return false;
    }
    *seq = m_Published.seq;
    *pubUs = m_Published.publishedUs;
    return true;
}

#ifdef Q_OS_ANDROID
void XrVideo::takeQuestStats(uint64_t* decoded, uint64_t* imported)
{
    const uint64_t curDecoded = m_QuestReceived.load(std::memory_order_relaxed);
    const uint64_t curImported = m_AhbImported.load(std::memory_order_relaxed);
    if (decoded != nullptr) {
        *decoded = curDecoded >= m_QuestSnapDecoded ? (curDecoded - m_QuestSnapDecoded) : curDecoded;
    }
    if (imported != nullptr) {
        *imported = curImported >= m_QuestSnapImported ? (curImported - m_QuestSnapImported) : curImported;
    }
    m_QuestSnapDecoded = curDecoded;
    m_QuestSnapImported = curImported;
}
#endif

bool XrVideo::waitNewerThan(uint64_t seq, uint64_t deadlineUs)
{
    // nowUs() 與 frame thread 的時鐘都是 steady_clock，deadlineUs 可以直接當成它的時間點
    const std::chrono::steady_clock::time_point deadline{std::chrono::microseconds(static_cast<int64_t>(deadlineUs))};
    std::unique_lock<std::mutex> lk(m_SwMutex);
    return m_PubCv.wait_until(lk, deadline, [&] { return m_HavePublished && m_Published.seq != seq; });
}

void XrVideo::flightInfo(uint64_t* latestSeq, uint64_t* flightSeq, uint64_t* flightSubmitUs)
{
    {
        // 快照的任何欄位，影像 render thread 以外的執行緒都要拿 m_SwMutex 讀。還沒有發布過時 seq 是 0
        std::lock_guard<std::mutex> lk(m_SwMutex);
        *latestSeq = m_Published.seq;
    }
    // 在途的標記是兩個 atomic（鎖外讀，影像 render thread 設、清它們時不拿鎖）：先讀序號、再讀時刻、再讀一次序號。
    // 不是 0 的序號每次都比上一次大，所以兩次讀到同一個值＝中間沒有換過一張，那個時刻就是這一張的；
    // 對不上（剛好在換）就當成沒有在途——頂多這一格少等一次。
    // 先讀到舊的 latestSeq、之後才讀到下一張的標記，xrflight::decide 的 F1（flightSeq == latestSeq + 1）會擋掉
    const uint64_t seq = m_FlightSeq.load();
    const uint64_t submitUs = m_FlightSubmitUs.load();
    const bool same = m_FlightSeq.load() == seq;
    *flightSeq = same ? seq : 0;
    *flightSubmitUs = submitUs;
}

size_t XrVideo::drainPublished(uint64_t afterSeq, uint64_t notAfterUs, PubRec* out, size_t max)
{
    std::lock_guard<std::mutex> lk(m_SwMutex);
    size_t n = 0;
    for (uint64_t i = m_PubHead > kPubRing ? m_PubHead - kPubRing : 0; i < m_PubHead && n < max; i++) {
        const PubRec& r = m_PubRing[i % kPubRing];
        if (r.seq <= afterSeq) {
            continue;
        }
        if (r.pubUs > notAfterUs) {
            break;  // 發布時刻隨序號遞增：後面的更晚，留給下一次
        }
        out[n++] = r;
    }
    return n;
}

uint32_t XrVideo::jitterNextUs()
{
    if (!m_Jitter.enabled() || m_Jitter.arrival()) {
        return 0;
    }
    const uint32_t d = m_Jitter.nextUs(nowUs());
    if (d > 0) {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_JitUs.push_back(d);
    }
    return d;
}

namespace {

// 位移估計。頭部轉動造成的影像位移由兩張的算圖姿態逐像素算出來（vs_w＝轉動量；那一部分交給頭盔的重投影處理），
// 這裡只找「扣掉它之後還剩多少」：對每個像素，在上一張裡找 3x3 稀疏區塊最像的位置，用拋物線取到小數格。
// 不夠確定（比「沒有位移」好不到 40%）就當成 0——靜止的場景原樣保留，只有真的在動的物體會被外插。
// 輸出 rg＝剩餘位移（上一張的位置 − 現在的位置 − vs_g，整張 SBS 影像的 UV 單位）。搜尋不跨過左右眼。
// 跑兩次（vs_p＝搜尋半徑、要不要用起點）：先在 1/16 尺寸、半徑 6、沒有起點；再在 1/8 尺寸、半徑 3，以 1/16 那一層
// 的結果（vs_init）為起點。粗的一層沒過門檻時輸出 0，細的一層就等於在 0 附近找。
const char* kFlowHeader = R"GLSL(
float vs_lum(sampler2D t, vec2 uv) { return dot(texture(t, uv).rgb, vec3(0.299, 0.587, 0.114)); }
float vs_c0[9];
float vs_cost(sampler2D prev, vec2 uv, vec2 off, vec2 px, float xmin, float xmax) {
    float c = 0.0;
    for (int j = -1; j <= 1; j++) {
        for (int i = -1; i <= 1; i++) {
            vec2 p = uv + (vec2(float(i), float(j)) * 1.5 + off) * px;
            p.x = clamp(p.x, xmin, xmax);
            c += abs(vs_c0[(j + 1) * 3 + (i + 1)] - vs_lum(prev, p));
        }
    }
    return c;
}
)GLSL";

// §PERF-1113：分塊補幀（renderTilesSynth）的縮圖是從亮度平面縮的，三個通道同一個值——加權和（權重合計 1）就是它
// 自己，直接讀一個通道，搜尋的每次取樣少一次 dot。不分塊的縮圖（renderSynth）是彩色的，仍用上面那一份；
// 除了 vs_lum，其餘要和 kFlowHeader 保持一樣
const char* kFlowHeaderGray = R"GLSL(
float vs_lum(sampler2D t, vec2 uv) { return texture(t, uv).r; }
float vs_c0[9];
float vs_cost(sampler2D prev, vec2 uv, vec2 off, vec2 px, float xmin, float xmax) {
    float c = 0.0;
    for (int j = -1; j <= 1; j++) {
        for (int i = -1; i <= 1; i++) {
            vec2 p = uv + (vec2(float(i), float(j)) * 1.5 + off) * px;
            p.x = clamp(p.x, xmin, xmax);
            c += abs(vs_c0[(j + 1) * 3 + (i + 1)] - vs_lum(prev, p));
        }
    }
    return c;
}
)GLSL";

const char* kFlowBody = R"GLSL(
vec2 sz = vec2(textureSize(vs_cur, 0));
vec2 px = 1.0 / sz;
vec2 uv = gl_FragCoord.xy * px;
float xmin = (uv.x < 0.5 ? 0.0 : 0.5) + 0.5 * px.x;
float xmax = xmin + 0.5 - px.x;
// 頭部轉動造成的位移，逐像素算（小轉角）：這個像素的視線方向是 (tx, ty, -1)，頭轉 w（弧度，機體座標）之後
// tx 變 tx + wy(1+tx²) + wz·ty − wx·tx·ty、ty 變 ty − wx(1+ty²) − wz·tx + wy·tx·ty。只用中心的值（原本的做法）
// 在影像邊緣會差到每幀好幾個像素，靜止的景物看起來「還有位移」，搜尋範圍加大之後窗格這類重複的圖樣就會被配錯。
// §VR-FOVEA：影像是壓縮過的時候，先把座標換回均勻取樣算視線方向，位移再除以這個位置的斜率。
float ex = (uv.x < 0.5 ? uv.x : uv.x - 0.5) * 2.0;
float cx = uv.x < 0.5 ? vs_fv.y : vs_fv.z;
float cy = uv.x < 0.5 ? vs_fv.w : vs_cyr;
float extx = ex < cx ? cx : 1.0 - cx;
float exty = uv.y < cy ? cy : 1.0 - cy;
float ux = (ex - cx) / extx;
float uy = (uv.y - cy) / exty;
float fb = 1.0 - vs_fv.x;
float tx = (vs_fv.x * ux + fb * ux * ux * ux) * extx * vs_tan.x;
float ty = -(vs_fv.x * uy + fb * uy * uy * uy) * exty * vs_tan.y;
// §VR-FOVEA-INSET：分段曲線（中央段斜率 a、外面 k2）
float ik2 = vs_fu > 0.0 ? (1.0 - vs_fv.x * vs_fu) / (1.0 - vs_fu) : 1.0;
if (vs_fu > 0.0) {
    float fx = abs(ux) <= vs_fu ? vs_fv.x * abs(ux) : vs_fv.x * vs_fu + ik2 * (abs(ux) - vs_fu);
    float fy = abs(uy) <= vs_fu ? vs_fv.x * abs(uy) : vs_fv.x * vs_fu + ik2 * (abs(uy) - vs_fu);
    tx = sign(ux) * fx * extx * vs_tan.x;
    ty = -sign(uy) * fy * exty * vs_tan.y;
}
float dtx = vs_w.y * (1.0 + tx * tx) + vs_w.z * ty - vs_w.x * tx * ty;
float dty = -vs_w.x * (1.0 + ty * ty) - vs_w.z * tx + vs_w.y * tx * ty;
vec2 slope = vs_fu > 0.0 ? vec2(abs(ux) <= vs_fu ? vs_fv.x : ik2, abs(uy) <= vs_fu ? vs_fv.x : ik2)
                        : vec2(vs_fv.x + 3.0 * fb * ux * ux, vs_fv.x + 3.0 * fb * uy * uy);
vec2 g = vec2(-0.5 * dtx / vs_tan.x, dty / vs_tan.y) / slope * sz;
for (int j = -1; j <= 1; j++) {
    for (int i = -1; i <= 1; i++) {
        vec2 p = uv + vec2(float(i), float(j)) * 1.5 * px;
        p.x = clamp(p.x, xmin, xmax);
        vs_c0[(j + 1) * 3 + (i + 1)] = vs_lum(vs_cur, p);
    }
}
float czero = vs_cost(vs_prev, uv, g, px, xmin, xmax);
float best = czero;
vec2 bd = vec2(0.0);
vec2 init = vec2(0.0);
// §REVIEW-1127 qt_xr #3：靜止區提前結束。下面的採用條件是 czero - best > 0.4*czero + 0.08，即 best < 0.6*czero - 0.08；
// best ≥ 0（成本是絕對值的和加上非負的距離項），所以 czero ≤ 0.08/0.6 ≈ 0.1333 時永遠不成立、r 一定是 0。
// 門檻取 0.13（比 0.1333 留 0.002 的餘裕，就算驅動用較低精度算也不會誤判），這時不必搜尋。
// 輸出的 .xy（位移）完全不變；只有 .z（best）在提前結束時是 czero 而不是搜尋到的最小值，.z 只有 dev 的 flow.bin dump 會讀。
// §VR-SYNTH-EDGE（2026-12-05）：扣掉頭部轉動之後，這一格在上一張裡的位置（uv＋g）落在這一眼的影像外面——頭轉動時
// 從邊緣轉進來的那一條，上一張沒有這塊內容。比對只會對到被夾住的邊緣像素：czero 很大、搜尋隨便找到一個「比較像」的
// 位置就過門檻，得到假的位移，補出來的那一格在視野邊緣整條被拉歪（轉得越快越寬：120°/s 約 2.6 格、300°/s 約 6.5 格；
// 離線模型 synth_model.py 的 turn120_static：靜止場景該是 0 的位移場有 0.43% 的格子在動、全在這一條）。這種格子不估。
// 邊界往內縮 min(|g|, 1.5) 格（3×3 稀疏區塊的半徑）：頭不動時 g＝0，邊緣的格子照舊可以估。
vec2 vs_gm = min(abs(g), vec2(1.5)) * px;
vec2 vs_rp = uv + g * px;
float vs_e0 = uv.x < 0.5 ? 0.0 : 0.5;
bool vs_refout = vs_rp.x < vs_e0 + vs_gm.x || vs_rp.x > vs_e0 + 0.5 - vs_gm.x || vs_rp.y < vs_gm.y || vs_rp.y > 1.0 - vs_gm.y;
bool vs_search = czero > 0.13 && !vs_refout;
if (vs_search && vs_p.y > 0.5) {
    init = texture(vs_init, uv).xy * sz;  // 粗的一層給的剩餘位移（UV）換成這一層的格數
}
int rad = vs_search ? int(vs_p.x + 0.5) : -1;  // -1：下面的迴圈一次都不跑
for (int dy = -rad; dy <= rad; dy++) {
    for (int dx = -rad; dx <= rad; dx++) {
        vec2 d = init + vec2(float(dx), float(dy));
        float c = vs_cost(vs_prev, uv, g + d, px, xmin, xmax) + 0.004 * length(d);
        if (c < best) { best = c; bd = d; }
    }
}
vec2 r = vec2(0.0);
if (vs_search && czero - best > 0.4 * czero + 0.08) {
    float cxm = vs_cost(vs_prev, uv, g + bd + vec2(-1.0, 0.0), px, xmin, xmax);
    float cxp = vs_cost(vs_prev, uv, g + bd + vec2(1.0, 0.0), px, xmin, xmax);
    float cym = vs_cost(vs_prev, uv, g + bd + vec2(0.0, -1.0), px, xmin, xmax);
    float cyp = vs_cost(vs_prev, uv, g + bd + vec2(0.0, 1.0), px, xmin, xmax);
    float bc = vs_cost(vs_prev, uv, g + bd, px, xmin, xmax);
    vec2 sub = vec2(0.0);
    float denx = cxm - 2.0 * bc + cxp;
    float deny = cym - 2.0 * bc + cyp;
    if (denx > 1e-5) { sub.x = clamp(0.5 * (cxm - cxp) / denx, -0.5, 0.5); }
    if (deny > 1e-5) { sub.y = clamp(0.5 * (cym - cyp) / deny, -0.5, 0.5); }
    r = bd + sub;
}
// §VR-SYNTH-TEMPORAL：vs_p.z > 0.5（細的一層、後面接 kFlowFilterBody）時 .zw 改放「這一格的內容在上一張裡偏了多少」
// （頭部轉動＋位移，UV），下一張拿它回頭查這一張的位移；.z 原本的 best 只有 dev 的 flow.bin 會讀，過濾後那一張不再帶。
color = vs_p.z > 0.5 ? vec4(r * px, (g + r) * px) : vec4(r * px, best, 1.0);
)GLSL";

// §VR-SYNTH-TEMPORAL＋§VR-SYNTH-CLEAN（2026-12-05）：區塊比對的結果先過濾再拿去補幀。vs_raw＝這一張剛估的
// （xy＝位移、zw＝內容在上一張的偏移，都是 UV）、vs_praw＝上一張估的；vs_tp＝(有沒有上一張可以核對, 兩組時間跨度的比)。
// 規則與數字同 xrsynthguard.h 的說明與離線模型 synth_model.py（flow_temporal → flow_clean），單位是位移場的格：
//   1. 時間一致：這一格的位移要和同一塊內容在上一張的位移差不多（差 ≤ 一半長度＋1 格），否則歸零。配錯的地方
//      （物體移開後露出來的背景、重複的圖樣）每一張配到的都不一樣；真的在動的東西連續兩張相近。
//   2. 孤立：自己有位移、同一眼的 8 個鄰格沒有任何一格往差不多的方向動（差 ≤ 一半長度＋半格）→ 歸零。
//   3. 補洞：自己沒有位移、8 個鄰格至少 6 格有而且彼此一致 → 填它們的平均（物體中間紋理太淡沒過門檻的洞）。
// 輸出寫進 m_Flow：xy＝過濾後的位移（UV）、z＝這一格怎麼處理的（0 原樣、0.25 時間不一致、0.5 孤立、0.75 補洞；
// dev 的 flow.bin 看得到）、w＝1。
const char* kFlowFilterBody = R"GLSL(
vec2 sz = vec2(textureSize(vs_raw, 0));
vec2 px = 1.0 / sz;
ivec2 ic = ivec2(gl_FragCoord.xy);
int hw = int(sz.x) / 2;
int x0 = ic.x < hw ? 0 : hw;
int x1 = x0 + hw - 1;
int y1 = int(sz.y) - 1;
float pmin = (ic.x < hw ? 0.0 : 0.5) + 0.5 * px.x;
float pmax = pmin + 0.5 - px.x;
vec2 vf[9];
float code = 0.0;
for (int j = -1; j <= 1; j++) {
    for (int i = -1; i <= 1; i++) {
        ivec2 t = ivec2(clamp(ic.x + i, x0, x1), clamp(ic.y + j, 0, y1));
        vec4 f = texelFetch(vs_raw, t, 0);
        vec2 r = f.xy * sz;
        if (vs_tp.x > 0.5 && dot(r, r) > 0.0) {
            vec2 p = (vec2(t) + 0.5) * px + f.zw;
            p = vec2(clamp(p.x, pmin, pmax), clamp(p.y, 0.5 * px.y, 1.0 - 0.5 * px.y));
            vec2 rp = texture(vs_praw, p).xy * sz * vs_tp.y;
            if (length(rp - r) > 0.5 * length(r) + 1.0) {
                r = vec2(0.0);
                if (i == 0 && j == 0) { code = 0.25; }
            }
        }
        vf[(j + 1) * 3 + (i + 1)] = r;
    }
}
vec2 c = vf[4];
float ln = length(c);
int support = 0;
int nact = 0;
vec2 sum = vec2(0.0);
for (int n = 0; n < 9; n++) {
    if (n == 4) { continue; }
    if (length(vf[n] - c) <= 0.5 * ln + 0.5) { support++; }
    if (length(vf[n]) > 0.2) { nact++; sum += vf[n]; }
}
vec2 o = c;
if (ln > 0.2) {
    if (support == 0) { o = vec2(0.0); code = 0.5; }
} else if (nact >= 6) {
    vec2 mean = sum / float(nact);
    float dev = 0.0;
    for (int n = 0; n < 9; n++) {
        if (n != 4 && length(vf[n]) > 0.2) { dev = max(dev, length(vf[n] - mean)); }
    }
    if (dev <= 0.5 * length(mean) + 0.5) { o = mean; code = 0.75; }
}
color = vec4(o * px, code, 1.0);
)GLSL";

// 合成那一格的位移（kCombineBody 與 kTilesSynthHead 共用）：在這一點周圍取 m_Flow 的四個點，輸出 mv。
// 需要的變數：uv、fpx、fmin、fmax、tsz、vs_k、vs_flow、vs_zedge。
// 一般區域：四點平均（平滑）。物體邊緣：四點裡有的是物體的位移、有的是背景的，平均會讓邊緣只走一半、拖出殘影。
//   - M-MV2（區塊比對，或外部 MV 沒有深度，或 --vr-game-mv nodepth）：最大的位移明顯大於平均＝在邊緣上。往回取樣的那一點
//     在物體上（那裡的位移也大）＝物體會蓋到這裡；或這一點現在就在物體上（後緣）——才用最大的，兩邊都是背景就不動
//     （第一版直接用最大的，手把旁邊的文字被拉歪）。
//   - §VR-SYNTH-LINE（2.1.188 起）：最大的位移不到 12.8 像素（1/8 網格的 1.6 格）時不挑最大的，改用平均；兩邊都是背景就用
//     這一點自己的，不歸 0。比格子細的線（桌面中線）用 3x3 稀疏取樣比不準：真的動 0.5 格時，沿線的格輪流估成 0、1、1.5 格，
//     在「最大」與 0 之間切換等於把誤差放大成一截一截的斷線。兩邊都是背景時也用平均的話，手旁邊的背景會被帶著走。
//     同一條規則有四份（這裡、kCombineFastBody、kTilesSynthFastHead、xryuvdirect.h 的 kSynthFastSelect），要一起改；
//     離線核對：scripts/steamframe/synth-check/thin_line_check.py
//   - §VR-GAME-MV（M-MV3）：外部 MV 帶逆深度（.z，越大越近；.w＝2.0）時改用深度判斷前景。位移大小判不出的情況：
//     平滑轉向／走路時背景的剩餘位移比手上的武器大（舊規則選到背景的位移、把武器邊緣拖走）、背景本身在動（舊規則讓背景停住）。
//     四點的逆深度差夠大（6 bit 平方根量化下至少差 2 階，且遠的那點比近的遠 1.4 倍以上）＝跨過前景／背景的斷層：
//     往回沿前景位移取樣的那一點是前景（前景會蓋到這裡），或這一點現在就是前景（後緣：再往後取到的是被露出來的背景）→ 跟前景走；
//     否則跟背景自己的位移走（不是 0）。
static const char* const kSynthMvSelect = R"GLSL(
vec2 mv = vec2(0.0);
vec2 mvMax = vec2(0.0);
vec2 mvFg = vec2(0.0);
vec2 mvBg = vec2(0.0);
float zmax = -1.0;
float zmin = 2.0;
bool zext = vs_zedge > 0.5;
for (int j = -1; j <= 1; j += 2) {
    for (int i = -1; i <= 1; i += 2) {
        vec2 q = uv + vec2(float(i), float(j)) * fpx;
        q.x = clamp(q.x, fmin, fmax);
        vec4 f = VS_FLOW(q);
        mv += f.xy;
        if (dot(f.xy, f.xy) > dot(mvMax, mvMax)) { mvMax = f.xy; }
        zext = zext && f.w > 1.5;
        if (f.z > zmax) { zmax = f.z; mvFg = f.xy; }
        if (f.z < zmin) { zmin = f.z; mvBg = f.xy; }
    }
}
mv *= 0.25;
vec2 cq = vec2(clamp(uv.x, fmin, fmax), uv.y);
if (zext && zmax > 0.0) {
    if ((sqrt(zmax) - sqrt(max(zmin, 0.0))) * 63.0 >= 2.0 && zmin < 0.7 * zmax) {
        float zmid = 0.5 * (zmax + zmin);
        vec2 sq = uv + VS_TOENC(VS_K * mvFg);
        sq.x = clamp(sq.x, fmin, fmax);
        bool fgSrc = VS_FLOW(sq).z >= zmid;
        bool fgHere = VS_FLOW(cq).z >= zmid;
        mv = (fgSrc || fgHere) ? mvFg : mvBg;
    }
} else if (length(VS_TOENC(mvMax) * tsz) > 1.5 * length(VS_TOENC(mv) * tsz) + 1.0) {
    vec2 sq = uv + VS_TOENC(VS_K * mvMax);
    sq.x = clamp(sq.x, fmin, fmax);
    vec2 ms = VS_FLOW(sq).xy;
    vec2 mc = VS_FLOW(cq).xy;
    float big = dot(mvMax, mvMax);
    bool onObj = dot(ms, ms) > 0.25 * big || dot(mc, mc) > 0.25 * big;
    bool small = length(VS_TOENC(mvMax) * tsz) <= 12.8;  // §VR-SYNTH-LINE
    mv = onObj ? (small ? mv : mvMax) : (small ? mc : vec2(0.0));
}
)GLSL";
// 上面的 63＝(1 << vrgamemv::kDepthBits) − 1（深度量化成 round(sqrt(逆深度)·63)）
static_assert(vrgamemv::kDepthBits == 6, "kSynthMvSelect hard-codes the 6-bit depth quantization");

// 合成＋複製：上半原樣複製這一張（§VR-GAMEMV-HOLD 續推時 vs_k0 > 0，上半也走同一條外插路徑）；
// 下半把這一張沿（平滑過的）剩餘位移往前推 vs_k 個串流週期——內容從 uv＋mv 移到 uv，
// 再過 k 個週期會到 uv − k·mv，所以反向取樣 uv ＋ k·mv。取樣不跨過左右眼的分界。
// §SYNTH-FOV-FOLD（2026-11-27）：位移是壓縮（注視點）空間的量，原本直接在壓縮空間加上去取樣。注視點曲線斜率不連續的地方
// （分段曲線的內外交界，每眼約 35％、74％處）同樣的畫面移動在兩側是不同長度：取樣位置往回折，畫面在那條直線兩側鏡像重複
// （同幀 A/B 傾印看得到，區塊比對與遊戲 MV 都有，轉頭／手快速移動時最明顯）。改成在均勻（輸出）空間位移：
// 合成讀的是換成均勻空間的 m_FlowU（見 kFlowToUniformBody），平均／挑前景都在均勻單位，加在輸出座標上，再反解回
// 壓縮空間取樣；kSynthMvSelect 裡往回查 m_Flow 的位置用 VS_TOENC 換回壓縮座標。沒有注視點時斜率＝1，結果不變。
// 第一版只在最後除以這一點的斜率：跨交界的雙線性內插已經混了兩種單位，實測（2.0.322）摺痕照舊。
static const std::string kCombineBody = std::string(R"GLSL(
vec2 tsz = vec2(textureSize(vs_full, 0));
vec2 fc = gl_FragCoord.xy;
// §VR-SYNTH-SHARED：合成的這張 swapchain 是普通高度，一次只寫一種（vs_side：0＝真的那張、1＝補出來那張）
bool bottom = vs_side > 0.5;
vec2 po = fc / vs_osz;
vec2 fsl;
vec2 uv = vs_unwarps(po, vs_fv, vs_cyr, vs_fu, fsl);
float k = bottom ? vs_k : vs_k0;
if (!bottom && !(vs_k0 > 0.0)) {
    color = texture(vs_full, uv);
} else {
    vec2 fpx = 0.75 / vec2(textureSize(vs_flow, 0));
    float fmin = (uv.x < 0.5 ? 0.0 : 0.5) + fpx.x;
    float fmax = fmin + 0.5 - 2.0 * fpx.x;
#define VS_FLOW(q) texture(vs_flow, q)
#define VS_TOENC(v) ((v) * fsl)
#define VS_K k
)GLSL") + kSynthMvSelect + R"GLSL(
    float xmin = (uv.x < 0.5 ? 0.0 : 0.5) + 0.5 / tsz.x;
    float pmin = po.x < 0.5 ? 0.0 : 0.5;
    // §VR-GAMEMV-HOLD：單格的外插距離封頂（輸出半高的 1.1％，每眼 2154 時約 24 px）。位移場只有 1/8 解析度，貼近鏡頭又動得快的
    // 物體邊緣外插太遠會撕成一條一條（續推 k＝1～2.5 時最明顯，2.0.330 實錄）；寧可少推一點。超過的部分等比例縮短，不會有斷層
    vec2 dsp = k * mv;  // mv 已是均勻空間的量（VS_FLOW 逐格換算過）
    float dlen = length(dsp * vs_osz);
    float dcap = 0.011 * vs_osz.y * max(1.0, 2.0 * k);
    if (dlen > dcap) { dsp *= dcap / dlen; }
    vec2 ps = po + dsp;
    ps = vec2(clamp(ps.x, pmin, pmin + 0.4999), clamp(ps.y, 0.0, 1.0));
    vec2 s = vs_unwarp(ps, vs_fv, vs_cyr, vs_fu);
    s.x = clamp(s.x, xmin, xmin + 0.5 - 1.0 / tsz.x);
    s.y = clamp(s.y, 0.5 / tsz.y, 1.0 - 0.5 / tsz.y);
    color = texture(vs_full, s);
#ifdef VS_DEBLUR
    // §VR-SYNTH-DEBLUR：同 kTilesSynthDeblur，這條讀的是轉好的 RGB。沒有定義 VS_DEBLUR＝--vr-sharpen blurry-synth（與測試比對舊路）
    {
        vec2 pf = fract(s * tsz - 0.5);
        float ph = 2.0 * dot(pf, 1.0 - pf);
        vec3 ns = textureOffset(vs_full, s, ivec2(0, -1)).rgb + textureOffset(vs_full, s, ivec2(-1, 0)).rgb +
                  textureOffset(vs_full, s, ivec2(1, 0)).rgb + textureOffset(vs_full, s, ivec2(0, 1)).rgb;
        color.rgb = clamp(color.rgb + 0.15 * ph * (4.0 * color.rgb - ns), 0.0, 1.0);
    }
#endif
}
)GLSL";

// §VR-FRUC-SRV：均勻空間 RG16F 無深度輕量 4-tap 前景選格（對齊離線 warp_server_snap_bgra，靜止區跳過分支）
static const std::string kCombineFastBody = R"GLSL(
vec2 tsz = vec2(textureSize(vs_full, 0));
vec2 fc = gl_FragCoord.xy;
// §VR-SYNTH-SHARED：一次只寫一種（vs_side 0＝真的、1＝補出來那張），swapchain 是普通高度
bool bottom = vs_side > 0.5;
vec2 po = fc / vs_osz;
vec2 uv = vs_unwarp(po, vs_fv, vs_cyr, vs_fu);
float k = bottom ? vs_k : vs_k0;
if (!bottom && !(vs_k0 > 0.0)) {
    color = texture(vs_full, uv);
} else if (!(k > 0.0)) {
    color = texture(vs_full, uv);
} else {
    vec2 fpx = 0.75 / vec2(textureSize(vs_flow, 0));
#ifdef VS_MONO
    float fmin = fpx.x;
    float fmax = fmin + 1.0 - 2.0 * fpx.x;
#else
    float fmin = (po.x < 0.5 ? 0.0 : 0.5) + fpx.x;
    float fmax = fmin + 0.5 - 2.0 * fpx.x;
#endif
    vec2 mv = vec2(0.0);
    vec2 mvMax = vec2(0.0);
    float maxD2 = 0.0;
    for (int j = -1; j <= 1; j += 2) {
        for (int i = -1; i <= 1; i += 2) {
            vec2 fq = vec2(clamp(po.x + float(i) * fpx.x, fmin, fmax), clamp(po.y + float(j) * fpx.y, fpx.y, 1.0 - fpx.y));
            vec2 f = texture(vs_flow, fq).xy;
            mv += f;
            float d2 = dot(f, f);
            if (d2 > maxD2) { maxD2 = d2; mvMax = f; }
        }
    }
    mv *= 0.25;
    bool edge = maxD2 > 0.0 && length(mvMax * vs_osz) > 1.5 * length(mv * vs_osz) + 1.0;
    if (edge) {
        vec2 sq = vec2(clamp(po.x + k * mvMax.x, fmin, fmax), clamp(po.y + k * mvMax.y, fpx.y, 1.0 - fpx.y));
        vec2 cq = vec2(clamp(po.x, fmin, fmax), clamp(po.y, fpx.y, 1.0 - fpx.y));
        vec2 ms = texture(vs_flow, sq).xy;
        vec2 mc = texture(vs_flow, cq).xy;
        bool onObj = dot(ms, ms) > 0.25 * maxD2 || dot(mc, mc) > 0.25 * maxD2;
        bool small = length(mvMax * tsz) <= 12.8;  // §VR-SYNTH-LINE
        mv = onObj ? (small ? mv : mvMax) : (small ? mc : vec2(0.0));
    }
#ifdef VS_MONO
    // §FLAT-OCCLUDE：背景整片在動時，不動的是前景（說明見 xryuvdirect.h 的 kSynthFastSelect，兩份要一起改）
    float dl = length(mv * vs_osz);
    if (vs_zedge > 0.5 && dl > 6.0) {
        vec2 hq = vec2(clamp(po.x, fmin, fmax), clamp(po.y, fpx.y, 1.0 - fpx.y));
        float here = length(texture(vs_flow, hq).xy * vs_osz);
        if (edge && here < 0.35 * dl) {
            mv = vec2(0.0);
        } else if (here > 0.6 * dl) {
            float t = 1.0;
            for (int n = 0; n < 4; n++) {
                vec2 bq = po + k * t * mv;
                bq = vec2(clamp(bq.x, fmin, fmax), clamp(bq.y, fpx.y, 1.0 - fpx.y));
                if (length(texture(vs_flow, bq).xy * vs_osz) >= 0.35 * dl) { break; }
                t -= 0.25;
            }
            mv *= t;
        }
    }
    float xmin = 0.5 / tsz.x;
    float pmin = 0.0;
#else
    float xmin = (uv.x < 0.5 ? 0.0 : 0.5) + 0.5 / tsz.x;
    float pmin = po.x < 0.5 ? 0.0 : 0.5;
#endif
    vec2 dsp = k * mv;
    float dlen = length(dsp * vs_osz);
#ifdef VS_MONO
    float dcap = 0.04 * vs_osz.y * max(1.0, 2.0 * k);
#else
    float dcap = 0.011 * vs_osz.y * max(1.0, 2.0 * k);
#endif
    if (dlen > dcap) { dsp *= dcap / dlen; }
    vec2 ps = po + dsp;
#ifdef VS_MONO
    ps = vec2(clamp(ps.x, pmin, pmin + 0.9999), clamp(ps.y, 0.0, 1.0));
#else
    ps = vec2(clamp(ps.x, pmin, pmin + 0.4999), clamp(ps.y, 0.0, 1.0));
#endif
    vec2 s = vs_unwarp(ps, vs_fv, vs_cyr, vs_fu);
#ifdef VS_MONO
    s.x = clamp(s.x, xmin, xmin + 1.0 - 1.0 / tsz.x);
#else
    s.x = clamp(s.x, xmin, xmin + 0.5 - 1.0 / tsz.x);
#endif
    s.y = clamp(s.y, 0.5 / tsz.y, 1.0 - 0.5 / tsz.y);
    color = texture(vs_full, s);
#ifdef VS_DEBLUR
    // §VR-SYNTH-DEBLUR：同 kTilesSynthDeblur，這條讀的是轉好的 RGB。沒有定義 VS_DEBLUR＝--vr-sharpen blurry-synth（與測試比對舊路）
    {
        vec2 pf = fract(s * tsz - 0.5);
        float ph = 2.0 * dot(pf, 1.0 - pf);
        vec3 ns = textureOffset(vs_full, s, ivec2(0, -1)).rgb + textureOffset(vs_full, s, ivec2(-1, 0)).rgb +
                  textureOffset(vs_full, s, ivec2(1, 0)).rgb + textureOffset(vs_full, s, ivec2(0, 1)).rgb;
        color.rgb = clamp(color.rgb + 0.15 * ph * (4.0 * color.rgb - ns), 0.0, 1.0);
    }
#endif
}
)GLSL";

// §VR-GAME-MV（M-MV2）：把外部遊戲 MV 轉成 m_Flow（與 kFlowBody 的輸出格式、符號、單位完全相同）。
//
// 輸入 vs_mv 是遊戲端 1/16 網格：x/y＝SBS UV 位移（uv_prev − uv_cur）、z＝正規化逆深度（0＝沒有）、w＝1。
// 輸出 m_Flow.xy＝「上一張的位置 − 這一張的位置 − 頭部轉動造成的位移」，整張 SBS 影像的 UV、注視點壓縮空間。
//
// 換算：
//   1. m_Flow 的像素座標 uv 是壓縮（注視點）空間。先照 kFlowBody 的正向映射算出這個像素的視線方向 (tx, ty)，
//      同時得到它在均勻（算圖）空間的座標：每眼的均勻座標＝c ＋ tx/tanW（y 為 c − ty/tanH；ext 在換算中約掉）。
//   2. 遊戲的 MV 是均勻空間的量，所以在均勻座標取樣 vs_mv 得到 Δuv_sbs；frameStep（K_step）>1 時乘上它，
//      換成「兩張編碼幀之間」的位移（伺服器送的是單一遊戲幀的位移，見 §3.3／§5.2）。
//      註：§8.3 的「除以 K_step」與 §3.3、§5.2 及 server 實際送出的內容相反（display_vr 送的是配對到的那一筆
//      單一遊戲幀 MV，k_step 另外記在 CHUNK_HDR）；這裡照 §3.3／§5.2 乘上，K_step＝1 時兩者相同。
//   3. 頭部轉動用和 kFlowBody 完全相同的一段公式（同樣的 vs_w／vs_tan／tx／ty）算出 g，再一起除以注視點曲線
//      斜率 slope（kFlowBody 也是 /slope）→ 回到壓縮空間。
//   4. NaN 或 |r| > 0.25 UV 的格點歸 0（§5.3 F5）；.z 放逆深度（M-MV3 用）、.w＝2.0 標記外部 MV。
const char* kExtFlowBody = R"GLSL(
vec2 uv = gl_FragCoord.xy / vs_fsz;
float ex = (uv.x < 0.5 ? uv.x : uv.x - 0.5) * 2.0;
float cx = uv.x < 0.5 ? vs_fv.y : vs_fv.z;
float cy = uv.x < 0.5 ? vs_fv.w : vs_cyr;
float extx = ex < cx ? cx : 1.0 - cx;
float exty = uv.y < cy ? cy : 1.0 - cy;
float ux = (ex - cx) / extx;
float uy = (uv.y - cy) / exty;
float fb = 1.0 - vs_fv.x;
float tx = (vs_fv.x * ux + fb * ux * ux * ux) * extx * vs_tan.x;
float ty = -(vs_fv.x * uy + fb * uy * uy * uy) * exty * vs_tan.y;
float ik2 = vs_fu > 0.0 ? (1.0 - vs_fv.x * vs_fu) / (1.0 - vs_fu) : 1.0;
if (vs_fu > 0.0) {
    float fx = abs(ux) <= vs_fu ? vs_fv.x * abs(ux) : vs_fv.x * vs_fu + ik2 * (abs(ux) - vs_fu);
    float fy = abs(uy) <= vs_fu ? vs_fv.x * abs(uy) : vs_fv.x * vs_fu + ik2 * (abs(uy) - vs_fu);
    tx = sign(ux) * fx * extx * vs_tan.x;
    ty = -sign(uy) * fy * exty * vs_tan.y;
}
vec2 slope = vs_fu > 0.0 ? vec2(abs(ux) <= vs_fu ? vs_fv.x : ik2, abs(uy) <= vs_fu ? vs_fv.x : ik2)
                        : vec2(vs_fv.x + 3.0 * fb * ux * ux, vs_fv.x + 3.0 * fb * uy * uy);
// 均勻空間的座標（每眼 0..1 再併回整張 SBS）。兩眼交界用半個 texel 夾住，避免雙線性取樣混到另一眼的向量
vec2 lin = vec2((uv.x < 0.5 ? 0.0 : 0.5) + 0.5 * (cx + tx / vs_tan.x), cy - ty / vs_tan.y);
float xmin = (uv.x < 0.5 ? 0.0 : 0.5) + 0.5 / vs_gsz.x;
float xmax = xmin + 0.5 - 1.0 / vs_gsz.x;
lin = vec2(clamp(lin.x, xmin, xmax), clamp(lin.y, 0.5 / vs_gsz.y, 1.0 - 0.5 / vs_gsz.y));
vec4 m = texture(vs_mv, lin);
// §VR-GAME-MV（M-MV3）：網格是 1/16、m_Flow 是 1/8，雙線性會在前景／背景的深度斷層上混出「走一半」的向量與深度
// （物體邊緣拖影的來源之一）。四個鄰格跨過斷層（判斷同 kSynthMvSelect）時改取最近的那一格，斷層保持銳利。
if (vs_zedge > 0.5) {
    vec2 tc = lin * vs_gsz - 0.5;
    ivec2 b = ivec2(floor(tc));
    int ehw = int(vs_gsz.x) / 2;
    int ex0 = uv.x < 0.5 ? 0 : ehw;
    int ex1 = ex0 + ehw - 1;
    int ey1 = int(vs_gsz.y) - 1;
    float gzmax = 0.0;
    float gzmin = 2.0;
    for (int k = 0; k < 4; k++) {
        ivec2 t = ivec2(clamp(b.x + (k & 1), ex0, ex1), clamp(b.y + (k >> 1), 0, ey1));
        float z = texelFetch(vs_mv, t, 0).z;
        gzmax = max(gzmax, z);
        gzmin = min(gzmin, z);
    }
    if (gzmax > 0.0 && (sqrt(gzmax) - sqrt(gzmin)) * 63.0 >= 2.0 && gzmin < 0.7 * gzmax) {
        ivec2 n = ivec2(floor(tc + 0.5));
        m = texelFetch(vs_mv, ivec2(clamp(n.x, ex0, ex1), clamp(n.y, 0, ey1)), 0);
    }
}
vec2 d = m.xy * vs_step;
float dtx = vs_w.y * (1.0 + tx * tx) + vs_w.z * ty - vs_w.x * tx * ty;
float dty = -vs_w.x * (1.0 + ty * ty) - vs_w.z * tx + vs_w.y * tx * ty;
vec2 g = vec2(-0.5 * dtx / vs_tan.x, dty / vs_tan.y);
vec2 r = (d - g) / slope;
if (!(dot(r, r) <= 0.0625)) {
    r = vec2(0.0);  // NaN／Inf 或 |r| > 0.25 UV
}
// F6 HUD 保護（§5.3，M-MV2 實測：UEVR 的選單被底下場景的 MV 拉歪）：遊戲的 MV 不知道上面疊了選單／HUD。
// 比兩個假設在這一格（含上下左右鄰格）哪個吻合：「靜止」＝上一張同一位置、「照遊戲 MV 動」＝上一張 uv＋mv（mv＝上一張位置
// − 這一張位置；這裡用這一格的總位移 d，含頭部轉動，換到注視點壓縮座標要除以 slope）。靜止明顯比較吻合才當成固定在畫面上的東西、不外插。
// 只看「靜止吻合」會把移動中但紋理很淡的表面也歸零（實測大小比例從 0.49 掉到 0.21）。縮圖與 m_Flow 同在 1/8、同一座標。
// §VR-GAME-MV-GAIN（2.0.327）：d 是換算成一個串流幀的量。遊戲比串流慢時上一張縮圖是重送的舊遊戲幀（host 合成器只把它重投影到
// 新的頭部姿態）：到這一張之間，頭部轉動是一個串流幀的量（g），其餘（物體運動、頭部平移的視差）卻是一整個遊戲幀的量
// ＝(d − g)／倍數。vs_gsi＝1／min(1, 倍數)。原本拿 d 去對，「照 MV 動」的取樣點只走了一部分，有紋理的移動表面兩個假設都不吻合。
if (vs_hud > 0.5 && dot(d * vs_fsz, d * vs_fsz) > 0.25) {
    vec2 px = 1.0 / vs_fsz;
    float dStill = 0.0;
    float dMove = 0.0;
    for (int k = 0; k < 5; k++) {
        vec2 o = k == 0 ? vec2(0.0) : (k == 1 ? vec2(px.x, 0.0) : (k == 2 ? vec2(-px.x, 0.0) : (k == 3 ? vec2(0.0, px.y) : vec2(0.0, -px.y))));
        float yc = dot(texture(vs_cur, uv + o).rgb, vec3(0.299, 0.587, 0.114));
        dStill = max(dStill, abs(yc - dot(texture(vs_prev, uv + o).rgb, vec3(0.299, 0.587, 0.114))));
        dMove = max(dMove, abs(yc - dot(texture(vs_prev, uv + o + (g + (d - g) * vs_gsi) / slope).rgb, vec3(0.299, 0.587, 0.114))));
    }
    if (dStill < 0.015 && dStill * 2.0 < dMove) {
        r = vec2(0.0);
    }
}
color = vec4(r, m.z, 2.0);
)GLSL";

// §VR-FOVEA：還原注視點編碼。輸出（swapchain）是均勻取樣的座標，解碼出來的影像是壓縮過的：對每一軸解
// (1−a)·e³ + a·e = t（Cardano，再做一次牛頓法修掉 float 的誤差）。fv＝(a, cxL, cxR, cyL)、cyR＝右眼的垂直中心；
// a ≥ 0.999 時原樣回傳。
// 2026-10-10：垂直中心原本兩眼共用左眼的值。host 是每眼照自己的上下視角算中心壓縮的，而 Steam Frame 兩眼的上下視角
// 不同（cy 左 0.3978、右 0.4077）：右眼還原出來的畫面中央往上偏 (cyR−cyL)·(1−a) 個影像高度，注視點 150% 時約 0.6°，
// 只有右眼偏＝兩眼之間的垂直視差。
const char* kFovHeader = R"GLSL(
float vs_inv1(float x, float c, float a, float u0) {
    float ext = x < c ? c : 1.0 - c;
    float t = (x - c) / ext;
    if (u0 > 0.0) {
        // §VR-FOVEA-INSET：分段曲線的反解（host 的 fovea_warp_inset：|e| ≤ u0 時 t = a·e，外面線性到邊緣）
        float at = abs(t);
        float t0 = a * u0;
        float k2 = (1.0 - t0) / (1.0 - u0);
        float ae = at <= t0 ? at / a : u0 + (at - t0) / k2;
        return c + sign(t) * clamp(ae, 0.0, 1.0) * ext;
    }
    float b = 1.0 - a;
    float p = a / b;
    float q = t / b;
    float d = sqrt(q * q * 0.25 + p * p * p / 27.0);
    float u = q * 0.5 + d;
    float v = q * 0.5 - d;
    float e = sign(u) * pow(abs(u), 1.0 / 3.0) + sign(v) * pow(abs(v), 1.0 / 3.0);
    e -= (b * e * e * e + a * e - t) / (3.0 * b * e * e + a);
    return c + clamp(e, -1.0, 1.0) * ext;
}
vec2 vs_unwarp(vec2 uv, vec4 fv, float cyR, float u0) {
    if (fv.x >= 0.999) { return uv; }
    bool right = uv.x >= 0.5;
    float ex = (right ? uv.x - 0.5 : uv.x) * 2.0;
    float x = vs_inv1(ex, right ? fv.z : fv.y, fv.x, u0);
    float y = vs_inv1(uv.y, right ? cyR : fv.w, fv.x, u0);
    return vec2((right ? 0.5 : 0.0) + 0.5 * x, y);
}
)GLSL";

// §SYNTH-FOV-FOLD（2026-11-27）：m_Flow 存的是壓縮（注視點）空間的位移（kFlowBody／kExtFlowBody 都除過該格的斜率），
// 注視點曲線斜率不連續處（分段曲線內外交界）兩側同樣的移動是不同長度。合成時若直接拿雙線性內插的值、或四點裡跨過交界的
// 那幾點一起平均／挑選，交界附近的取樣位置會往回折＝畫面沿那條直線鏡像重複。kFlowToUniformBody 每張先把 m_Flow 逐格乘回
// 該格中心的斜率（均勻空間的量）寫進 m_FlowU（1/8 小圖），合成再對它做雙線性——單位一致，跨交界內插也連續。
// 斜率與 kFlowBody 同一套公式（d 均勻／d 壓縮）。第一版在合成時逐像素換算（每個取樣點算四格斜率）：頭盔上合成 4.2→11 ms，不可用。
const char* kFlowUniformHeader = R"GLSL(
vec2 vs_encSlope(vec2 c, vec4 fv, float cyr, float fu) {
    if (fv.x >= 0.999) { return vec2(1.0); }
    float ex = (c.x < 0.5 ? c.x : c.x - 0.5) * 2.0;
    float cx = c.x < 0.5 ? fv.y : fv.z;
    float cy = c.x < 0.5 ? fv.w : cyr;
    float ux = (ex - cx) / (ex < cx ? cx : 1.0 - cx);
    float uy = (c.y - cy) / (c.y < cy ? cy : 1.0 - cy);
    if (fu > 0.0) {
        float ik2 = (1.0 - fv.x * fu) / (1.0 - fu);
        return vec2(abs(ux) <= fu ? fv.x : ik2, abs(uy) <= fu ? fv.x : ik2);
    }
    float fb = 1.0 - fv.x;
    return vec2(fv.x + 3.0 * fb * ux * ux, fv.x + 3.0 * fb * uy * uy);
}
)GLSL";

const char* kFlowToUniformBody = R"GLSL(
vec4 f = texelFetch(vs_flow, ivec2(gl_FragCoord.xy), 0);
f.xy *= vs_encSlope(gl_FragCoord.xy / vec2(textureSize(vs_flow, 0)), vs_fv, vs_cyr, vs_fu);
color = f;
)GLSL";

// §PERF-1113：同 vs_inv1／vs_unwarp，多回傳「輸出座標對輸入座標的斜率」（每一軸；每眼的 0..1 對 0..1）。
// 只給 kUnwarpYuvBody 用（估一個輸出像素蓋到幾個編碼像素）；另外兩支 shader 仍用上面那一組，簽名不能動。
// 分段曲線的斜率是常數（中央段 1/a、外面 1/k2）；三次曲線是 1/(a＋3(1−a)e²)，和反解一起算出來
const char* kFovSlopeHeader = R"GLSL(
float vs_inv1s(float x, float c, float a, float u0, out float sl) {
    float ext = x < c ? c : 1.0 - c;
    float t = (x - c) / ext;
    if (u0 > 0.0) {
        float at = abs(t);
        float t0 = a * u0;
        float k2 = (1.0 - t0) / (1.0 - u0);
        bool mid = at <= t0;
        float ae = mid ? at / a : u0 + (at - t0) / k2;
        sl = mid ? 1.0 / a : 1.0 / k2;
        return c + sign(t) * clamp(ae, 0.0, 1.0) * ext;
    }
    float b = 1.0 - a;
    float p = a / b;
    float q = t / b;
    float d = sqrt(q * q * 0.25 + p * p * p / 27.0);
    float u = q * 0.5 + d;
    float v = q * 0.5 - d;
    float e = sign(u) * pow(abs(u), 1.0 / 3.0) + sign(v) * pow(abs(v), 1.0 / 3.0);
    e -= (b * e * e * e + a * e - t) / (3.0 * b * e * e + a);
    sl = 1.0 / (3.0 * b * e * e + a);
    return c + clamp(e, -1.0, 1.0) * ext;
}
vec2 vs_unwarps(vec2 uv, vec4 fv, float cyR, float u0, out vec2 sl) {
    if (fv.x >= 0.999) { sl = vec2(1.0); return uv; }
    bool right = uv.x >= 0.5;
    float ex = (right ? uv.x - 0.5 : uv.x) * 2.0;
    float sx;
    float sy;
    float x = vs_inv1s(ex, right ? fv.z : fv.y, fv.x, u0, sx);
    float y = vs_inv1s(uv.y, right ? cyR : fv.w, fv.x, u0, sy);
    sl = vec2(sx, sy);
    return vec2((right ? 0.5 : 0.0) + 0.5 * x, y);
}
)GLSL";

// §VR-UPSCALE：Catmull-Rom 放大，借硬體雙線性把 4x4 個點併成 9 次取樣（中間兩個權重同號，可合成一次雙線性）。
// vs_fsz＝vs_full 的像素尺寸。只在還原 pass 用（每眼 1152 放大到 2304 那一步）
const char* kCatromHeader = R"GLSL(
vec4 vs_catrom(vec2 uv) {
    vec2 sp = uv * vs_fsz;
    vec2 p1 = floor(sp - 0.5) + 0.5;
    vec2 f = sp - p1;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 t0 = (p1 - 1.0) / vs_fsz;
    vec2 t3 = (p1 + 2.0) / vs_fsz;
    vec2 t12 = (p1 + w2 / w12) / vs_fsz;
    vec4 r = texture(vs_full, vec2(t0.x, t0.y)) * (w0.x * w0.y)
           + texture(vs_full, vec2(t12.x, t0.y)) * (w12.x * w0.y)
           + texture(vs_full, vec2(t3.x, t0.y)) * (w3.x * w0.y)
           + texture(vs_full, vec2(t0.x, t12.y)) * (w0.x * w12.y)
           + texture(vs_full, vec2(t12.x, t12.y)) * (w12.x * w12.y)
           + texture(vs_full, vec2(t3.x, t12.y)) * (w3.x * w12.y)
           + texture(vs_full, vec2(t0.x, t3.y)) * (w0.x * w3.y)
           + texture(vs_full, vec2(t12.x, t3.y)) * (w12.x * w3.y)
           + texture(vs_full, vec2(t3.x, t3.y)) * (w3.x * w3.y);
    return clamp(r, 0.0, 1.0);
}
)GLSL";

const char* kUnwarpBody = R"GLSL(
color = vs_catrom(vs_unwarp(gl_FragCoord.xy / vs_osz, vs_fv, vs_cyr, vs_fu));
)GLSL";

// §VR-UNWARP-YUV（2026-11-10）：還原直接讀解碼出的 YUV 兩個平面，不先轉成一張 RGB 的中間圖（m_Full）。
// 11-10 和 Steam 內建串流對照：頭盔多耗約 4 W，來源是「轉 RGB → 還原成大圖 → 合成器再讀」這幾趟的記憶體頻寬；
// Steam 的合成器是用 YCbCr 取樣器直接讀解碼器的輸出（vrcompositor 的 CompositorImportDmaBuf＋SamplerYcbcrConversion）。
// 亮度用 Catmull-Rom（同 vs_catrom 的 9 次取樣，座標是亮度平面的像素），色度用雙線性（色度平面本來就是一半解析度）。
// vs_crop＝(x0, y0, 寬, 高) 亮度像素；vs_csh＝色度平面相對亮度的位移（亮度像素，libplacebo 的 plane.shift，
// 取樣位置＝(亮度座標 − shift) ÷ 比例，同 libplacebo renderer）；vs_rr＝亮度/色度的像素比；vs_ysz、vs_csz＝兩個平面
// 材質的尺寸。輸出 (Y, Cb, Cr)，之後接 libplacebo 自己的 pl_shader_decode_color＋pl_shader_color_map
// （和原本 pl_render_image 用的同一套轉換）
const char* kCatromYHeader = R"GLSL(
float vs_caty(vec2 sp) {
    vec2 p1 = floor(sp - 0.5) + 0.5;
    vec2 f = sp - p1;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 t0 = (p1 - 1.0) / vs_ysz;
    vec2 t3 = (p1 + 2.0) / vs_ysz;
    vec2 t12 = (p1 + w2 / w12) / vs_ysz;
    float r = texture(vs_y, vec2(t0.x, t0.y)).r * (w0.x * w0.y)
            + texture(vs_y, vec2(t12.x, t0.y)).r * (w12.x * w0.y)
            + texture(vs_y, vec2(t3.x, t0.y)).r * (w3.x * w0.y)
            + texture(vs_y, vec2(t0.x, t12.y)).r * (w0.x * w12.y)
            + texture(vs_y, vec2(t12.x, t12.y)).r * (w12.x * w12.y)
            + texture(vs_y, vec2(t3.x, t12.y)).r * (w3.x * w12.y)
            + texture(vs_y, vec2(t0.x, t3.y)).r * (w0.x * w3.y)
            + texture(vs_y, vec2(t12.x, t3.y)).r * (w12.x * w3.y)
            + texture(vs_y, vec2(t3.x, t3.y)).r * (w3.x * w3.y);
    return clamp(r, 0.0, 1.0);
}
)GLSL";

const char* kUnwarpYuvBody = R"GLSL(
vec2 sl;
vec2 uvn = vs_unwarps(gl_FragCoord.xy / vs_osz, vs_fv, vs_cyr, vs_fu, sl);
vec2 lp = vs_crop.xy + uvn * vs_crop.zw;
// §VR-FOVEA-LAYERS：周邊畫成解碼原尺寸（約 1:1）時 Catmull-Rom 沒有好處，改一次雙線性（vs_bil＝1）。
// 但中央區在這一層是縮小的（每個輸出像素跨 1/a≈1.9 個編碼像素）：單點雙線性會漏掉一半像素、轉頭時閃，
// 而且那一塊正好是 quad 漸層帶底下的內容（11-10 配戴：接縫明顯）→ 估出每個輸出像素的覆蓋範圍，
// 超過 1.25 個像素就取 4 個雙線性點平均（每點涵蓋 2×2，合起來約等於覆蓋範圍）。
// §PERF-1113：覆蓋範圍＝(編碼像素／輸出像素)×曲線的斜率，斜率和反解一起算出來（vs_unwarps）；原本是對右一格、
// 下一格各再反解一次取位置差，每像素多兩次 vs_unwarp，左右眼交界那一欄還會得到半張圖寬的假值。
// vs_bil＝2：CPU 已經確定整張的覆蓋範圍都不超過 1.25（見 renderUnwarpYuv），一律單點
float yy;
if (vs_bil > 1.5) {
    yy = texture(vs_y, lp / vs_ysz).r;
} else if (vs_bil > 0.5) {
    vec2 fd = vs_crop.zw / vs_osz * sl;
    if (max(fd.x, fd.y) > 1.25) {
        vec2 o = 0.25 * clamp(fd, vec2(1.0), vec2(3.0));
        yy = 0.25 * (texture(vs_y, (lp + vec2(-o.x, -o.y)) / vs_ysz).r + texture(vs_y, (lp + vec2(o.x, -o.y)) / vs_ysz).r
                   + texture(vs_y, (lp + vec2(-o.x, o.y)) / vs_ysz).r + texture(vs_y, (lp + vec2(o.x, o.y)) / vs_ysz).r);
    } else {
        yy = texture(vs_y, lp / vs_ysz).r;
    }
} else {
    yy = vs_caty(lp);
}
vec2 cc = texture(vs_uv, ((lp - vs_csh) / vs_rr) / vs_csz).rg;
color = vec4(yy, cc.x, cc.y, 1.0);
)GLSL";

// 縮到 1/8：每個輸出像素取來源 8x8 區塊的平均（4x4 個雙線性取樣點，各涵蓋 2x2）。直接雙線性縮 8 倍只看得到其中
// 4 個像素，細字與細線會隨畫面微小的移動閃爍，位移估計會把它當成物體在動。
const char* kDownBody = R"GLSL(
vec2 tsz = vec2(textureSize(vs_full, 0));
vec2 osz = vec2(textureSize(vs_ref, 0));
vec2 c = gl_FragCoord.xy / osz;
vec2 st = 1.0 / tsz;
vec3 acc = vec3(0.0);
for (int j = 0; j < 4; j++) {
    for (int i = 0; i < 4; i++) {
        acc += texture(vs_full, c + (vec2(float(i), float(j)) * 2.0 - 3.0) * st).rgb;
    }
}
color = vec4(acc / 16.0, 1.0);
)GLSL";

pl_shader_desc sampledTex(const char* name, pl_tex tex)
{
    pl_shader_desc d = {};
    d.desc.name = name;
    d.desc.type = PL_DESC_SAMPLED_TEX;
    d.binding.object = tex;
    d.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
    d.binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
    return d;
}

}  // namespace

static int readSharpenMode();  // --vr-sharpen（dev），定義在 §VR-SHARPEN 那一段

// 自己讀解碼平面（不經過 pl_render_image）的函式一進來就建一個。Vulkan 解碼的畫面要先 acquire 才能讀、讀完要 release 還給解碼器，
// pl_render_image 會自己做；少了這一步 libplacebo 會 assert（!tex_vk->held）中止整個程式。其他來源（DRM_PRIME、D3D11、
// AHardwareBuffer）沒有這兩個 callback，什麼都不做。acquire 會鎖住那張畫面、不能重入：同一條執行緒巢狀使用時只有最外層做；
// 存在期間不可以對同一張畫面呼叫 pl_render_image
XrVideo::PlaneUse::PlaneUse(XrVideo* v, pl_frame* mapped)
    : m_V(v), m_Eyes{mapped, const_cast<pl_frame*>(v->m_DualRight)}
{
    if (m_V->m_PlaneUseDepth++ > 0) {
        return;
    }
    for (int e = 0; e < 2; e++) {
        m_Held[e] = m_Eyes[e] != nullptr && m_Eyes[e]->acquire != nullptr && m_Eyes[e]->acquire(m_V->m_Vulkan->gpu, m_Eyes[e]);
    }
}

XrVideo::PlaneUse::~PlaneUse()
{
    m_V->m_PlaneUseDepth--;
    for (int e = 1; e >= 0; e--) {
        if (m_Held[e] && m_Eyes[e]->release != nullptr) {
            m_Eyes[e]->release(m_V->m_Vulkan->gpu, m_Eyes[e]);
        }
    }
}

bool XrVideo::serverMvOnly() const
{
    if (!m_Config.synthServerOnly || !m_SrvMvAgreed.load(std::memory_order_relaxed)) {
        return false;
    }
    if (!m_SrvMvNeedsHit.load(std::memory_order_relaxed)) {
        return true;  // 明確選了 server 模式：行為照舊（主機不送就只剩時間扭曲）
    }
    // §VR-SRVMV-AUTO：auto 模式改看最近新影像幀的命中率，不再靠距上次命中的時間——零星到的向量會一直重置時間，
    // 實測兩成命中時整段不補幀。停用標記期間照 §VR-SRVMV-PAUSE 立刻改自己估；還沒命中過時模式留在 Local。
    if (m_SrvMvHostOff || m_ExtMvLastHitMs == 0) {
        return false;
    }
    return m_SrvAuto.hostOnly();
}

bool XrVideo::srvAutoLocal() const
{
    return m_Config.synthServerOnly && m_SrvMvAgreed.load(std::memory_order_relaxed) &&
           m_SrvMvNeedsHit.load(std::memory_order_relaxed) && !serverMvOnly();
}

// §VR-SRVMV-AUTO：結算上一張新影像幀。呼叫時 m_CurExtMv／m_CurIsRepeat／m_ExtMvFrameIndex 還是上一張的
//（renderNewFrame 在重置它們之前呼叫），所以分類用的是「這一張最後一次查詢的結果」，一張只記一次。
// 重送標記、停用標記、RESET 不計入。自己估期間有命中時把這一張向量留成 m_SrvPrev*：切回主機的第一張
// 由 uploadServerMv 用它核對（序號相鄰時），不必只靠收包環裡還查得到上一張。
void XrVideo::settleSrvAutoSample(uint64_t nowUs)
{
    if (!m_SrvAutoPending) {
        return;
    }
    m_SrvAutoPending = false;
    if (srvAutoLocal()) {
        // 主機的向量在影像之後才送；自己估的期間沒有人等它，這一張最後一次查的時候常常還沒到。換到下一張才結算，
        // 這裡再查一次才知道主機到底有沒有送到（不查的話主機恢復正常也永遠切不回去）。用主機的期間不可以補查：
        // 那時「來不及用」就是沒有
        extMvTryLookup();
    }
    using Sample = xrsynth::HostMvAutoSwitch::Sample;
    Sample sample = Sample::Miss;
    if (m_CurIsRepeat) {
        sample = Sample::Skip;
    }
    else if (!m_CurExtMv) {
        sample = Sample::Miss;
    }
    else if (m_CurExtMv->hostOffMarker || m_CurExtMv->reset()) {
        sample = Sample::Skip;
    }
    else {
        sample = Sample::Hit;
    }
    if (sample == Sample::Hit && srvAutoLocal()) {
        const vrgamemv::Frame& f = *m_CurExtMv;
        const int gw = f.gridW, gh = f.gridH;
        const size_t cells = static_cast<size_t>(gw > 0 ? gw : 0) * static_cast<size_t>(gh > 0 ? gh : 0);
        if (f.serverAssist && f.headRotSubtracted && !f.hasDepth && gw >= 2 && gh >= 1 && f.vx.size() >= cells &&
            f.vy.size() >= cells) {
            m_SrvPrevVx.assign(f.vx.begin(), f.vx.begin() + static_cast<std::ptrdiff_t>(cells));
            m_SrvPrevVy.assign(f.vy.begin(), f.vy.begin() + static_cast<std::ptrdiff_t>(cells));
            m_SrvPrevW = gw;
            m_SrvPrevH = gh;
            m_SrvPrevUnit = (1.0f / static_cast<float>(1u << vrgamemv::kUvScaleLog2)) *
                            static_cast<float>(std::clamp<int>(f.frameStep, 1, 4));
            m_SrvPrevIndex = m_ExtMvFrameIndex;
            m_SrvPrevValid = m_HaveExtMvFrameIndex;
        }
    }
    if (!m_SrvAuto.note(sample)) {
        return;
    }
    uint32_t skipped = 0;
    if (!m_SrvAutoEv.due(nowUs, &skipped)) {
        return;
    }
    const bool toHost = m_SrvAuto.hostOnly();
    const int win = toHost && m_SrvAuto.counted() >= static_cast<uint32_t>(xrsynth::HostMvAutoSwitch::kBackWindow)
                        ? xrsynth::HostMvAutoSwitch::kBackWindow
                        : xrsynth::HostMvAutoSwitch::kWindow;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-FRUC-SRV] %s: host vectors %s (hit %d%% over last %d new frames%s) - %s",
                m_DualSeen ? "dual" : "single",  // 準時到的向量在 map 右眼之前就查到了，這裡不能看 m_DualRight
                toHost ? "stable again" : "sparse", m_SrvAuto.ratePct(win), win,
                skipped > 0 ? " (+skipped logs)" : "", toHost ? "using host vectors" : "the headset estimates motion itself");
}

// §VR-GAME-MV（M-MV2）：查這一張的外部 MV。renderNewFrame 一次、合成之前再一次（server 的 MV 是影像封包送完
// 之後才送，偶爾會晚到）。已經查到就什麼都不做。
void XrVideo::extMvTryLookup()
{
    if (!m_Config.gameMv || m_CurExtMv || m_CurIsRepeat || !m_HaveExtMvFrameIndex) {
        return;
    }
    auto& stats = vrgamemv::Ring::instance();
    m_CurExtMv = stats.lookup(m_ExtMvFrameIndex);
    const uint64_t nowMs = SDL_GetTicks64();
    if (!m_CurExtMv) {
        // 遊戲比串流慢時（例：30 fps 遊戲、72 Hz 串流），重送同一個遊戲幀的串流幀本來就沒有 MV，不算中斷；
        // 超過 kExtMvGapMs 沒有任何一張帶 MV 才重新等穩定期（M-MV2 第一次實測：單張 miss 就歸零，永遠用不上）
        if (m_ExtMvLastHitMs == 0 || nowMs - m_ExtMvLastHitMs > kExtMvGapMs) {
            m_ExtMvRun = 0;
        }
        stats.noteLookup(false);
        return;
    }
    m_ExtMvLastHitMs = nowMs;
    stats.noteLookup(true);
    if (m_CurExtMv->repeatMarker) {
        // §VR-GAMEMV-HOLD：重送標記封包（沒有 MV 平面資料）。標記代表 MV 流沒有中斷（已更新 m_ExtMvLastHitMs），
        // 不增加 m_ExtMvRun；把 m_CurExtMv 清成空，所有現有讀取 m_CurExtMv 的地方都會當成「這一張沒有 MV」。
        m_CurIsRepeat = true;
        m_CurExtMv.reset();
        return;
    }
    const auto& f = *m_CurExtMv;
    if (f.hostOffMarker != m_SrvMvHostOff) {
        m_SrvMvHostOff = f.hostOffMarker;
        // 明確選 server 模式（不等第一筆向量就只用主機的）：停用期間只有重投影
        const bool reprojectOnly = m_Config.synthServerOnly && !m_SrvMvNeedsHit.load(std::memory_order_relaxed);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FRUC-SRV] %s: host %s",
                    m_DualSeen ? "dual" : "single",  // 準時到的向量在 map 右眼之前就查到了，這裡不能看 m_DualRight
                    !f.hostOffMarker ? "motion vectors are back" :
                    reprojectOnly ? "paused its motion vectors - only head rotation is reprojected meanwhile" :
                                    "paused its motion vectors - the headset estimates motion itself");
    }
    if (f.hostOffMarker) {
        return;
    }
    m_SrvMvLostRun = 0;
    if (f.reset()) {
        m_ExtMvRun = 0;
    }
    else if (f.gridW != m_ExtMvGridW || f.gridH != m_ExtMvGridH || f.frameStep != m_ExtMvStep) {
        // 解析度／網格或 K_step 變了：重新等穩定期（§8.3）
        m_ExtMvGridW = f.gridW;
        m_ExtMvGridH = f.gridH;
        m_ExtMvStep = f.frameStep;
        m_ExtMvRun = 1;
    }
    else if (m_ExtMvRun < kExtMvWarmup) {
        m_ExtMvRun++;
    }
}

// §VR-SYNTH：兩張編碼幀之間能不能外插（F3 連續幀、F4 轉頭 < 10°）。原本寫在 synthFlow 裡，外部遊戲 MV 那條
// （§VR-GAME-MV）也要用同一道閘門，抽出來兩邊共用；d 回傳 q_prev⁻¹·q_cur（機體座標，已正規化成 w ≥ 0）。
XrVideo::PairVerdict XrVideo::synthPair(bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, float d[4])
{
    d[0] = d[1] = d[2] = 0.0f;
    d[3] = 1.0f;
    // 這裡的 pts 已經不是幀號（decoder 把它換成呈現時間）：用間隔的移動平均當一幀的長度，超過 1.6 倍就是中間掉過幀
    // §REVIEW-1104：幀間隔基準改成成員，destroy 會歸零；單次大間隔仍不上修
    // §REVIEW-1119：pts 或上一張可能是 AV_NOPTS_VALUE（INT64_MIN）。先減再判斷是有號溢位（未定義行為）。
    // m_PrevPts >= 0 且 pts 更大時，差一定落在 int64 裡。1.6 倍改成先除再比，避免 ptsDelta * 10 溢位。
    const int64_t ptsDelta = (m_PrevPts >= 0 && pts > m_PrevPts) ? pts - m_PrevPts : static_cast<int64_t>(0);
    // §REVIEW-1119：上限原本只擋移動平均的進入條件。第一次賦值，以及 (7*舊+新)/8，都還是可以超過 1e9；
    // 一旦超過，兩個條件都進不去，consecutive 也永遠是假，補幀整場停掉。pts 是 90 kHz，正常一幀遠小於這個上限。
    if (m_HavePrevMeta && ptsDelta > 0 && ptsDelta <= 1000000000) {
        if (m_NominalDelta == 0 || m_NominalDelta > 1000000000) {
            m_NominalDelta = ptsDelta;
        }
        else if (ptsDelta < m_NominalDelta * 3) {
            m_NominalDelta = (m_NominalDelta * 7 + ptsDelta) / 8;
        }
    }
    // §VR-SYNTH-GAP（2026-12-05）：原本超過 1.6 個週期就不補。只少一張（1.6～2.6 個週期）照樣補，
    // 推的距離照時間差換算（m_PairSpan；規則與 12-05 的量測見 xrsynthguard.h）
    m_PairSpan = xrsynth::pairSpan(ptsDelta, m_NominalDelta);
    m_PairPtsDelta = ptsDelta;
    const bool consecutive = m_PairSpan > 0.0f;
    if (!(hasMeta && m_HavePrevMeta && consecutive)) {
        m_PairSpan = 0.0f;
        return PairVerdict::NotConsecutive;
    }
    // d＝q_prev⁻¹·q_cur（上一張到這一張的轉動，機體座標）
    const float* a = m_PrevMeta.renderRot;
    const float* b = meta.renderRot;
    m_DbgPoseN++;  // dev：連續兩張的算圖姿態完全相同＝這一張是重送的舊遊戲幀（傾印時印比例）
    m_DbgPoseSame += std::memcmp(a, b, 4 * sizeof(float)) == 0 ? 1u : 0u;
    const float ax = -a[0], ay = -a[1], az = -a[2], aw = a[3];
    d[0] = aw * b[0] + ax * b[3] + ay * b[2] - az * b[1];
    d[1] = aw * b[1] - ax * b[2] + ay * b[3] + az * b[0];
    d[2] = aw * b[2] + ax * b[1] - ay * b[0] + az * b[3];
    d[3] = aw * b[3] - ax * b[0] - ay * b[1] - az * b[2];
    if (d[3] < 0.0f) {
        d[0] = -d[0]; d[1] = -d[1]; d[2] = -d[2]; d[3] = -d[3];
    }
    // 兩張之間轉不到 10°（快速甩頭時小角度近似誤差變大，人眼在掃視時也對中間格不敏感）
    return d[3] > 0.9962f ? PairVerdict::Ok : PairVerdict::HeadTurn;
}

// §VR-SYNTH-TEMPORAL：未過濾的位移場兩張（這一張／上一張輪流，索引同 m_Small），尺寸與格式跟 m_Flow 一樣。
// 參數沒變就原樣留著（pl_tex_recreate 會把內容作廢，上一張那一份還要讀，見 §SYNTH-PREV-KEEP）。
bool XrVideo::ensureFlowRaw()
{
    if (m_Flow == nullptr || m_Vulkan == nullptr) {
        return false;
    }
    bool ok = true;
    for (pl_tex& t : m_FlowRaw) {
        if (t != nullptr && t->params.w == m_Flow->params.w && t->params.h == m_Flow->params.h &&
            t->params.format == m_Flow->params.format) {
            continue;
        }
        pl_tex_params tp = {};
        tp.w = m_Flow->params.w;
        tp.h = m_Flow->params.h;
        tp.format = m_Flow->params.format;
        tp.sampleable = true;
        tp.renderable = true;
        m_RawValid = false;
        ok = pl_tex_recreate(m_Vulkan->gpu, &t, &tp) && ok;
    }
    return ok;
}

// §VR-SYNTH：估「扣掉頭部轉動之後」的位移場（m_Small／m_Mid 的這一張對上一張 → m_Flow）。renderSynth 與分塊版
// （renderTilesSynth）共用；fv／fvCyR／fvU0 是縮圖所在影像的注視點參數（分塊的上排沒有變形：a＝1、u0＝0）。
// grayThumbs＝縮圖是灰階（三個通道同值；分塊版才是），比對時直接讀一個通道（kFlowHeaderGray）。
// 回傳 true＝m_Flow 可以用。
bool XrVideo::synthFlow(bool smallOk, bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, float fv[4], float fvCyR, float fvU0,
                        bool grayThumbs)
{
    const int cur = m_SmallCur, prev = cur ^ 1;
    if (m_PrevThumbsGray != grayThumbs) {
        // 分塊↔不分塊剛切換：上一張的縮圖是另一種（彩色對灰階），只讀一個通道會比錯 → 這一張不估位移
        m_PrevThumbsGray = grayThumbs;
        m_HavePrevSmall = false;
    }
    // 位移：要有上一張、兩張的算圖姿態、而且是連續的兩幀（掉過幀就不合成），轉動也不能太大。
    // 這道閘門和外部 MV 那條共用（synthPair），兩邊的退回條件才會完全一致
    m_FlowExternal = false;
    m_LastExtMvValid = false;  // §VR-GAMEMV-HOLD：進入區塊比對（或退回）即清掉上一筆外部 MV 有效狀態
    m_ExtMvHoldCount = 0;
    bool flowOk = false;
    float d[4];
    if (smallOk && m_HavePrevSmall && synthPair(hasMeta, meta, pts, d) == PairVerdict::Ok) {
        // 閘門過了：d＝q_prev⁻¹·q_cur（synthPair 算的），下面把頭部轉動換成整張影像的位移
        const float tanW = std::max(0.5f, m_FovTanW.load(std::memory_order_relaxed));
        const float tanH = std::max(0.5f, m_FovTanH.load(std::memory_order_relaxed));
        // 頭部轉動造成的整張影像位移（小角度近似）：ω＝2·d.xyz（弧度，機體座標）。往左轉（ω.y > 0）景物往右移、
        // 抬頭（ω.x > 0）景物往下移；mv 的定義是「上一張的位置 − 現在的位置」，所以取負號。一隻眼佔 UV 寬度的一半。
        float wvec[3] = {2.0f * d[0], 2.0f * d[1], 2.0f * d[2]};
        float tvec[2] = {tanW, tanH};
        // 兩層：1/16 尺寸半徑 6（起點 0）→ 1/8 尺寸半徑 3（起點＝粗層的結果）。vs_init 一定要綁一張材質：
        // 粗層不用它（vs_p.y＝0），綁 m_Flow（這個 pass 不寫它）
        auto runFlow = [&](pl_tex curT, pl_tex prevT, pl_tex initT, pl_tex target, float radius, float useInit, float rawOut) {
            float pvec[3] = {radius, useInit, rawOut};
            pl_shader shf = pl_dispatch_begin(m_Dp);
            pl_shader_desc fd[3] = {sampledTex("vs_cur", curT), sampledTex("vs_prev", prevT), sampledTex("vs_init", initT)};
            pl_shader_var gv[6] = {};
            gv[0].var = pl_var_vec3("vs_w");
            gv[0].data = wvec;
            gv[0].dynamic = true;
            gv[3].var = pl_var_vec2("vs_tan");
            gv[3].data = tvec;
            gv[3].dynamic = true;
            gv[1].var = pl_var_vec4("vs_fv");
            gv[1].data = fv;
            gv[1].dynamic = true;
            gv[2].var = pl_var_vec3("vs_p");  // (搜尋半徑, 用不用起點, §VR-SYNTH-TEMPORAL：輸出未過濾的格式)
            gv[2].data = pvec;
            gv[2].dynamic = true;
            gv[4].var = pl_var_float("vs_cyr");
            gv[4].data = &fvCyR;
            gv[4].dynamic = true;
            gv[5].var = pl_var_float("vs_fu");  // §VR-FOVEA-INSET
            gv[5].data = &fvU0;
            gv[5].dynamic = true;
            pl_custom_shader cs = {};
            cs.description = "viple vr synth flow";
            cs.header = grayThumbs ? kFlowHeaderGray : kFlowHeader;
            cs.body = kFlowBody;
            cs.input = PL_SHADER_SIG_NONE;
            cs.output = PL_SHADER_SIG_COLOR;
            cs.descriptors = fd;
            cs.num_descriptors = 3;
            cs.variables = gv;
            cs.num_variables = 6;
            if (!pl_shader_custom(shf, &cs)) {
                pl_dispatch_abort(m_Dp, &shf);
                return false;
            }
            pl_dispatch_params dpar = {};
            dpar.shader = &shf;
            dpar.target = target;
            return pl_dispatch_finish(m_Dp, &dpar);
        };
        // §VR-SYNTH-TEMPORAL＋§VR-SYNTH-CLEAN（2026-12-05）：細的一層先寫進「未過濾」的那一張（m_FlowRaw[cur]），再和上一張
        // 估的（m_FlowRaw[prev]）核對、清掉孤立的配錯，結果才寫進 m_Flow——後面的合成、傾印都照舊讀 m_Flow。
        // m_FlowRaw 建不起來就照原本的做法直接寫 m_Flow（不過濾）。
        const bool rawOk = ensureFlowRaw();
        // 上一張估的能不能拿來核對：要是「這一組的上一張影像」估出來的（中間沒有跳過、沒有改走外部向量），兩組跨的時間
        // 不同（少一張的那一組）就換算
        float tpv[2] = {0.0f, 1.0f};
        if (rawOk) {
            tpv[1] = xrsynth::temporalScale(m_RawValid && m_RawIdx == prev, m_RawPts, m_PrevPts, m_RawSpanPts, m_PairPtsDelta);
            tpv[0] = tpv[1] > 0.0f ? 1.0f : 0.0f;
        }
        auto runFilter = [&]() {
            pl_shader shf = pl_dispatch_begin(m_Dp);
            pl_shader_desc fd[2] = {sampledTex("vs_raw", m_FlowRaw[cur]), sampledTex("vs_praw", m_FlowRaw[prev])};
            pl_shader_var fvv[1] = {};
            fvv[0].var = pl_var_vec2("vs_tp");
            fvv[0].data = tpv;
            fvv[0].dynamic = true;
            pl_custom_shader cs = {};
            cs.description = "viple vr synth flow filter";
            cs.body = kFlowFilterBody;
            cs.input = PL_SHADER_SIG_NONE;
            cs.output = PL_SHADER_SIG_COLOR;
            cs.descriptors = fd;
            cs.num_descriptors = 2;
            cs.variables = fvv;
            cs.num_variables = 1;
            if (!pl_shader_custom(shf, &cs)) {
                pl_dispatch_abort(m_Dp, &shf);
                return false;
            }
            pl_dispatch_params dpar = {};
            dpar.shader = &shf;
            dpar.target = m_Flow;
            return pl_dispatch_finish(m_Dp, &dpar);
        };
        if (rawOk) {
            pl_tex_invalidate(m_Vulkan->gpu, m_FlowRaw[cur]);  // 整張重寫，舊內容不必載入（同 §SYNTH-PREV-KEEP）
        }
        m_RawValid = m_RawValid && m_RawIdx == prev;  // cur 那一張要被覆寫了
        flowOk = runFlow(m_Mid[cur], m_Mid[prev], m_Flow, m_FlowC, 6.0f, 0.0f, 0.0f) &&
                 (rawOk ? (runFlow(m_Small[cur], m_Small[prev], m_FlowC, m_FlowRaw[cur], 3.0f, 1.0f, 1.0f) && runFilter())
                        : runFlow(m_Small[cur], m_Small[prev], m_FlowC, m_Flow, 3.0f, 1.0f, 0.0f));
        if (flowOk && rawOk) {
            // 這一張估的留給下一張核對
            m_RawValid = true;
            m_RawIdx = cur;
            m_RawPts = pts;
            m_RawSpanPts = m_PairPtsDelta;
            m_SynthTemporal.fetch_add(tpv[0] > 0.5f ? 1u : 0u, std::memory_order_relaxed);
        }
        else {
            m_RawValid = false;
        }
        if (!flowOk) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SYNTH] flow pass failed - frame synthesis off for this session");
            // §REVIEW-1119：和 takeStatsDeferred 的讀用同一把鎖，避免資料競爭。只在這條失敗路徑拿。
            {
                std::lock_guard<std::mutex> lk(m_StatsMutex);
                m_SynthFailed = true;
            }
        }
        else if (m_PairSpan > 1.0f && tpv[0] < 0.5f) {
            // §VR-SYNTH-GAP：跨兩個週期的位移場配錯比較多（快速轉頭時尤其，離線模型裡錯的像素比重複顯示還多），
            // 要有上一張的可以核對才拿來補；沒有就照原本的規則這一張不補。位移場照樣估了、留著（下一張核對用）
            m_SynthGapUnchecked.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    return flowOk;
}

// §VR-GAME-MV（M-MV2）：合成那一格要用的位移場。先試外部遊戲 MV，任何一項不成立就原封不動走原本的 synthFlow。
// 閘門＝§5.3 F1～F4 ＋ §8.3 的 30 張穩定期：
//   F1 沒資料（沒協商／掉包）→ synthFlow
//   F2 RESET → 這一幀完全不外插（連 synthFlow 也不跑；切鏡頭時兩張畫面無關）
//   F3/F4 兩張不連續、轉頭超過 10° → 和 synthFlow 的閘門相同，這一格一定也不會合成，直接跳過（不重複更新幀間隔基準）
//   §8.3 穩定期未滿 → synthFlow
//   上傳／shader 失敗 → synthFlow（並在 log 裡分開計數）
bool XrVideo::synthFlowForFrame(bool smallOk, bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, float fv[4],
                                float fvCyR, float fvU0, bool grayThumbs)
{
    m_LastExtMvValid = false;  // §VR-GAMEMV-HOLD：預設先清掉，只有本幀外部 MV 確定被採用（且非分塊）才在尾端設為有效
    m_ExtMvHoldCount = 0;
    if (!m_Config.gameMv) {
        return synthFlow(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, grayThumbs);
    }
    auto& stats = vrgamemv::Ring::instance();
    // 合成之前再查一次：server 的 T_MV 是這一幀的影像封包送完之後才送（§8.2），可能比 renderNewFrame 那次查詢晚到
    extMvTryLookup();
    if (m_ExtMvFailed) {
        // 這個 session 已經確定用不了（格式／上傳／shader 失敗過，失敗當下已印過警告）：不再每幀重試
        if (serverMvOnly()) {
            return false;
        }
        return synthFlow(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, grayThumbs);
    }
    if (!m_CurExtMv) {
        stats.noteFallback(vrgamemv::Fallback::NoData);
        if (serverMvOnly()) {
            return false;
        }
        return synthFlow(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, grayThumbs);
    }
    if (m_CurExtMv->hostOffMarker) {
        stats.noteFallback(vrgamemv::Fallback::NoData);
        if (serverMvOnly()) {
            m_PrevThumbsGray = grayThumbs;
            return false;
        }
        return synthFlow(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, grayThumbs);
    }
    if (m_CurExtMv->reset()) {
        stats.noteFallback(vrgamemv::Fallback::Reset);
        m_PrevThumbsGray = grayThumbs;
        return false;
    }
    // §VR-SRVMV-AUTO：自己估的期間不採用零星到的主機向量（tryFastServerMv 已退回，這裡不走外部 MV 路線；
    // 停用標記與 RESET 在上面先處理，不受影響）。改走頭盔區塊比對，縮圖由 renderSynth／renderTilesSynth 已畫好這一張的。
    if (srvAutoLocal() && m_CurExtMv->serverAssist) {
        stats.noteFallback(vrgamemv::Fallback::NoData);
        return synthFlow(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, grayThumbs);
    }
    if (!m_CurExtMv->serverAssist && m_ExtMvRun < kExtMvWarmup) {
        stats.noteFallback(vrgamemv::Fallback::Warmup);
        if (serverMvOnly()) {
            return false;
        }
        return synthFlow(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, grayThumbs);
    }
    float d[4];
    const PairVerdict pv = synthPair(hasMeta, meta, pts, d);
    if (pv != PairVerdict::Ok) {
        stats.noteFallback(pv == PairVerdict::HeadTurn ? vrgamemv::Fallback::HeadTurn : vrgamemv::Fallback::Cadence);
        m_PrevThumbsGray = grayThumbs;
        return false;
    }
    if (!xrsynth::gapUsableForVectors(m_PairSpan, !m_CurExtMv->headRotSubtracted)) {
        // §VR-SYNTH-GAP：遊戲給的向量沒有扣頭部轉動，下面要用 d 扣。d 是 client 手上這兩張之間的轉動——中間少一張時
        // 跨兩個週期，向量卻只有主機相鄰兩張的量：會多扣一個週期的轉動，轉頭時整張被推歪。照原本的規則這一張不補
        stats.noteFallback(vrgamemv::Fallback::Cadence);
        m_PairSpan = 0.0f;
        m_PrevThumbsGray = grayThumbs;
        return false;
    }
    vrgamemv::Fallback fail = vrgamemv::Fallback::Upload;
    m_ExtHudGuard = !grayThumbs && !m_CurExtMv->serverAssist;
    if (!extFlowToTexture(d, fv, fvCyR, fvU0, &fail)) {
        stats.noteFallback(fail);
        if (serverMvOnly()) {
            return false;
        }
        return synthFlow(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, grayThumbs);
    }
    stats.noteAdopted();
    std::memcpy(m_LastExtD, d, sizeof(m_LastExtD));  // dev 同幀 A/B 重跑用
    m_PrevThumbsGray = grayThumbs;
    m_FlowExternal = true;  // dump 的 log 用；synthFlow 自己會把它清成 false
    if (!grayThumbs) {
        // §VR-GAMEMV-HOLD：記下這一張已採用外部 MV 的新遊戲幀狀態，供緊接的重送幀續推
        m_LastExtMvValid = true;
        m_LastExtMvGain = m_CurExtMv->gain;
        m_LastExtMvChainIndex = m_ExtMvFrameIndex;
        std::memcpy(m_LastExtMvRot, meta.renderRot, sizeof(m_LastExtMvRot));
        m_ExtMvHoldCount = 0;
    }
    return true;
}

bool XrVideo::uploadServerMv(const vrgamemv::Frame& f, const float d[4], const float centre[4], int refW, bool* noRef)
{
    if (noRef != nullptr) {
        *noRef = false;
    }
    if (m_ExtMvFailed || m_Vulkan == nullptr || m_Vulkan->gpu == nullptr) {
        return false;
    }
    const int gw = f.gridW;
    const int gh = f.gridH;
    if (gw < 2 || gh < 1 || f.vx.size() < static_cast<size_t>(gw) * static_cast<size_t>(gh) ||
        f.vy.size() < static_cast<size_t>(gw) * static_cast<size_t>(gh)) {
        return false;
    }
    pl_gpu g = m_Vulkan->gpu;
    const auto caps = static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
    pl_fmt fmt = pl_find_fmt(g, PL_FMT_FLOAT, 2, 16, 16, caps);
    pl_tex_params tp = {};
    tp.w = gw;
    tp.h = gh;
    tp.format = fmt;
    tp.sampleable = true;
    tp.host_writable = true;
    if (fmt == nullptr) {
        // 格式不成立：照原本失敗處理
        m_ExtMvFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FRUC-SRV] RG16F MV texture (%dx%d) unavailable", gw, gh);
        vrgamemv::Ring::instance().noteUpload(false);
        return false;
    }
    const size_t cells = static_cast<size_t>(gw) * static_cast<size_t>(gh);
    m_SrvMvStage.resize(cells * 2);
    const float scale = (1.0f / static_cast<float>(1u << vrgamemv::kUvScaleLog2)) *
                        static_cast<float>(std::clamp<int>(f.frameStep, 1, 4));
    // §VR-SYNTH-TEMPORAL（2026-12-05）：主機的向量也是區塊比對估的，配錯的樣子和頭盔自己估的一樣（物體移開後露出來的
    // 背景、重複的圖樣）。和上一張收到的那一份核對（規則同 kFlowFilterBody，見 xrsynthguard.h），不一致的格當成 0。
    // 只在「上一份就是上一張影像的」而且兩張影像相鄰時核對（頭部轉動 d 才對得上）；其餘情況照舊全部採用。
    // 在 CPU 做：只有非零的格要算（通常幾個百分點），1/8 網格一張不到 0.2 ms。
    // §VR-SYNTH-SRVREF（2026-12-05 晚）：參考的那一份＝主機前一張（序號少 1）的向量。手上留著的不是它（上一張被略過、
    // 被蓋掉、向量晚到）就到收包的環裡查；都沒有就不補這一張（規則與量測見 xrsynthguard.h）。原本這幾種情況是不核對、
    // 整份照推，配錯的格（球網這類重複的圖樣）在那一格被推碎。
    bool check = false;
    uint32_t dropped = 0;
    const bool cachedUsable = xrsynth::srvCachedUsable(m_HaveExtMvFrameIndex, m_ExtMvFrameIndex, m_SrvPrevValid, m_SrvPrevIndex,
                                                       m_SrvPrevW == gw && m_SrvPrevH == gh && m_SrvPrevVx.size() >= cells &&
                                                           m_SrvPrevVy.size() >= cells);
    std::shared_ptr<const vrgamemv::Frame> ringPrev;
    if (!cachedUsable && d != nullptr && centre != nullptr && m_HaveExtMvFrameIndex && m_ExtMvFrameIndex != 0u && m_PairSpan > 0.0f) {
        ringPrev = vrgamemv::Ring::instance().lookup(m_ExtMvFrameIndex - 1u);
        if (ringPrev && (ringPrev->repeatMarker || ringPrev->hostOffMarker || !ringPrev->serverAssist || !ringPrev->headRotSubtracted ||
                         ringPrev->reset() || ringPrev->gridW != gw || ringPrev->gridH != gh || ringPrev->vx.size() < cells ||
                         ringPrev->vy.size() < cells)) {
            ringPrev.reset();
        }
    }
    const xrsynth::SrvPlan plan = (d != nullptr && centre != nullptr) ? xrsynth::srvPlan(m_PairSpan, cachedUsable, ringPrev != nullptr)
                                                                      : xrsynth::SrvPlan{};
    if (plan.extrapolate) {
        xrsynth::MvGrid cg;
        cg.vx = f.vx.data();
        cg.vy = f.vy.data();
        cg.w = gw;
        cg.h = gh;
        cg.unit = scale;
        xrsynth::MvGrid pg = cg;
        if (plan.ref == xrsynth::SrvRef::Cached) {
            pg.vx = m_SrvPrevVx.data();
            pg.vy = m_SrvPrevVy.data();
            pg.unit = m_SrvPrevUnit;
        }
        else {
            pg.vx = ringPrev->vx.data();
            pg.vy = ringPrev->vy.data();
            pg.unit = (1.0f / static_cast<float>(1u << vrgamemv::kUvScaleLog2)) *
                      static_cast<float>(std::clamp<int>(ringPrev->frameStep, 1, 4));
            m_SrvRingRef.fetch_add(1, std::memory_order_relaxed);
        }
        xrsynth::HeadTurn turn;
        turn.w[0] = 2.0f * d[0] * plan.turnScale;
        turn.w[1] = 2.0f * d[1] * plan.turnScale;
        turn.w[2] = 2.0f * d[2] * plan.turnScale;
        turn.tanW = std::max(0.5f, m_FovTanW.load(std::memory_order_relaxed));
        turn.tanH = std::max(0.5f, m_FovTanH.load(std::memory_order_relaxed));
        turn.cx[0] = centre[0];
        turn.cx[1] = centre[1];
        turn.cy[0] = centre[2];
        turn.cy[1] = centre[3];
        // 容許差：1/8 網格的 1 格（和頭盔自己估的那一條相同）；主機給 1/16 網格時就是半格
        const float tol = refW > 0 ? std::clamp(static_cast<float>(gw) / static_cast<float>(refW), 0.5f, 1.0f) : 1.0f;
        dropped = static_cast<uint32_t>(xrsynth::temporalDropMask(cg, pg, turn, 1.0f, tol, m_SrvDrop));
        check = m_SrvDrop.size() >= cells;
        if (check) {
            m_SynthTemporal.fetch_add(1, std::memory_order_relaxed);
            m_SrvTemporalDrop.fetch_add(dropped, std::memory_order_relaxed);
        }
    }
    // 這一份（未過濾）留給下一張核對
    m_SrvPrevVx.assign(f.vx.begin(), f.vx.begin() + static_cast<std::ptrdiff_t>(cells));
    m_SrvPrevVy.assign(f.vy.begin(), f.vy.begin() + static_cast<std::ptrdiff_t>(cells));
    m_SrvPrevW = gw;
    m_SrvPrevH = gh;
    m_SrvPrevUnit = scale;
    m_SrvPrevIndex = m_ExtMvFrameIndex;
    m_SrvPrevValid = m_HaveExtMvFrameIndex;
    if (!check) {
        // §VR-SYNTH-SRVREF：沒有核對過的向量不拿來補。這一份已經留給下一張核對；貼圖不必上傳。
        // 貼圖（與 m_SrvTexValid）留在這裡不動：下一張說不定要沿用裡面上一份核對過的向量。
        m_SrvNoRef.fetch_add(1, std::memory_order_relaxed);
        if (noRef != nullptr) {
            *noRef = true;
        }
        return false;
    }
    // 真的要上傳這一張了才作廢舊貼圖並重建（失敗時旗標保持 false）。只把旗標留著不夠：網格尺寸改變時
    // pl_tex_recreate 會把舊內容作廢，所以重建也必須在「noRef 返回」之後，不可以提前做。
    m_SrvTexValid = false;
    if (!pl_tex_recreate(g, &m_SrvMvTex, &tp)) {
        m_ExtMvFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FRUC-SRV] RG16F MV texture (%dx%d) unavailable", gw, gh);
        vrgamemv::Ring::instance().noteUpload(false);
        return false;
    }
    for (size_t i = 0; i < cells; ++i) {
        const int16_t vx = f.vx[i];
        const int16_t vy = f.vy[i];
        if ((vx == 0 && vy == 0) || (check && m_SrvDrop[i] != 0)) {
            m_SrvMvStage[i * 2 + 0] = 0;
            m_SrvMvStage[i * 2 + 1] = 0;
        } else {
            m_SrvMvStage[i * 2 + 0] = vrgamemv::floatToHalf(static_cast<float>(vx) * scale);
            m_SrvMvStage[i * 2 + 1] = vrgamemv::floatToHalf(static_cast<float>(vy) * scale);
        }
    }
    pl_tex_transfer_params xfer = {};
    xfer.tex = m_SrvMvTex;
    xfer.ptr = m_SrvMvStage.data();
    xfer.row_pitch = static_cast<size_t>(gw) * 2u * sizeof(uint16_t);
    const bool upOk = pl_tex_upload(g, &xfer);
    vrgamemv::Ring::instance().noteUpload(upOk);
    if (!upOk) {
        m_ExtMvFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FRUC-SRV] RG16F MV upload failed (%dx%d)", gw, gh);
        return false;
    }
    m_SrvTexValid = m_HaveExtMvFrameIndex;
    m_SrvTexIndex = m_ExtMvFrameIndex;
    return true;
}

bool XrVideo::tryFastServerMv(bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, bool grayThumbs, bool* skipLocal,
                              const float centre[4], int refW)
{
    *skipLocal = false;
    if (!m_Config.gameMv || !m_Config.dumpPath.isEmpty()) {
        return false;
    }
    extMvTryLookup();
    auto& stats = vrgamemv::Ring::instance();
    if (m_ExtMvFailed) {
        if (serverMvOnly()) {
            *skipLocal = true;
        }
        return false;
    }
    if (!m_CurExtMv) {
        if (serverMvOnly()) {
            // §VR-MV-WAIT：等過了還是沒到 → 沿用前一兩張的（假設速度沒變；頭部轉動主機已經扣掉，不受影響）。
            // 重複同一張在快速移動時看得出來，推的量差一點看不太出來
            float dr[4];
            const bool reuseBase = xrsynth::srvReuseUsable(timelineOn(), m_SrvTexValid, m_HaveExtMvFrameIndex, m_ExtMvFrameIndex,
                                                           m_SrvTexIndex, m_CurIsRepeat, m_SrvMvHostOff, true);
            if (reuseBase && xrsynth::srvReuseUsable(timelineOn(), m_SrvTexValid, m_HaveExtMvFrameIndex, m_ExtMvFrameIndex,
                                                     m_SrvTexIndex, m_CurIsRepeat, m_SrvMvHostOff,
                                                     synthPair(hasMeta, meta, pts, dr) == PairVerdict::Ok)) {
                stats.noteFallback(vrgamemv::Fallback::NoData);
                m_MvReuse.fetch_add(1, std::memory_order_relaxed);
                m_PrevThumbsGray = grayThumbs;
                m_FlowExternal = true;
                return true;
            }
            if (!m_CurIsRepeat) {
                stats.noteFallback(vrgamemv::Fallback::NoData);
            }
            *skipLocal = true;
        }
        else if (m_ExtMvLastHitMs != 0 && !m_SrvMvHostOff && ++m_SrvMvLostRun == 30) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-FRUC-SRV] %s: no host vectors for %llu ms - the headset estimates motion itself until they return",
                        m_DualRight != nullptr ? "dual" : "single",
                        static_cast<unsigned long long>(SDL_GetTicks64() - m_ExtMvLastHitMs));
        }
        return false;
    }
    if (m_CurExtMv->hostOffMarker) {
        stats.noteFallback(vrgamemv::Fallback::NoData);
        if (serverMvOnly()) {
            *skipLocal = true;
        }
        return false;
    }
    // §VR-SRVMV-AUTO：自己估的期間零星到的主機向量一律不拿來用。直接退回（*skipLocal 維持 false）讓後面的
    // synthFlowForFrame 走頭盔區塊比對：不走下面的 RESET／配對／uploadServerMv(xrsynth::srvPlan noRef) 分支，
    // 那些分支會設 *skipLocal，畫面就會斷一格——而且縮圖不畫的話下一張自己估也沒了上一張可比（見 synthFlow）。
    // synthFlowForFrame 同步擋下 serverAssist 向量的外部 MV 採用，命中率仍由 settleSrvAutoSample 繼續統計。
    if (srvAutoLocal()) {
        return false;
    }
    if (!m_CurExtMv->serverAssist || !m_CurExtMv->headRotSubtracted || m_CurExtMv->hasDepth) {
        return false;
    }
    if (m_CurExtMv->reset()) {
        stats.noteFallback(vrgamemv::Fallback::Reset);
        *skipLocal = true;
        return false;
    }
    float d[4];
    const PairVerdict pv = synthPair(hasMeta, meta, pts, d);
    if (pv != PairVerdict::Ok) {
        stats.noteFallback(pv == PairVerdict::HeadTurn ? vrgamemv::Fallback::HeadTurn : vrgamemv::Fallback::Cadence);
        *skipLocal = true;
        return false;
    }
    bool noRef = false;
    if (!uploadServerMv(*m_CurExtMv, d, centre, refW, &noRef)) {
        if (noRef) {
            // §VR-SYNTH-SRVREF：這一份沒有主機前一張的向量可以核對。貼圖裡若還留著前一兩張核對過的向量
            // （中間缺一份時是第 n−1 張），而且時間軸開著、這一張與上一張的配對成立（synthPair 已經 Ok），
            // 就沿用那一份（速度相近的假設），不要整張不補：不補會停一格再跳兩格，下一張自己的向量到了
            // 卻又沒有第 n 份可以核對。新到的這一份已經留給下一張核對（uploadServerMv 存好了）；m_PairSpan
            // 保留這一組的值（位移場仍是主機相鄰兩張之間的量，extrapolateK 的 perHostFrame 要為真）。
            if (xrsynth::srvReuseUsable(timelineOn(), m_SrvTexValid, m_HaveExtMvFrameIndex, m_ExtMvFrameIndex, m_SrvTexIndex,
                                        m_CurIsRepeat, m_SrvMvHostOff, true)) {
                stats.noteFallback(vrgamemv::Fallback::Cadence);
                m_MvReuse.fetch_add(1, std::memory_order_relaxed);
                m_PrevThumbsGray = grayThumbs;
                m_FlowExternal = true;
                return true;
            }
            // 沒有可以沿用的 → 這一張不補（那一格重複顯示真的影像）。
            // 不退回頭盔自己估：那一條在這種時候同樣沒有上一張可以比（縮圖只在沒有主機向量的張才畫）
            stats.noteFallback(vrgamemv::Fallback::Cadence);
            m_PairSpan = 0.0f;
            m_PrevThumbsGray = grayThumbs;
            *skipLocal = true;
            return false;
        }
        stats.noteFallback(vrgamemv::Fallback::Upload);
        if (serverMvOnly()) {
            *skipLocal = true;
        }
        return false;
    }
    stats.noteAdopted();
    stats.noteShader(true);
    m_PrevThumbsGray = grayThumbs;
    m_FlowExternal = true;
    return true;
}

// 把這一張的外部 MV 上傳成 RGBA16F 小貼圖（x/y＝SBS UV 位移、z＝逆深度、w＝1），再跑 kExtFlowBody 寫 m_Flow。
// 網格是伺服器给的 1/16（例：每眼 1436 算圖時 180×90），上傳量約 260 KB；貼圖重建後立刻整張覆寫，不需要保留舊內容。
bool XrVideo::extFlowToTexture(const float d[4], const float fv[4], float fvCyR, float fvU0, vrgamemv::Fallback* fail, int devRerun)
{
    *fail = vrgamemv::Fallback::Upload;
    if (m_ExtMvFailed || !m_CurExtMv || m_Flow == nullptr || m_Dp == nullptr) {
        return false;
    }
    const vrgamemv::Frame& f = *m_CurExtMv;
    const int gw = f.gridW;
    const int gh = f.gridH;
    if (gw < 2 || gh < 1) {
        return false;
    }
    pl_gpu g = m_Vulkan->gpu;
    const auto caps = static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
    pl_fmt fmt = pl_find_fmt(g, PL_FMT_FLOAT, 4, 16, 16, caps);
    pl_tex_params tp = {};
    tp.w = gw;
    tp.h = gh;
    tp.format = fmt;
    tp.sampleable = true;
    tp.host_writable = true;
    if (fmt == nullptr || !pl_tex_recreate(g, &m_ExtMvTex, &tp)) {
        // 格式或配置不成立：這個 session 不再試（區塊比對照舊）
        m_ExtMvFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-GAMEMV] external MV texture (%dx%d) unavailable - staying on synthFlow", gw, gh);
        vrgamemv::Ring::instance().noteUpload(false);
        return false;
    }
    const size_t cells = static_cast<size_t>(gw) * static_cast<size_t>(gh);
    m_ExtMvStage.resize(cells * 4);
    constexpr float kInvUv = 1.0f / static_cast<float>(1u << vrgamemv::kUvScaleLog2);
    constexpr float kDepthMax = static_cast<float>((1u << vrgamemv::kDepthBits) - 1u);
    for (size_t i = 0; i < cells; i++) {
        m_ExtMvStage[i * 4 + 0] = vrgamemv::floatToHalf(static_cast<float>(f.vx[i]) * kInvUv);
        m_ExtMvStage[i * 4 + 1] = vrgamemv::floatToHalf(static_cast<float>(f.vy[i]) * kInvUv);
        float z = 0.0f;
        if (f.hasDepth) {
            // 深度是 round(sqrt(逆深度)·63)，這裡還原成正規化逆深度；沒有深度時留 0（M-MV3 才用得到）
            const float q = static_cast<float>(f.depth[i]) / kDepthMax;
            z = q * q;
        }
        m_ExtMvStage[i * 4 + 2] = vrgamemv::floatToHalf(z);
        m_ExtMvStage[i * 4 + 3] = vrgamemv::floatToHalf(1.0f);
    }
    pl_tex_transfer_params xfer = {};
    xfer.tex = m_ExtMvTex;
    xfer.ptr = m_ExtMvStage.data();
    xfer.row_pitch = static_cast<size_t>(gw) * 4u * sizeof(uint16_t);
    const bool upOk = pl_tex_upload(g, &xfer);
    if (devRerun == 0) {
        vrgamemv::Ring::instance().noteUpload(upOk);
    }
    if (!upOk) {
        m_ExtMvFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-GAMEMV] external MV upload failed (%dx%d) - staying on synthFlow", gw, gh);
        return false;
    }

    const float tanW = std::max(0.5f, m_FovTanW.load(std::memory_order_relaxed));
    const float tanH = std::max(0.5f, m_FovTanH.load(std::memory_order_relaxed));
    // §VR-GAME-MV-GAIN（2.0.327）：server 把換算倍數（串流幀週期／遊戲幀週期）一起送來（f.gain；舊 server 送 0＝未知）。
    // 頭部轉動的扣除量**不乘**倍數：重送舊遊戲幀的那幾張，host 的合成器已經把畫面重投影到新的姿態、封包裡的算圖姿態也跟著更新
    // （實測連續兩張姿態相同的只有 53/7256），d 本來就是一個串流幀的轉動，和換算過的位移同一個時間基準。
    // 2.0.325 曾假設重送幀的姿態不變而把轉動乘上倍數——錯的，殘差沒有變小。模擬轉頭時剩下的每幀 10～40 px 是頭部平移
    // （sine 動作含左右 5 cm）在近景上的視差，屬於 §8.4 相機位移重建。倍數目前只給 F6 用（見 kExtFlowBody）。
    const float gs = (f.gain > 0.0f && f.gain < 1.0f) ? std::max(f.gain, 0.1f) : 1.0f;
    float gsi = 1.0f / gs;
    if (!m_Config.dumpPath.isEmpty() && devRerun == 0) {
        // dev（--xr-dump-frame）：這一張的遊戲 MV 平均（左眼，SBS UV）、頭轉扣除量（畫面中心）與倍數，傾印那一張時印出來，
        // 離線和 -prev8／-cur8 兩張縮圖量到的實際位移比對（三者的比例與符號）
        double sx = 0.0, sy = 0.0;
        size_t n = 0;
        for (int y = 0; y < gh; y++) {
            for (int x = 0; x < gw / 2; x++) {
                const size_t i = static_cast<size_t>(y) * static_cast<size_t>(gw) + static_cast<size_t>(x);
                sx += f.vx[i];
                sy += f.vy[i];
                n++;
            }
        }
        m_DbgMv[0] = n ? static_cast<float>(sx / static_cast<double>(n)) * kInvUv : 0.0f;
        m_DbgMv[1] = n ? static_cast<float>(sy / static_cast<double>(n)) * kInvUv : 0.0f;
        m_DbgMv[2] = -0.5f * (2.0f * d[1]) / tanW;  // g（畫面中心，SBS UV，未乘倍數）
        m_DbgMv[3] = -(2.0f * d[0]) / tanH;
        m_DbgMv[4] = f.gain;
        m_DbgMv[5] = gs;
    }
    const float rotScale = f.headRotSubtracted ? 0.0f : 2.0f;
    float wvec[3] = {rotScale * d[0], rotScale * d[1], rotScale * d[2]};
    float tvec[2] = {tanW, tanH};
    float fsz[2] = {static_cast<float>(m_Flow->params.w), static_cast<float>(m_Flow->params.h)};
    float gsz[2] = {static_cast<float>(gw), static_cast<float>(gh)};
    float step = static_cast<float>(std::clamp<int>(f.frameStep, 1, 4));

    pl_shader sh = pl_dispatch_begin(m_Dp);
    // F6：這一張與上一張的 1/8 縮圖（m_SmallCur＝這一張，同 synthFlow）。分塊版的縮圖是另一種版面、上一張不可用時關掉
    const int curS = m_SmallCur;
    float hud = (m_ExtHudGuard && m_HavePrevSmall && m_Small[curS] != nullptr && m_Small[curS ^ 1] != nullptr) ? 1.0f : 0.0f;
    // F6 關著時（分塊版、或還沒有上一張縮圖）vs_cur／vs_prev 不會被用到，但 libplacebo 要求一個 pass 綁的物件兩兩不同
    // （pl_pass_run 的 require）：以前三個都綁 m_ExtMvTex，分塊模式下收到第一筆遊戲 MV 就驗證失敗、client 當掉
    // （11-28 ACC 場次；之前的 Palworld 場次都帶 --vr-fovea-tiles off 所以沒踩到）。改綁兩張 1x1 的佔位貼圖。
    if (hud < 0.5f) {
        pl_tex_params dp = {};
        dp.w = 1;
        dp.h = 1;
        dp.format = fmt;
        dp.sampleable = true;
        dp.host_writable = true;
        static const uint16_t kZeroTexel[4] = {0, 0, 0, 0};  // RGBA16F 的 0
        dp.initial_data = kZeroTexel;
        for (pl_tex& t : m_ExtMvDummy) {
            if (t == nullptr) {
                t = pl_tex_create(g, &dp);
            }
        }
        if (m_ExtMvDummy[0] == nullptr || m_ExtMvDummy[1] == nullptr) {
            pl_dispatch_abort(m_Dp, &sh);
            m_ExtMvFailed = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-GAMEMV] placeholder textures unavailable - staying on synthFlow");
            return false;
        }
    }
    pl_tex hudCur = hud > 0.5f ? m_Small[curS] : m_ExtMvDummy[0];
    pl_tex hudPrev = hud > 0.5f ? m_Small[curS ^ 1] : m_ExtMvDummy[1];
    pl_shader_desc sd[3] = {sampledTex("vs_mv", m_ExtMvTex), sampledTex("vs_cur", hudCur), sampledTex("vs_prev", hudPrev)};
    float zedge = m_Config.gameMvDepth && f.hasDepth && devRerun != 1 ? 1.0f : 0.0f;  // §VR-GAME-MV（M-MV3）
    pl_shader_var sv[11] = {};
    sv[0].var = pl_var_vec3("vs_w");
    sv[0].data = wvec;
    sv[1].var = pl_var_vec2("vs_tan");
    sv[1].data = tvec;
    sv[2].var = pl_var_vec4("vs_fv");
    sv[2].data = const_cast<float*>(fv);
    sv[3].var = pl_var_float("vs_cyr");
    sv[3].data = &fvCyR;
    sv[4].var = pl_var_float("vs_fu");
    sv[4].data = &fvU0;
    sv[5].var = pl_var_float("vs_step");
    sv[5].data = &step;
    sv[6].var = pl_var_vec2("vs_fsz");
    sv[6].data = fsz;
    sv[7].var = pl_var_vec2("vs_gsz");
    sv[7].data = gsz;
    sv[8].var = pl_var_float("vs_hud");
    sv[8].data = &hud;
    sv[9].var = pl_var_float("vs_zedge");
    sv[9].data = &zedge;
    sv[10].var = pl_var_float("vs_gsi");
    sv[10].data = &gsi;
    for (pl_shader_var& v : sv) {
        v.dynamic = true;
    }
    pl_custom_shader cs = {};
    cs.description = "viple vr game mv flow";
    cs.body = kExtFlowBody;
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = sd;
    cs.num_descriptors = 3;
    cs.variables = sv;
    cs.num_variables = 11;
    bool shOk = false;
    if (pl_shader_custom(sh, &cs)) {
        pl_dispatch_params dpar = {};
        dpar.shader = &sh;
        dpar.target = m_Flow;
        shOk = pl_dispatch_finish(m_Dp, &dpar);
    }
    else {
        pl_dispatch_abort(m_Dp, &sh);
    }
    if (devRerun == 0) {
        vrgamemv::Ring::instance().noteShader(shOk);
    }
    if (!shOk) {
        *fail = vrgamemv::Fallback::Shader;
        m_ExtMvFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-GAMEMV] kExtFlowBody failed - staying on synthFlow");
    }
    return shOk;
}

// §VR-SYNTH：mapped → m_Full／m_Small；有上一張就估位移；最後一個 pass 把上半（複製）與下半（合成）寫進 swapchain。
// 回傳 false＝真的那一張也沒畫成功。*synthOk＝補出的那一張可以拿來顯示（沒補、flowOk 為假或寫入失敗為 false）。
// realTarget＝續推（holdN>0）時真的那一張要外插寫進去的另一條 swapchain；平常是 nullptr（真的已由 caller 畫好）。
bool XrVideo::renderSynth(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int fw, int fh,
                          bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, bool* synthOk,
                          VIPLE_VR_FRAME_META* synthMeta, int holdN, pl_tex realTarget)
{
    pl_gpu g = m_Vulkan->gpu;
    *synthOk = false;
    const auto caps = static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
    const bool wantFloat = m_Mode == TargetMode::Float16Linear;
    const float ow = static_cast<float>(m_Sw.width), oh = static_cast<float>(m_Sw.height);  // swapchain 裡一張影像的尺寸
    float fv[4];
    float fvCyR;
    float fvU0;
    loadFoveation(fv, &fvCyR, &fvU0);
    if (hasMeta && meta.foveated) {
        // §REVIEW-1119：封包的注視中心沒夾過。0 或 1 會讓 shader 用 c 或 1-c 當除數，得到 NaN。和圖層位置同一段 [0.05, 0.95]。
        fv[1] = std::clamp(meta.foveaCentre[0][0], 0.05f, 0.95f);
        fv[2] = std::clamp(meta.foveaCentre[1][0], 0.05f, 0.95f);
        fv[3] = std::clamp(meta.foveaCentre[0][1], 0.05f, 0.95f);
        fvCyR = std::clamp(meta.foveaCentre[1][1], 0.05f, 0.95f);
    }
    float osz[2] = {ow, oh};
    pl_fmt fmtSmall = pl_find_fmt(g, PL_FMT_UNORM, 4, 8, 8, caps);
    pl_fmt fmtFlow = pl_find_fmt(g, PL_FMT_FLOAT, 4, 16, 16, caps);
    const int sw = std::max(16, fw / 8), sh = std::max(16, fh / 8);
    const int prevSmallW = m_Small[0] != nullptr ? m_Small[0]->params.w : 0;
    const int prevSmallH = m_Small[0] != nullptr ? m_Small[0]->params.h : 0;
    // dev：帶了 --xr-dump-frame 時這幾張要能讀回（dumpSynthInputs）。格式不支援讀回就照舊建立，只是那幾個檔不會存
    const bool devRead = !m_Config.dumpPath.isEmpty();
    // §SYNTH-PREV-KEEP（2026-11-26）：pl_tex_recreate 在參數相同時會呼叫 pl_tex_invalidate（libplacebo gpu.c），Vulkan 後端
    // 把貼圖標成 may_invalidate、下次使用從 UNDEFINED 轉換＝內容可以被丟掉。原本每張都對兩張縮圖 recreate，光流要讀的
    // 「上一張」（m_Small[prev]、m_Mid[prev]）在被讀之前就已作廢；Adreno 這種分塊 GPU 上可能讀到垃圾、估錯位移。
    // keep＝true 的貼圖參數沒變就原樣留著；這一格要寫的那張（cur）在下面另外明確作廢（省掉載入舊內容的頻寬）。
    // §VR-GAMEMV-HOLD：m_Flow 在續推時也要沿用上一張新遊戲幀寫入的內容，所以 m_Flow 也傳 keep＝true。
    auto mk = [g, devRead](pl_tex* t, int w, int h, pl_fmt f, bool keep = false) {
        pl_tex_params tp = {};
        tp.w = w;
        tp.h = h;
        tp.format = f;
        tp.sampleable = true;
        tp.renderable = true;
        tp.host_readable = devRead && (f->caps & PL_FMT_CAP_HOST_READABLE) != 0;
        if (keep && *t != nullptr && (*t)->params.w == w && (*t)->params.h == h && (*t)->params.format == f &&
            (*t)->params.sampleable && (*t)->params.renderable && (*t)->params.host_readable == tp.host_readable) {
            return true;
        }
        return pl_tex_recreate(g, t, &tp);
    };
    (void) wantFloat;
    const int mw = std::max(8, sw / 2), mh = std::max(8, sh / 2);
    // §VR-YUV-DIRECT：不經過 m_Full。dev 的連續傾印要從 m_Full 再合成幾張別種的，那幾張走原路
    bool direct = m_YuvUse && !(fv[0] < 0.999f) && m_Sw.width == fw && m_Sw.height == fh && m_BurstLeft <= 0 && m_BurstCapLeft <= 0;
    if (fmtSmall == nullptr || fmtFlow == nullptr || (!direct && !ensureFull(fw, fh)) ||
        !mk(&m_Mid[0], mw, mh, fmtSmall, true) || !mk(&m_Mid[1], mw, mh, fmtSmall, true) || !mk(&m_FlowC, mw, mh, fmtFlow) ||
        !mk(&m_Small[0], sw, sh, fmtSmall, true) || !mk(&m_Small[1], sw, sh, fmtSmall, true) || !mk(&m_Flow, sw, sh, fmtFlow, true) ||
        !mk(&m_FlowU, sw, sh, fmtFlow)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SYNTH] texture setup failed - frame synthesis off for this session");
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_SynthFailed = true;  // §REVIEW-1119：見 synthFlow，寫入要跟統計讀取同一把鎖
        }
        if (realTarget != nullptr && swTex != nullptr) {
            pl_frame tr = *targetProto;
            tr.planes[0].texture = realTarget;
            tr.crop.x0 = 0.0f;
            tr.crop.y0 = 0.0f;
            tr.crop.x1 = ow;
            tr.crop.y1 = oh;
            drawVideo(mapped, &tr);
        }
        pl_frame t = *targetProto;
        t.crop.x0 = 0.0f;
        t.crop.y0 = 0.0f;
        t.crop.x1 = ow;
        t.crop.y1 = oh;
        return drawVideo(mapped, &t);
    }
    if (m_FrameH != fh) {
        m_FrameH = fh;
        m_HavePrevSmall = false;
        m_HavePrevMeta = false;
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
        holdN = 0;
    }
    if ((prevSmallW != 0 && prevSmallW != sw) || (prevSmallH != 0 && prevSmallH != sh)) {
        // §REVIEW-1104：縮圖寬或高變了，pl_tex_recreate 後內容未定義，不能拿來估位移
        m_HavePrevSmall = false;
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
        holdN = 0;
    }

    // mapped → m_Full
    const auto drawFull = [&]() {
        pl_frame tFull = *targetProto;
        tFull.planes[0].texture = m_Full;
        // crop 是 swapchain 上的範圍，不能帶到中間這一張（見 renderUnwarp）：歸零＝畫滿整張 m_Full
        tFull.crop.x0 = 0.0f;
        tFull.crop.y0 = 0.0f;
        tFull.crop.x1 = 0.0f;
        tFull.crop.y1 = 0.0f;
        return drawVideo(mapped, &tFull);
    };
    const pl_frame* const eyes[2] = {mapped, m_DualRight};
    const int eyeN = m_DualRight != nullptr ? 2 : 1;
    xryuv::Src ysrc[2];
    xryuv::Pass yp;
    yp.dp = m_Dp;
    yp.dst = targetProto->color;
    yp.quad = xrdev::yuvDirect.load(std::memory_order_relaxed) == xrdev::YuvDirectQuad;
    for (int e = 0; e < eyeN && direct; e++) {
        ysrc[e] = xryuv::makeSrc(eyes[e], fw / eyeN, fh);
    }
    // 直接讀 YUV 的哪一趟失敗：這一場改回原路，這一張從 m_Full 重來（false＝m_Full 也畫不出來）
    const auto backToFull = [&](const char* pass, const char* why) {
        yuvFail(pass, why);
        direct = false;
        return ensureFull(fw, fh) && drawFull();
    };
    if (!direct && !drawFull()) {
        // §REVIEW-1104：畫進 m_Full 失敗也要關掉合成，並把真幀畫進已 acquire 的 swapchain，否則 release 的是沒畫過的影像
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SYNTH] render to full failed - frame synthesis off for this session");
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_SynthFailed = true;
        }
        if (realTarget != nullptr && swTex != nullptr) {
            pl_frame tr = *targetProto;
            tr.planes[0].texture = realTarget;
            tr.crop.x0 = 0.0f;
            tr.crop.y0 = 0.0f;
            tr.crop.x1 = ow;
            tr.crop.y1 = oh;
            drawVideo(mapped, &tr);
        }
        pl_frame t = *targetProto;
        t.crop.x0 = 0.0f;
        t.crop.y0 = 0.0f;
        t.crop.x1 = ow;
        t.crop.y1 = oh;
        return drawVideo(mapped, &t);
    }
    const int cur = m_SmallCur, prev = cur ^ 1;
    // §VR-FRUC-SRV：先檢查是否可用極速 server-assist RG16F 路徑（或 --vr-synth-mode server 下退回 ATW）；
    // 成立時完全跳過 m_Small／m_Mid 降採樣與 kFlowToUniformBody
    bool skipLocal = false;
    // §VR-SYNTH-TEMPORAL：每眼正前方在影像裡的位置（核對主機向量時算頭部轉動用）、1/8 網格的寬度
    const float srvCentre[4] = {fv[1], fv[2], fv[3], fvCyR};
    bool fastSrvMv = m_SynthRedraw ? m_SynthLastFast
                                   : (holdN == 0) && tryFastServerMv(hasMeta, meta, pts, false, &skipLocal, srvCentre, sw);
    m_SynthLastFast = fastSrvMv;
    bool smallOk = false;
    bool fullOk = true;  // false＝退回原路時 m_Full 也畫不出來
    if (!fastSrvMv && !skipLocal && !m_SynthRedraw) {
        // §SYNTH-PREV-KEEP：這一格整張重寫的兩張先作廢（舊內容不必載入）；prev 那兩張保留給光流讀
        pl_tex_invalidate(g, m_Small[cur]);
        pl_tex_invalidate(g, m_Mid[cur]);
        if (direct) {
            yp.target = m_Small[cur];
            const char* why = nullptr;
            for (int e = 0; e < eyeN && why == nullptr; e++) {
                why = xryuv::drawSmall(yp, ysrc[e], e, eyeN);
            }
            smallOk = why == nullptr;
            if (why != nullptr) {
                fullOk = backToFull("downscale", why);
            }
        }
        if (!direct && fullOk) {
            // vs_ref 只用來取輸出尺寸（另一張縮圖，尺寸相同）
            pl_shader shd = pl_dispatch_begin(m_Dp);
            pl_shader_desc dd[2] = {sampledTex("vs_full", m_Full), sampledTex("vs_ref", m_Small[prev])};
            pl_custom_shader cs = {};
            cs.description = "viple vr synth downscale";
            cs.body = kDownBody;
            cs.input = PL_SHADER_SIG_NONE;
            cs.output = PL_SHADER_SIG_COLOR;
            cs.descriptors = dd;
            cs.num_descriptors = 2;
            if (pl_shader_custom(shd, &cs)) {
                pl_dispatch_params dpar = {};
                dpar.shader = &shd;
                dpar.target = m_Small[cur];
                smallOk = pl_dispatch_finish(m_Dp, &dpar);
            }
            else {
                pl_dispatch_abort(m_Dp, &shd);
            }
        }
        if (smallOk) {
            // 1/16：1/8 那一張再縮一半（雙線性取樣點落在 2x2 的中心＝四個像素的平均）
            pl_shader shd = pl_dispatch_begin(m_Dp);
            pl_shader_desc dd[2] = {sampledTex("vs_full", m_Small[cur]), sampledTex("vs_ref", m_Mid[prev])};
            pl_custom_shader cs = {};
            cs.description = "viple vr synth downscale 16";
            cs.body = "color = vec4(texture(vs_full, gl_FragCoord.xy / vec2(textureSize(vs_ref, 0))).rgb, 1.0);";
            cs.input = PL_SHADER_SIG_NONE;
            cs.output = PL_SHADER_SIG_COLOR;
            cs.descriptors = dd;
            cs.num_descriptors = 2;
            smallOk = false;
            if (pl_shader_custom(shd, &cs)) {
                pl_dispatch_params dpar = {};
                dpar.shader = &shd;
                dpar.target = m_Mid[cur];
                smallOk = pl_dispatch_finish(m_Dp, &dpar);
            }
            else {
                pl_dispatch_abort(m_Dp, &shd);
            }
        }
    }

    // §VR-GAME-MV／§VR-GAMEMV-HOLD：續推時保留 m_Flow 不呼叫 synthFlowForFrame／synthFlow；
    // 一般幀先試外部遊戲 MV，不成立才走原本的區塊比對（縮圖是彩色的）
    bool flowOk = false;
    if (fastSrvMv || m_SynthRedraw) {
        flowOk = true;
    }
    else if (skipLocal) {
        flowOk = false;
    }
    else if (holdN > 0) {
        flowOk = true;
        m_FlowExternal = true;
    }
    else {
        flowOk = synthFlowForFrame(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, false);
    }

    // 一般幀：上半複製（k0＝0）、下半合成（k＝0.5；沒有位移場時 k＝0）；
    // §VR-GAMEMV-HOLD 續推第 n 張：上半外插 k0＝n、下半外插 k＝n＋0.5
    float k0 = (holdN > 0 && flowOk) ? static_cast<float>(holdN) : 0.0f;
    // §VR-SYNTH-GAP：見 renderTilesSynth 同一段（續推那條不經過 synthPair，照舊）
    const float kPair = m_PairSpan > 0.0f ? xrsynth::extrapolateK(m_PairSpan, m_FlowExternal) : 0.5f;
    float k = (holdN > 0 && flowOk) ? (static_cast<float>(holdN) + 0.5f)
                                    : (flowOk ? kPair * static_cast<float>(m_SynthStep) : 0.0f);  // §VR-SYNTH-TIMELINE
    if (holdN == 0 && flowOk && !m_SynthRedraw && m_PairSpan > 1.0f) {
        m_SynthGap.fetch_add(1, std::memory_order_relaxed);
    }
    // bottomSide＝false 畫真的那一張（hold 續推時 k0 外插；平常不經過這裡）、true 畫補出來的那一張。
    // 兩者都寫滿普通高度的那一條 swapchain（§VR-SYNTH-SHARED），不再上下半放同一張。
    auto combine = [&](pl_tex target, bool depthOn, bool bottomSide = true, float* oszOverride = nullptr) {
        // §SYNTH-FOV-FOLD：m_Flow（壓縮空間）逐格換成均勻空間的量寫進 m_FlowU；fastSrvMv 已在 server 轉成均勻空間 RG16F
        if (!fastSrvMv)
        {
            pl_shader shu = pl_dispatch_begin(m_Dp);
            pl_shader_desc ud[1] = {sampledTex("vs_flow", m_Flow)};
            pl_shader_var uvv[3] = {};
            uvv[0].var = pl_var_vec4("vs_fv");
            uvv[0].data = fv;
            uvv[0].dynamic = true;
            uvv[1].var = pl_var_float("vs_cyr");
            uvv[1].data = &fvCyR;
            uvv[1].dynamic = true;
            uvv[2].var = pl_var_float("vs_fu");
            uvv[2].data = &fvU0;
            uvv[2].dynamic = true;
            pl_custom_shader us = {};
            us.description = "viple vr synth flow to uniform";
            us.header = kFlowUniformHeader;
            us.body = kFlowToUniformBody;
            us.input = PL_SHADER_SIG_NONE;
            us.output = PL_SHADER_SIG_COLOR;
            us.descriptors = ud;
            us.num_descriptors = 1;
            us.variables = uvv;
            us.num_variables = 3;
            bool uOk = false;
            if (pl_shader_custom(shu, &us)) {
                pl_dispatch_params dpar = {};
                dpar.shader = &shu;
                dpar.target = m_FlowU;
                uOk = pl_dispatch_finish(m_Dp, &dpar);
            }
            else {
                pl_dispatch_abort(m_Dp, &shu);
            }
            if (!uOk) {
                return false;
            }
        }
        pl_shader shc = pl_dispatch_begin(m_Dp);
        pl_shader_desc cd[2] = {sampledTex("vs_full", m_Full), sampledTex("vs_flow", fastSrvMv ? m_SrvMvTex : m_FlowU)};
        float zedge = depthOn ? 1.0f : 0.0f;  // §VR-GAME-MV（M-MV3）：m_Flow 是區塊比對（.w＝1）時 shader 自己不走深度
        float side = bottomSide ? 1.0f : 0.0f;
        pl_shader_var kv[8] = {};
        kv[0].var = pl_var_float("vs_k");
        kv[0].data = &k;
        kv[0].dynamic = true;
        kv[1].var = pl_var_vec2("vs_osz");
        kv[1].data = oszOverride != nullptr ? oszOverride : osz;
        kv[1].dynamic = true;
        kv[2].var = pl_var_vec4("vs_fv");
        kv[2].data = fv;
        kv[2].dynamic = true;
        kv[3].var = pl_var_float("vs_cyr");
        kv[3].data = &fvCyR;
        kv[3].dynamic = true;
        kv[4].var = pl_var_float("vs_fu");  // §VR-FOVEA-INSET
        kv[4].data = &fvU0;
        kv[4].dynamic = true;
        kv[5].var = pl_var_float("vs_zedge");
        kv[5].data = &zedge;
        kv[5].dynamic = true;
        kv[6].var = pl_var_float("vs_k0");  // §VR-GAMEMV-HOLD：上半的外插量（平常 0）
        kv[6].data = &k0;
        kv[6].dynamic = true;
        kv[7].var = pl_var_float("vs_side");  // §VR-SYNTH-SHARED：0＝真的、1＝補出來的那張
        kv[7].data = &side;
        kv[7].dynamic = true;
        pl_custom_shader cs = {};
        cs.description = "viple vr synth combine";
        static const std::string s_CombineHeader[2] = {std::string(kFovHeader) + kFovSlopeHeader,  // §SYNTH-FOV-FOLD 要斜率
                                                       std::string("#define VS_DEBLUR 1\n") + kFovHeader + kFovSlopeHeader};
        cs.header = s_CombineHeader[readSharpenMode() != 3 ? 1 : 0].c_str();
        cs.body = fastSrvMv ? kCombineFastBody.c_str() : kCombineBody.c_str();
        cs.input = PL_SHADER_SIG_NONE;
        cs.output = PL_SHADER_SIG_COLOR;
        cs.descriptors = cd;
        cs.num_descriptors = 2;
        cs.variables = kv;
        cs.num_variables = 8;
        if (pl_shader_custom(shc, &cs)) {
            pl_dispatch_params dpar = {};
            dpar.shader = &shc;
            dpar.target = target;
            return pl_dispatch_finish(m_Dp, &dpar);
        }
        pl_dispatch_abort(m_Dp, &shc);
        return false;
    };
    // §VR-YUV-DIRECT：realSide＝true 畫真的那一張（續推時照 k0 外插）、false 畫補出來的那一張。
    // 一次只寫滿一條普通高度的 swapchain；沒有位移場時 *synthOk 為假（那一張不會被顯示）。
    const auto combineDirect = [&](pl_tex target, bool realSide) -> const char* {
        xryuv::Synth y;
        y.fast = fastSrvMv;
        y.flow = fastSrvMv ? m_SrvMvTex : m_FlowU;
        y.zedge = m_Config.gameMvDepth ? 1.0f : 0.0f;
        y.mvSelect = kSynthMvSelect;
        y.deblur = readSharpenMode() != 3;
        const char* why = nullptr;
        if (flowOk && !fastSrvMv) {
            yp.target = m_FlowU;
            why = xryuv::drawFlowFlags(yp, m_Flow);
        }
        yp.target = target;
        for (int e = 0; e < eyeN && why == nullptr; e++) {
            const float kk = realSide ? k0 : k;
            y.k = kk;
            why = (realSide && !(kk > 0.0f)) ? xryuv::drawReal(yp, ysrc[e], e, 0)
                                              : xryuv::drawSynth(yp, ysrc[e], e, eyeN, 0, y);
        }
        return why;
    };
    const auto fallbackTarget = [&](pl_tex target) {
        pl_frame t = *targetProto;
        t.planes[0].texture = target;
        t.crop.x0 = 0.0f;
        t.crop.y0 = 0.0f;
        t.crop.x1 = ow;
        t.crop.y1 = oh;
        return drawVideo(mapped, &t);
    };
    // 畫一張（真的或補出的）；direct 這條失敗時退回 m_Full 那條再畫一次
    const auto drawSide = [&](pl_tex target, bool realSide) -> bool {
        bool ok = false;
        if (direct && fullOk) {
            const char* const why = combineDirect(target, realSide);
            ok = why == nullptr;
            if (why != nullptr) {
                fullOk = backToFull("combine", why);
            }
        }
        if (!ok && !direct && fullOk) {
            ok = combine(target, m_Config.gameMvDepth, !realSide);
        }
        return ok;
    };
    // 續推（holdN>0）的真的那一張要先畫進 realTarget（外插），再畫補出的那一張進 swTex
    bool realDrawn = true;
    if (realTarget != nullptr) {
        realDrawn = drawSide(realTarget, true);
        if (!realDrawn) {
            realDrawn = fullOk && fallbackTarget(realTarget);
        }
    }
    bool combined = swTex != nullptr ? drawSide(swTex, false) : true;
    if (!combined) {
        // 這一條是補出的那張 swapchain：失敗時仍畫真的內容進去（caller 會 release，但不會標 hasSynth）
        if (swTex != nullptr) {
            (void)fallbackTarget(swTex);
        }
        if (realTarget != nullptr && !realDrawn) {
            (void)fallbackTarget(realTarget);
        }
    }
    // dev 連續傾印的同幀 A/B：同一張真幀、同一份遊戲 MV，再合成一張「不看深度」的（M-MV2）到 m_BurstAbTex，
    // 之後把 m_Flow 照設定重寫回來。只在連續傾印進行中、這一張用的是帶深度的外部 MV 時做（續推時不跑）
    if (holdN == 0 && combined && flowOk && m_FlowExternal && m_BurstLeft > 0 && m_Config.gameMvDepth && m_CurExtMv && m_CurExtMv->hasDepth) {
        pl_tex_params ap = {};
        ap.w = swTex->params.w;
        ap.h = swTex->params.h;
        ap.format = swTex->params.format;
        ap.renderable = true;
        ap.host_readable = (ap.format->caps & PL_FMT_CAP_HOST_READABLE) != 0;
        vrgamemv::Fallback af = vrgamemv::Fallback::Upload;
        if (ap.host_readable && pl_tex_recreate(g, &m_BurstAbTex, &ap) &&
            extFlowToTexture(m_LastExtD, fv, fvCyR, fvU0, &af, 1)) {
            m_BurstAbReady = combine(m_BurstAbTex, false);
            extFlowToTexture(m_LastExtD, fv, fvCyR, fvU0, &af, 2);
        }
    }
    // dev 快速連續傾印（見 burstFlush）：同一支 shader 再畫一張左眼小圖留在 GPU。目標寬 320、vs_osz.x＝640 → 只算到左眼；
    // 帶深度的外部 MV 那幾張先多畫一張不看深度的（種類 3，同幀 A/B），再畫主畫面
    if (combined && flowOk && m_BurstCapLeft > 0 && swTex != nullptr) {
        float bosz[2] = {640.0f, 320.0f};
        auto cap = [&](int kind, bool depthOn) {
            pl_tex_params bp = {};
            bp.w = 320;
            bp.h = 320;
            bp.format = swTex->params.format;
            bp.renderable = true;
            bp.host_readable = (bp.format->caps & PL_FMT_CAP_HOST_READABLE) != 0;
            pl_tex t = bp.host_readable ? pl_tex_create(g, &bp) : nullptr;
            if (t == nullptr) {
                return false;
            }
            if (!combine(t, depthOn, true, bosz)) {
                pl_tex_destroy(g, &t);
                return false;
            }
            m_BurstRing.push_back(t);
            m_BurstRecs.push_back({static_cast<int>(m_BurstRing.size()) - 1, kind, pts});
            return true;
        };
        bool capOk = true;
        if (holdN == 0 && m_FlowExternal && m_Config.gameMvDepth && m_CurExtMv && m_CurExtMv->hasDepth) {
            vrgamemv::Fallback af = vrgamemv::Fallback::Upload;
            if (extFlowToTexture(m_LastExtD, fv, fvCyR, fvU0, &af, 1)) {
                capOk = cap(3, false);
                extFlowToTexture(m_LastExtD, fv, fvCyR, fvU0, &af, 2);
            }
        }
        if (holdN > 0 || xrdev::testSynthStep.load(std::memory_order_relaxed) > 0) {
            // 續推的那一張（與 --vr-test-synth-step 的每一張）另存一張「沒有續推」的（種類 6：上下半都是重送的原圖），離線拿同一批畫面比哪一個更接近下一張新遊戲幀
            const float sk0 = k0, sk = k;
            k0 = 0.0f;
            k = 0.0f;
            capOk = cap(6, m_Config.gameMvDepth);
            k0 = sk0;
            k = sk;
        }
        // 最後一次 combine 是主畫面、照設定：m_FlowU 留下的內容與正式那一張相同
        capOk = capOk && cap(holdN > 0 ? 5 : (m_FlowExternal ? 1 : 0), m_Config.gameMvDepth);
        if (!capOk) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] burst dump: capture failed - flushing %d frames",
                        static_cast<int>(m_BurstRecs.size()));
            m_BurstCapLeft = 0;
            m_BurstFlush = true;
        }
        else if (--m_BurstCapLeft == 0) {
            m_BurstFlush = true;
        }
    }
    if (!combined) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SYNTH] combine pass failed - frame synthesis off for this session");
        m_LastExtMvValid = false;
        m_ExtMvHoldCount = 0;
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_SynthFailed = true;
        }
        pl_frame t = *targetProto;
        t.crop.x0 = 0.0f;
        t.crop.y0 = 0.0f;
        t.crop.x1 = ow;
        t.crop.y1 = oh;
        return drawVideo(mapped, &t);
    }

    if (flowOk && swTex != nullptr) {
        // 合成那一格沿用這一張的算圖姿態：頭部的轉動交給頭盔的重投影（位移場已經扣掉那一部分），
        // 這裡只外插場景裡在動的東西
        *synthMeta = meta;
        *synthOk = true;
    }
    if (m_SynthRedraw) {
        return true;
    }
    m_HavePrevSmall = smallOk;
    m_HavePrevMeta = hasMeta;
    m_PrevMeta = meta;
    m_DbgPrevPts = m_PrevPts;
    m_PrevPts = pts;
    m_SmallCur = prev;
    return true;
}

// §FLAT-SYNTH（2026-12-27）：平面桌面（頭盔虛擬螢幕）的補幀。主機向量已由 flatBeginRealFrame 取好，這裡：
//   上傳向量貼圖（每張一次）→ k＝m_FlatLead＋一格的比例 ×（m_FlatBase＋m_SynthStep）→
//   m_YuvUse 時直接讀 YUV 畫（xryuv::drawSynth fast=true, mono=true）；否則 m_Full 走 RGB（kCombineFastBody 的 mono 版）。
// 失敗時照 renderSynth：直接讀 YUV 那條失敗→yuvFail 退回 m_Full；再失敗→m_SynthFailed=true、把真的畫進目標、回 true 但 synthOk=false。
// 不走 synthPair／m_Small／m_Flow。
bool XrVideo::renderFlatSynth(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int fw, int fh,
                              bool* synthOk, VIPLE_VR_FRAME_META* synthMeta)
{
    pl_gpu g = m_Vulkan->gpu;
    *synthOk = false;
    *synthMeta = VIPLE_VR_FRAME_META{};  // 留空
    const int ow = m_Sw.width;
    const int oh = m_Sw.height;
    const float owf = static_cast<float>(ow);
    const float ohf = static_cast<float>(oh);
    const float k = xrflat::pushAt(m_FlatLead, m_FlatSlotK.load(std::memory_order_relaxed), m_FlatBase + m_SynthStep);

    const auto logActive = [&](const char* path) {
        if (m_FlatLoggedActive) {
            return;
        }
        m_FlatLoggedActive = true;
        m_FlatActiveState = true;
        const uint32_t periodUs = static_cast<uint32_t>(m_Grid.load(std::memory_order_relaxed) >> 32);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FLAT-SYNTH] active: %dx%d grid=%dx%d path=%s period=%.2f ms",
                    fw, fh, m_FlatField.gridW, m_FlatField.gridH, path, static_cast<double>(periodUs) / 1000.0);
    };
    const auto drawReal = [&]() -> bool {
        pl_frame t = *targetProto;
        t.planes[0].texture = swTex;
        t.crop.x0 = 0.0f;
        t.crop.y0 = 0.0f;
        t.crop.x1 = owf;
        t.crop.y1 = ohf;
        drawVideo(mapped, &t);
        return true;
    };
    const auto markFailed = [&](const char* what) {
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_SynthFailed.store(true, std::memory_order_relaxed);
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FLAT-SYNTH] %s failed - flat synthesis off for this session", what);
        FlatMv::stats().fallbackBlend.fetch_add(1, std::memory_order_relaxed);
    };

    if (m_Dp == nullptr || m_FlatField.gridW <= 0 || m_FlatField.gridH <= 0) {
        markFailed("setup");
        return drawReal();
    }
    if (!m_FlatMvUploaded) {
        const int gw = m_FlatField.gridW;
        const int gh = m_FlatField.gridH;
        xrflat::toUv(m_FlatField, m_SrvMvStage);
        if (m_SrvMvStage.size() != static_cast<size_t>(gw) * static_cast<size_t>(gh) * 2u) {
            markFailed("vector conversion");
            return drawReal();
        }
        const auto caps = static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
        pl_fmt fmt = pl_find_fmt(g, PL_FMT_FLOAT, 2, 16, 16, caps);
        pl_tex_params tp = {};
        tp.w = gw;
        tp.h = gh;
        tp.format = fmt;
        tp.sampleable = true;
        tp.host_writable = true;
        if (fmt == nullptr || !pl_tex_recreate(g, &m_SrvMvTex, &tp)) {
            markFailed("vector texture");
            return drawReal();
        }
        pl_tex_transfer_params xfer = {};
        xfer.tex = m_SrvMvTex;
        xfer.ptr = m_SrvMvStage.data();
        xfer.row_pitch = static_cast<size_t>(gw) * 2u * sizeof(uint16_t);
        if (!pl_tex_upload(g, &xfer)) {
            markFailed("vector upload");
            return drawReal();
        }
        m_FlatMvUploaded = true;
    }
    else if (m_SrvMvTex == nullptr) {
        markFailed("vector texture missing on redraw");
        return drawReal();
    }

    if (m_YuvUse) {
        xryuv::Pass yp;
        yp.dp = m_Dp;
        yp.target = swTex;
        yp.dst = targetProto->color;
        yp.quad = xrdev::yuvDirect.load(std::memory_order_relaxed) == xrdev::YuvDirectQuad;
        const xryuv::Src s = xryuv::makeSrc(mapped, fw, fh);
        xryuv::Synth y;
        y.flow = m_SrvMvTex;
        y.fast = true;
        y.mono = true;
        y.k = k;
        y.zedge = m_FlatBgMoves ? 1.0f : 0.0f;
        y.deblur = readSharpenMode() != 3;
        const char* why = xryuv::drawSynth(yp, s, 0, 1, 0, y);
        if (why == nullptr) {
            *synthOk = true;
            logActive("yuv");
            return true;
        }
        yuvFail("synth", why);
        // 直接讀 YUV 那條失敗：退回 m_Full，和原本的非 direct 路徑一樣
    }

    if (!m_FlatFullValid) {
        if (!ensureFull(fw, fh)) {
            markFailed("full texture");
            return drawReal();
        }
        pl_frame tFull = *targetProto;
        tFull.planes[0].texture = m_Full;
        tFull.crop.x0 = 0.0f;
        tFull.crop.y0 = 0.0f;
        tFull.crop.x1 = 0.0f;
        tFull.crop.y1 = 0.0f;
        if (!drawVideo(mapped, &tFull)) {
            markFailed("render to full");
            return drawReal();
        }
        m_FlatFullValid = true;
    }

    float fv[4];
    float cyR = 0.5f;
    float u0 = 0.0f;
    loadFoveation(fv, &cyR, &u0);
    float osz[2] = {owf, ohf};
    float kk = k;
    float k0 = 0.0f;
    float side = 1.0f;
    float zedge = m_FlatBgMoves ? 1.0f : 0.0f;  // §FLAT-OCCLUDE
    pl_shader sh = pl_dispatch_begin(m_Dp);
    pl_shader_desc dd[2] = {sampledTex("vs_full", m_Full), sampledTex("vs_flow", m_SrvMvTex)};
    pl_shader_var kv[8] = {};
    kv[0].var = pl_var_float("vs_k");
    kv[0].data = &kk;
    kv[0].dynamic = true;
    kv[1].var = pl_var_vec2("vs_osz");
    kv[1].data = osz;
    kv[1].dynamic = true;
    kv[2].var = pl_var_vec4("vs_fv");
    kv[2].data = fv;
    kv[2].dynamic = true;
    kv[3].var = pl_var_float("vs_cyr");
    kv[3].data = &cyR;
    kv[3].dynamic = true;
    kv[4].var = pl_var_float("vs_fu");
    kv[4].data = &u0;
    kv[4].dynamic = true;
    kv[5].var = pl_var_float("vs_zedge");
    kv[5].data = &zedge;
    kv[5].dynamic = true;
    kv[6].var = pl_var_float("vs_k0");
    kv[6].data = &k0;
    kv[6].dynamic = true;
    kv[7].var = pl_var_float("vs_side");
    kv[7].data = &side;
    kv[7].dynamic = true;
    const std::string header = std::string(readSharpenMode() != 3 ? "#define VS_DEBLUR 1\n" : "") + kFovHeader + kFovSlopeHeader;
    const std::string body = std::string("#define VS_MONO 1\n") + kCombineFastBody;
    pl_custom_shader cs = {};
    cs.description = "viple vr synth combine";
    cs.header = header.c_str();
    cs.body = body.c_str();
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd;
    cs.num_descriptors = 2;
    cs.variables = kv;
    cs.num_variables = 8;
    bool ok = false;
    if (pl_shader_custom(sh, &cs)) {
        pl_dispatch_params dpar = {};
        dpar.shader = &sh;
        dpar.target = swTex;
        ok = pl_dispatch_finish(m_Dp, &dpar);
    }
    else {
        pl_dispatch_abort(m_Dp, &sh);
    }
    if (!ok) {
        markFailed("combine pass");
        return drawReal();
    }
    *synthOk = true;
    logActive("rgb");
    return true;
}

void XrVideo::loadFoveation(float fv[4], float* cyR, float* u0) const
{
    // §REVIEW-1111（第二輪）：整組讀到同一次寫入的值（寫的那一邊正在寫就重讀；最多試 8 次，XR thread 一格才寫一次）
    for (int attempt = 0; attempt < 8; attempt++) {
        const uint32_t s0 = m_ParamSeq.load();
        *u0 = m_FvU0.load(std::memory_order_relaxed);
        fv[0] = m_FvA.load(std::memory_order_relaxed);
        fv[1] = m_FvCxL.load(std::memory_order_relaxed);
        fv[2] = m_FvCxR.load(std::memory_order_relaxed);
        fv[3] = m_FvCyL.load(std::memory_order_relaxed);
        *cyR = m_FvCyR.load(std::memory_order_relaxed);
        // §REVIEW-1119：ARM64 上面那幾個 relaxed 讀可能被排到第二次序號讀之後，比對通過卻混到下一次寫入的值。
        // seqlock 讀取端的標準寫法（Boehm, MSPC 2012）：資料讀完先下 acquire fence，再讀第二次序號。x86 上沒有指令。
        std::atomic_thread_fence(std::memory_order_acquire);
        if ((s0 & 1u) == 0 && m_ParamSeq.load() == s0) {
            break;
        }
    }
    if (!(fv[0] >= 0.4f && fv[0] < 0.999f)) {
        fv[0] = 1.0f;
    }
}

// §VR-FOVEA-LAYERS：分段注視點（u0＞0）的中央 |e|≤u0 在編碼影像裡是 1:1、密度最高的一塊，原樣放進 swapchain 下方，
// 每眼 u0×(每眼寬) × u0×(高)。只在直接讀 YUV 的還原可用、沒開補幀（補幀用兩倍高的 swapchain）時才做
bool XrVideo::tilesFor(int fw, int fh, int* tw, int* th, int* rw, int* rh) const
{
    int w = 0, h = 0, renderW = 0, renderH = 0;
    for (int attempt = 0; attempt < 8; attempt++) {  // §REVIEW-1111（第二輪）：同 loadFoveation
        const uint32_t s0 = m_ParamSeq.load();
        w = m_TileW.load(std::memory_order_relaxed);
        h = m_TileH.load(std::memory_order_relaxed);
        renderW = m_TileRW.load(std::memory_order_relaxed);
        renderH = m_TileRH.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);  // §REVIEW-1119：同 loadFoveation
        if ((s0 & 1u) == 0 && m_ParamSeq.load() == s0) {
            break;
        }
    }
    if (w < 64 || h < 64 || renderW <= w || renderH <= h || fw != 2 * w || fh != 2 * h) {
        return false;
    }
    *tw = w;
    *th = h;
    *rw = renderW;
    *rh = renderH;
    return true;
}

bool XrVideo::insetSize(int fw, int fh, int* iw, int* ih) const
{
    int tw = 0, th = 0, rw = 0, rh = 0;
    if (tilesFor(fw, fh, &tw, &th, &rw, &rh)) {
        return false;  // §VR-FOVEA-TILES：分塊的畫面沒有幾何變形，swapchain 就是解碼尺寸
    }
    float fv[4] = {};
    float cyR = 0.0f;
    float u0 = 0.0f;
    // §REVIEW-1119：a 和 u0 是一組。各讀一次會在 setFoveation 寫到一半時配成新的 a、舊的 u0，
    // swapchain 高度算錯，下一張才重建。
    loadFoveation(fv, &cyR, &u0);
    const float a = fv[0];
    if (!m_Config.fovLayers || m_InsetFailed || m_Config.synth || !m_Config.unwarpYuv || m_UnwarpYuvFailed ||
        m_UnwarpFailed || !(a >= 0.4f && a < 0.999f) || !(u0 > 0.05f && u0 < 0.95f) || fw < 4 || fh < 2) {
        return false;
    }
    *iw = std::max(2, static_cast<int>(u0 * static_cast<float>(fw / 2) + 0.5f));
    *ih = std::max(2, static_cast<int>(u0 * static_cast<float>(fh) + 0.5f));
    return true;
}

void XrVideo::outputSize(int fw, int fh, int* ow, int* oh) const
{
    *ow = fw;
    *oh = fh;
    int tw = 0, th = 0, rw = 0, rh = 0;
    // §REVIEW-1119：分塊沒有幾何變形，swapchain 維持解碼尺寸。insetSize 因分塊回 false 之後
    // 若仍依 m_FvA 放大，尺寸對不上，分塊路徑整場進不去。
    if (tilesFor(fw, fh, &tw, &th, &rw, &rh)) {
        return;
    }
    int iw = 0, ih = 0;
    if (insetSize(fw, fh, &iw, &ih)) {
        // §VR-FOVEA-LAYERS：周邊＝解碼原尺寸（上方），兩眼的中央區並排在下方一條
        *oh = fh + ih;
        return;
    }
    const float a = m_FvA.load(std::memory_order_relaxed);
    if (a >= 0.4f && a < 0.999f && fw > 0 && fh > 0) {
        // 正前方的像素密度是 1/a 倍：swapchain 跟著放大才放得下那些細節。每眼最高 2304（頭盔面板每眼 2160）
        const float s = std::min(1.0f / a, std::clamp(m_Config.unwarpMax, 1.0f, 2.0f));  // §VR-UNWARP-MAX
        int h = std::min(static_cast<int>(static_cast<float>(fh) * s + 0.5f), 2304);
        h = std::max(h, fh) & ~1;
        *oh = h;
        *ow = static_cast<int>(static_cast<int64_t>(fw) * h / fh) & ~1;
    }
}

// m_Full：解碼出來的影像轉成 RGB 的那一張（影像原本的尺寸），之後的 pass 從它取樣
bool XrVideo::ensureFull(int fw, int fh)
{
    pl_gpu g = m_Vulkan->gpu;
    const auto caps = static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
    pl_fmt fmt = m_Mode == TargetMode::Float16Linear ? pl_find_fmt(g, PL_FMT_FLOAT, 4, 16, 16, caps)
                                                     : pl_find_fmt(g, PL_FMT_UNORM, 4, 8, 8, caps);
    if (fmt == nullptr) {
        return false;
    }
    pl_tex_params tp = {};
    tp.w = fw;
    tp.h = fh;
    tp.format = fmt;
    tp.sampleable = true;
    tp.renderable = true;
    return pl_tex_recreate(g, &m_Full, &tp);
}

// §VR-FOVEA（不合成中間格時）：mapped → m_Full → 還原後寫進 swapchain。失敗就改回直接畫（影像是壓縮過的樣子）。
// §VR-UNWARP-YUV：見 kUnwarpYuvBody。只處理「亮度一個平面＋CbCr 交錯一個平面」（NV12／P010 這類）；其他排法回 false
bool XrVideo::renderUnwarpYuv(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, bool hasMeta,
                              const VIPLE_VR_FRAME_META& meta, const char** why)
{
    if (mapped->num_planes != 2 || mapped->planes[0].texture == nullptr || mapped->planes[1].texture == nullptr) {
        *why = "not two planes";
        return false;
    }
    const pl_plane& py = mapped->planes[0];
    const pl_plane& pc = mapped->planes[1];
    if (py.components != 1 || py.component_mapping[0] != PL_CHANNEL_Y || pc.components != 2 ||
        pc.component_mapping[0] != PL_CHANNEL_CB || pc.component_mapping[1] != PL_CHANNEL_CR) {
        *why = "plane layout is not Y + CbCr";
        return false;
    }
    if (!pl_color_system_is_ycbcr_like(mapped->repr.sys)) {
        *why = "colour system is not YCbCr";
        return false;
    }
    const pl_tex ty = py.texture;
    const pl_tex tc = pc.texture;
    if (!(ty->params.format->caps & PL_FMT_CAP_LINEAR) || !(tc->params.format->caps & PL_FMT_CAP_LINEAR) ||
        !ty->params.sampleable || !tc->params.sampleable) {
        *why = "planes are not linearly sampleable";
        return false;
    }
    PlaneUse planes(this, mapped);
    const float yw = static_cast<float>(ty->params.w);
    const float yh = static_cast<float>(ty->params.h);
    const float cw = static_cast<float>(tc->params.w);
    const float ch = static_cast<float>(tc->params.h);
    float crop[4] = {mapped->crop.x0, mapped->crop.y0, mapped->crop.x1 - mapped->crop.x0, mapped->crop.y1 - mapped->crop.y0};
    if (crop[2] <= 0.0f || crop[3] <= 0.0f) {
        crop[0] = 0.0f;
        crop[1] = 0.0f;
        crop[2] = yw;
        crop[3] = yh;
    }
    float ysz[2] = {yw, yh};
    float csz[2] = {cw, ch};
    float rr[2] = {std::round(yw / cw), std::round(yh / ch)};  // libplacebo 也只認整數倍（無條件進位的那一格不算）
    float csh[2] = {pc.shift_x, pc.shift_y};
    float fv[4];
    float fvCyR;
    float fvU0;
    loadFoveation(fv, &fvCyR, &fvU0);
    if (hasMeta && meta.foveated) {
        // §REVIEW-1119：見 renderSynth。注視中心貼邊時 vs_inv1s 的分母是 0。
        fv[1] = std::clamp(meta.foveaCentre[0][0], 0.05f, 0.95f);
        fv[2] = std::clamp(meta.foveaCentre[1][0], 0.05f, 0.95f);
        fv[3] = std::clamp(meta.foveaCentre[0][1], 0.05f, 0.95f);
        fvCyR = std::clamp(meta.foveaCentre[1][1], 0.05f, 0.95f);
    }
    // §VR-FOVEA-LAYERS：targetProto 有 crop（下方留給中央區）時只畫上面那一塊
    const int outH = targetProto->crop.y1 > 0.0f ? static_cast<int>(targetProto->crop.y1 + 0.5f)
                                                 : m_Sw.height;
    float osz[2] = {static_cast<float>(m_Sw.width), static_cast<float>(outH)};
    if (!m_LoggedUnwarpYuvGeom) {
        m_LoggedUnwarpYuvGeom = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FOVEA] YUV unwarp: luma %dx%d chroma %dx%d crop %.0f,%.0f %.0fx%.0f chroma shift %.2f,%.2f sys=%d levels=%d -> %dx%d",
                    ty->params.w, ty->params.h, tc->params.w, tc->params.h, crop[0], crop[1], crop[2], crop[3],
                    csh[0], csh[1], static_cast<int>(mapped->repr.sys), static_cast<int>(mapped->repr.levels),
                    static_cast<int>(osz[0]), static_cast<int>(osz[1]));
    }

    pl_shader sh = pl_dispatch_begin(m_Dp);
    pl_shader_desc dd[2] = {sampledTex("vs_y", ty), sampledTex("vs_uv", tc)};
    // 輸出不比解碼影像大（兩圖層的周邊）時亮度改一次雙線性
    float bil = osz[1] <= crop[3] + 0.5f ? 1.0f : 0.0f;
    if (bil > 0.5f) {
        // §PERF-1113：曲線最陡的地方在中央（分段曲線的中央段、三次曲線的中心，斜率都是 1/a）。連那裡的覆蓋範圍
        // 都不超過 1.25 個像素，shader 就不必逐像素判斷要不要取 4 點（門檻和 kUnwarpYuvBody 的同一個）
        const float maxSl = fv[0] < 0.999f ? 1.0f / fv[0] : 1.0f;
        if (maxSl * std::max(crop[2] / osz[0], crop[3] / osz[1]) <= 1.25f) {
            bil = 2.0f;
        }
    }
    pl_shader_var vv[10] = {};
    vv[0].var = pl_var_vec2("vs_osz");
    vv[0].data = osz;
    vv[1].var = pl_var_vec4("vs_fv");
    vv[1].data = fv;
    vv[2].var = pl_var_float("vs_cyr");
    vv[2].data = &fvCyR;
    vv[3].var = pl_var_float("vs_fu");
    vv[3].data = &fvU0;
    vv[4].var = pl_var_vec4("vs_crop");
    vv[4].data = crop;
    vv[5].var = pl_var_vec2("vs_ysz");
    vv[5].data = ysz;
    vv[6].var = pl_var_vec2("vs_csz");
    vv[6].data = csz;
    vv[7].var = pl_var_vec2("vs_rr");
    vv[7].data = rr;
    vv[8].var = pl_var_vec2("vs_csh");
    vv[8].data = csh;
    vv[9].var = pl_var_float("vs_bil");
    vv[9].data = &bil;
    for (pl_shader_var& v : vv) {
        v.dynamic = true;
    }
    static const std::string s_Header = std::string(kFovSlopeHeader) + kCatromYHeader;  // 這支只用帶斜率的那一組反解
    pl_custom_shader cs = {};
    cs.description = "viple vr fovea unwarp yuv";  // PassStats 照 "fovea unwarp" 歸到 unwarp
    cs.header = s_Header.c_str();
    cs.body = kUnwarpYuvBody;
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd;
    cs.num_descriptors = 2;
    cs.variables = vv;
    cs.num_variables = 10;
    if (!pl_shader_custom(sh, &cs)) {
        pl_dispatch_abort(m_Dp, &sh);
        *why = "custom shader rejected";
        return false;
    }
    // 和 pl_render_image 同一套：YCbCr（含 limited range、位元深度）→ RGB，再從影像的色彩空間轉到 swapchain 的
    pl_color_repr repr = mapped->repr;
    repr.alpha = PL_ALPHA_NONE;
    pl_shader_decode_color(sh, &repr, nullptr);
    pl_color_space src = mapped->color;
    pl_color_space dst = targetProto->color;
    pl_color_space_infer_map(&src, &dst);
    pl_shader_color_map(sh, nullptr, src, dst, nullptr, false);
    pl_dispatch_params dpar = {};
    dpar.shader = &sh;
    dpar.target = swTex;
    dpar.rect = {0, 0, m_Sw.width, outH};
    if (!pl_dispatch_finish(m_Dp, &dpar)) {
        *why = "dispatch failed";
        return false;
    }
    return true;
}

// §VR-FOVEA-LAYERS：兩眼的中央區（編碼影像裡 1:1 的那一塊）原樣搬到 swapchain 的 y＝top 那一條，左眼在左、右眼在右，
// 各 iw×ih。取樣同 kUnwarpYuvBody（亮度 Catmull-Rom、色度雙線性、libplacebo 的色彩轉換），最後把四邊做 alpha 漸層
// （預乘），quad 疊在 projection 上時邊緣不會有一條硬線
static const char* const kInsetBody = R"GLSL(
vec2 ip = gl_FragCoord.xy - vec2(0.0, vs_top);
float eye = ip.x >= vs_isz.x ? 1.0 : 0.0;
vec2 iq = (ip - vec2(eye * vs_isz.x, 0.0)) / vs_isz;
vec2 ic = eye > 0.5 ? vec2(vs_fv.z, vs_cyr) : vec2(vs_fv.y, vs_fv.w);
vec2 ie = ic * (1.0 - vs_fu) + iq * vs_fu;
vec2 uvn = vec2(eye * 0.5 + 0.5 * ie.x, ie.y);
vec2 lp = vs_crop.xy + uvn * vs_crop.zw;
// 中央區是原樣搬移（1:1）：亮度對齊到最近的像素中心直接取（位移不到半個像素），不做 9 次取樣也不會變糊
float yy = texture(vs_y, (floor(lp) + 0.5) / vs_ysz).r;
vec2 cc = texture(vs_uv, ((lp - vs_csh) / vs_rr) / vs_csz).rg;
color = vec4(yy, cc.x, cc.y, 1.0);
)GLSL";

// 2026-11-10：alpha 預乘要在線性光做。合成器把 swapchain（sRGB）解成線性光再混合（quad layer 的 alpha 當預乘），
// 2.0.118～2.0.120 是直接在 sRGB 編碼值上乘 alpha：解回線性後變成 lin·fa^2.2，比該有的 lin·fa 暗——漸層帶亮度只剩
// 約 80%，配戴時就是中央區外圍一圈暗框。vs_enc*＝1：這趟輸出的是 sRGB 編碼值（SrgbMutable），先解回線性、乘 alpha、
// 再編回去；0：輸出本來就是線性（硬體寫入時才編碼），直接乘
// §PERF-1113：「解回線性 → 乘 alpha → 編回去」不必真的算兩組 vec3 pow。編碼值 s 在冪次段（≥0.04045）時
// enc(dec(s)·a) ＝ (s＋0.055)·a^(1/2.4) − 0.055，三個通道共用一次 a^(1/2.4)；結果掉進 sRGB 的線性段（<0.04045）時
// 該是 12.92·x^2.4（x＝(s＋0.055)·a^(1/2.4)／1.055 ≤ 0.0905），用 x²(0.19920＋2.05522x) 近似（12.92 已乘進係數）；
// s 本身在線性段時就是 s·a。和原本的寫法最大差 0.072／255（只用第一條、不處理線性段會差到 2.75／255，暗場景的
// 漸層外緣會多一圈淡淡的暗邊，所以那一支不能省）。alpha＝1 的像素不動
static const char* const kInsetFeatherBody = R"GLSL(
vec2 fp = gl_FragCoord.xy - vec2(0.0, vs_top2);
float fx = fp.x >= vs_isz2.x ? fp.x - vs_isz2.x : fp.x;
vec2 fq = vec2(fx, fp.y) / vs_isz2;
float fm = min(min(fq.x, 1.0 - fq.x), min(fq.y, 1.0 - fq.y));
float fa = smoothstep(0.0, vs_fe, fm);
if (vs_enc2 > 0.5) {
    if (fa < 1.0) {
        vec3 fs = max(color.rgb, vec3(0.0));
        float fte = pow(fa, 1.0 / 2.4);
        vec3 fsp = fs + 0.055;
        vec3 fhi = fsp * fte - 0.055;
        vec3 fx3 = fsp * (fte * (1.0 / 1.055));
        vec3 fdk = fx3 * fx3 * (2.573664 + 26.553442 * fx3);
        color.rgb = mix(fs * fa, mix(fdk, fhi, step(vec3(0.04045), fhi)), step(vec3(0.04045), fs));
    }
} else {
    color.rgb *= fa;
}
color.a = fa;
)GLSL";

// §VR-FOVEA-TILES（2026-11-10）：解碼出來的畫面和 swapchain 同尺寸、同排法，整張 1:1 搬——亮度取所在像素、色度雙線性
// （4:2:0 的取樣位置照 libplacebo 的平面位移），輸出 (Y, Cb, Cr)，之後接 libplacebo 的色彩轉換
// §VR-SHARPEN（2026-11-20）：亮度做對比自適應銳化（AMD FidelityFX CAS 的做法，MIT；只取上下左右四個鄰點）。
// 配戴拿 Steam 內建串流並排比，碼率追到同一級（100～150 Mbps、QP 3～9）之後仍然「差很多」；兩邊的影像結構相同
// （每眼注視點與全視野各一塊 1152×1152），剩下的差別是 Steam 的客戶端有銳化（使用者的設定 useSharpening=true）、我們沒有。
// 權重跟著局部對比走：平坦或已經很銳利的地方少加，不會把雜訊與壓縮瑕疵一起放大；只動亮度，色度不變。
// 強度 s（鄰點權重 −1/mix(8, 5, s)）：0＝最弱（鄰點權重 −1/8）、1＝最強（−1/5）。跨到隔壁那一塊的鄰點只影響每塊最外圈一個像素：
// 注視點那兩塊的邊緣本來就漸層到透明，全視野那兩塊的邊緣在視野最外側。
//
// §REVIEW-1120：三支 shader（kTilesBody、kTilesVaBody、kTilesSynthBody）共用下面這一段，真幀與補幀合成的那一張
// 銳化完全相同（原本合成的那一張沒有銳化，半速＋補幀時畫面每隔一格交替銳利／柔和）。
// 使用前要先宣告：yy（中心點的亮度）、ya／yb／yd／ye（上、左、右、下四個鄰點）、yk（這個像素的鄰點權重）。
// 黑白位準與權重是編譯期常數（pl_shader_const，見 tilesCasParams／tilesCasConsts），位準是貼圖取樣值的單位：
//   vs_cblk＝黑位準、vs_cscl＝1／(白位準−黑位準)、vs_cwht＝白位準、vs_cww／vs_cwg＝全視野／注視點那排的權重 −1／mix(8, 5, 強度)。
//  - 收斂量照影像實際的範圍算：limited range 的黑是 16/255、白是 235/255，原本當成 0～1，貼近黑白的邊緣不會收斂、
//    暗部幾乎用到最大強度。換成 0＝黑、1＝白再算（full range 時黑＝0、白＝1，和原本的式子相同）。
//  - 結果夾在「標稱範圍」與「這五點原有的範圍」的聯集內：過衝不超出黑白位準，來源本來就超出的值不動。
//  - 全視野那一排（放大約 1.9 倍顯示、量化也比較粗）強度減半，免得把壓縮的方塊邊緣一起加強；注視點那一排維持 0.6。
// §SHARPEN-COST（2026-11-20，推薦二）：原本 vs_cas 是 uniform，每個像素要算一次 mix 與一次倒數（-1/mix(8,5,ysh)），
// 白位準也是 vs_cas.x + 1/vs_cas.y。改成在 CPU 先算好、以編譯期常數交給 shader：
//   - 每個像素少一次 mix 與一次倒數；權重只剩依排選一個常數。
//   - full range（黑＝0、比例＝1）時 (ymn − 0.0)·1.0 會被編譯器（SPIR-V 特化常數 → NIR 常數摺疊）整段消成 ymn 本身。
//   - 數值差別只有 −1/mix(8,5,s) 改在 CPU 用 double 算再轉 float，和 GPU 上 float 算的差 < 1e-6（遠小於 1/255）。
//   - 黑白位準整場不變，libplacebo 只會特化一次 pipeline；位準真的變了（換串流）也只是重新特化一次。
static const char* const kTilesCasCore = R"GLSL(
{
    float ymn = min(yy, min(min(ya, yb), min(yd, ye)));
    float ymx = max(yy, max(max(ya, yb), max(yd, ye)));
    float ylo = (ymn - vs_cblk) * vs_cscl;
    float yhi = (ymx - vs_cblk) * vs_cscl;
    float yamp = sqrt(clamp(min(ylo, 1.0 - yhi) / max(yhi, 1.0e-4), 0.0, 1.0));
    float yw = yamp * yk;
    yy = clamp((yy + (ya + yb + yd + ye) * yw) / (1.0 + 4.0 * yw),
               min(ymn, vs_cblk), max(ymx, vs_cwht));
}
)GLSL";

// 亮度五點的取法（使用前要有 yuv_pos＝中心那個像素的中心座標）。
// 原本的寫法：中心一次 texture()、四個鄰點各一次 textureOffset()＝5 次取樣。補幀那一支（中心是小數座標的雙線性取樣）只能用這一種。
static const char* const kTilesLumaOffset = R"GLSL(
float yy = texture(vs_y, yuv_pos).r;
float ya = textureOffset(vs_y, yuv_pos, ivec2(0, -1)).r;
float yb = textureOffset(vs_y, yuv_pos, ivec2(-1, 0)).r;
float yd = textureOffset(vs_y, yuv_pos, ivec2(1, 0)).r;
float ye = textureOffset(vs_y, yuv_pos, ivec2(0, 1)).r;
)GLSL";

// §SHARPEN-COST（2026-11-20，推薦一）：真幀的兩支（中心點一定在像素中心）改成兩次 textureGather＝2 次取樣。
// 記號：中心像素的整數索引是 (i, j)，yuv_pos＝((i+0.5)/W, (j+0.5)/H)。Vulkan／GLSL 的 gather 在座標 (u, v) 取
//   i0＝floor(u·W − 0.5)、j0＝floor(v·H − 0.5)、i1＝i0+1、j1＝j0+1，回傳 (x, y, z, w)＝((i0,j1), (i1,j1), (i1,j0), (i0,j0)) 的第 0 個分量。
//   - yg0 在 yuv_pos − 1/4 像素：u·W − 0.5＝i − 0.25 → i0＝i−1、i1＝i；j 同理 j0＝j−1、j1＝j。
//       x＝(i−1, j)＝左（textureOffset(−1,0)）→ yb；y＝(i, j)＝中心 → yy；z＝(i, j−1)＝上（textureOffset(0,−1)）→ ya；w＝(i−1, j−1) 不用。
//   - yg1 在 yuv_pos + 1/4 像素：u·W − 0.5＝i + 0.25 → i0＝i、i1＝i+1；j0＝j、j1＝j+1。
//       x＝(i, j+1)＝下（textureOffset(0,1)）→ ye；z＝(i+1, j)＝右（textureOffset(1,0)）→ yd；w＝(i, j) 又是中心；y＝(i+1, j+1) 不用。
//   「上下」是貼圖的索引方向（j−1／j+1），和 textureOffset 的 ivec2 同一個座標系，不必管畫面有沒有翻轉。
// 偏移用 ±1/4 像素而不是剛好落在像素邊界：頂點屬性內插與硬體座標換算有捨入誤差（子像素精度保證至少 1/16 像素），
// 落在邊界上可能選錯格；1/4 的餘量遠大於誤差，floor 的結果一定是上面那組索引。
// 為什麼和原本逐位元相同：gather 回傳的是原始 texel，不做濾波（與 sampler 的 filter 無關，VA 版綁最近點也一樣）。
//   原本 VA 版是最近點取樣、kTilesBody 版是雙線性但座標正好在像素中心（座標誤差遠小於子像素精度，權重量化後是 0／1），
//   兩者取到的都是同一個 texel 的原值；textureOffset 的偏移是整數像素，取到的也是鄰格原值。
// 邊界：每塊最外圈取到隔壁那一塊的那一圈，在貼圖裡就是相鄰的 texel，兩種寫法讀的是同一格；整張貼圖的最外圈用 CLAMP，
//   gather 對 2×2 的每個索引各自套 address mode（夾到 0～W−1），和 textureOffset 超出時夾回邊緣取到的值相同。
// textureGather 不帶 offset 是 GLSL 400／ESSL 310 的核心功能，不需要 shaderImageGatherExtended（那只管 textureGatherOffset(s)）。
static const char* const kTilesLumaGather = R"GLSL(
vec2 yq = 0.25 / vec2(textureSize(vs_y, 0));
vec4 yg0 = textureGather(vs_y, yuv_pos - yq);
vec4 yg1 = textureGather(vs_y, yuv_pos + yq);
float yy = yg0.y;
float ya = yg0.z;
float yb = yg0.x;
float yd = yg1.z;
float ye = yg1.x;
)GLSL";

// --vr-sharpen off（dev）：只取中心點，四個鄰點與整段 CAS 都不進 shader（量銳化本身的成本，不是只把強度設 0）
static const char* const kTilesLumaPlain = R"GLSL(
float yy = texture(vs_y, yuv_pos).r;
)GLSL";

// 真幀那兩支亮度的三種取法（索引就是這個 enum）
enum TilesLuma { kTilesLumaUseGather = 0, kTilesLumaUseOffset = 1, kTilesLumaUseOff = 2 };

static std::string tilesBodyWith(const char* head, int luma, const char* tail)
{
    std::string s(head);
    if (luma == kTilesLumaUseOff) {
        s += kTilesLumaPlain;
    }
    else {
        s += luma == kTilesLumaUseGather ? kTilesLumaGather : kTilesLumaOffset;
        // vs_gzy＝注視點那一排從第幾列像素開始（上排是全視野）
        s += "float yk = gl_FragCoord.y < vs_gzy ? vs_cww : vs_cwg;\n";
        s += kTilesCasCore;
    }
    s += tail;
    return s;
}

static const char* const kTilesHead = R"GLSL(
vec2 lp = vs_crop.xy + gl_FragCoord.xy;
vec2 yuv_pos = (floor(lp) + 0.5) / vs_ysz;
)GLSL";
static const char* const kTilesTail = R"GLSL(
vec2 cc = texture(vs_uv, ((lp - vs_csh) / vs_rr) / vs_csz).rg;
color = vec4(yy, cc.x, cc.y, 1.0);
)GLSL";

// §PERF-1113：同 kTilesBody，取樣座標改由頂點屬性內插（vs_yc＝亮度、vs_cc＝色度，四個角在 renderTiles 算好）。
// 兩個座標都是像素位置的一次函數，不必每像素算；座標直接來自內插值，GPU 也能在 shader 開始前先取樣。
// 亮度用最近點取樣（vs_y 在這一版綁的是最近點），取到的就是原本 floor()＋0.5 的那一個像素
static const char* const kTilesVaHead = R"GLSL(
vec2 yuv_pos = vs_yc;
)GLSL";
static const char* const kTilesVaTail = R"GLSL(
vec2 cc = texture(vs_uv, vs_cc).rg;
color = vec4(yy, cc.x, cc.y, 1.0);
)GLSL";

static const std::string kTilesBody[3] = {tilesBodyWith(kTilesHead, kTilesLumaUseGather, kTilesTail),
                                          tilesBodyWith(kTilesHead, kTilesLumaUseOffset, kTilesTail),
                                          tilesBodyWith(kTilesHead, kTilesLumaUseOff, kTilesTail)};
static const std::string kTilesVaBody[3] = {tilesBodyWith(kTilesVaHead, kTilesLumaUseGather, kTilesVaTail),
                                            tilesBodyWith(kTilesVaHead, kTilesLumaUseOffset, kTilesVaTail),
                                            tilesBodyWith(kTilesVaHead, kTilesLumaUseOff, kTilesVaTail)};

// §REVIEW-1120：kTilesCasCore 的黑白位準。亮度貼圖的取樣值不一定是 0～1 對到黑～白：limited range 的黑白位準是 16／235
// （8 bit），高位元深度放在 16 bit 貼圖裡時還有位移與比例。照 libplacebo 自己轉換時用的同一套規則換算
// （pl_color_repr_normalize 回傳「取樣值要乘多少才是正規化的碼值」，levels 未標示時 pl_color_levels_guess 對 YCbCr 猜 limited）。
static const float kTilesSharpGaze = 0.6f;   // 注視點那一排：11-20 配戴確認過的強度，不要動
static const float kTilesSharpWhole = 0.3f;  // 全視野那一排：一半
struct TilesCas {
    float black;   // 黑位準（取樣值單位）
    float scale;   // 1／(白位準−黑位準)
    float white;   // 白位準（取樣值單位）＝原本 shader 裡的 black + 1/scale
    float wWhole;  // 全視野那排的鄰點權重 −1／mix(8, 5, kTilesSharpWhole)
    float wGaze;   // 注視點那排的鄰點權重 −1／mix(8, 5, kTilesSharpGaze)
};
static TilesCas tilesCasParams(const pl_frame* mapped)
{
    pl_color_repr r = mapped->repr;
    float scale = pl_color_repr_normalize(&r);
    if (!(scale > 0.0f)) {
        scale = 1.0f;
    }
    double black = 0.0, white = 1.0;
    if (pl_color_levels_guess(&mapped->repr) == PL_COLOR_LEVELS_LIMITED) {
        // normalize 之後碼值以 sample_depth 為準（它把 color_depth 改成 sample_depth）；沒有位元深度資訊時當 8 bit
        const int depth = (std::min)((std::max)(r.bits.color_depth > 0 ? r.bits.color_depth : 8, 8), 16);
        const double maxCode = static_cast<double>((1 << depth) - 1);
        const double unit = static_cast<double>(1 << (depth - 8));
        black = 16.0 * unit / maxCode;
        white = 235.0 * unit / maxCode;
    }
    // GLSL mix(x, y, a)＝x·(1−a)＋y·a
    const auto weight = [](double s) { return static_cast<float>(-1.0 / (8.0 * (1.0 - s) + 5.0 * s)); };
    TilesCas c;
    c.black = static_cast<float>(black / scale);
    c.scale = static_cast<float>(scale / (white - black));
    c.white = static_cast<float>(white / scale);  // full range：0／1 → 黑 0.0、白 1.0、比例 1.0，都是精確值
    c.wWhole = weight(kTilesSharpWhole);
    c.wGaze = weight(kTilesSharpGaze);
    return c;
}

// kTilesCasCore 用的五個編譯期常數（名字不能和同一支 shader 裡其他段的變數相同）。data 指向 c，c 要活到 pl_dispatch_finish 之後
static void tilesCasConsts(const TilesCas& c, pl_shader_const out[5])
{
    const char* const names[5] = {"vs_cblk", "vs_cscl", "vs_cwht", "vs_cww", "vs_cwg"};
    const float* const data[5] = {&c.black, &c.scale, &c.white, &c.wWhole, &c.wGaze};
    for (int i = 0; i < 5; i++) {
        out[i] = {};
        out[i].type = PL_VAR_FLOAT;
        out[i].name = names[i];
        out[i].data = data[i];
        out[i].compile_time = true;
    }
}

// 分塊畫面直接讀 YUV 時的一張來源影像：單顯卡一張（左右並排）、一卡一眼兩張（每隻眼一張、各畫一趟）。
// casConst 裡的指標指向自己的 cas，所以填好之後不可以搬動或複製
struct TileSrc {
    const pl_frame* f = nullptr;
    pl_tex y = nullptr;
    pl_tex c = nullptr;
    float crop[4] = {};
    float ysz[2] = {}, csz[2] = {}, rr[2] = {}, csh[2] = {};
    TilesCas cas = {};  // §REVIEW-1120：銳化用的黑白位準與兩排的權重
    pl_shader_const casConst[5] = {};
    VrDualEye::TileEyePass g = {};
    TileSrc() = default;
    TileSrc(const TileSrc&) = delete;
    TileSrc& operator=(const TileSrc&) = delete;
};

// 這張影像能不能直接讀：「亮度一個平面＋CbCr 交錯一個平面」。nullptr＝可以，否則是原因
static const char* tilePlanesWhy(const pl_frame* f)
{
    if (f->num_planes != 2 || f->planes[0].texture == nullptr || f->planes[1].texture == nullptr) {
        return "not two planes";
    }
    const pl_plane& py = f->planes[0];
    const pl_plane& pc = f->planes[1];
    if (py.components != 1 || py.component_mapping[0] != PL_CHANNEL_Y || pc.components != 2 ||
        pc.component_mapping[0] != PL_CHANNEL_CB || pc.component_mapping[1] != PL_CHANNEL_CR) {
        return "plane layout is not Y + CbCr";
    }
    if (!pl_color_system_is_ycbcr_like(f->repr.sys)) {
        return "colour system is not YCbCr";
    }
    const pl_tex ty = py.texture;
    const pl_tex tc = pc.texture;
    if (!(ty->params.format->caps & PL_FMT_CAP_LINEAR) || !(tc->params.format->caps & PL_FMT_CAP_LINEAR) ||
        !ty->params.sampleable || !tc->params.sampleable) {
        return "planes are not linearly sampleable";
    }
    return nullptr;
}

// f 要先過 tilePlanesWhy()。e／n＝第幾張影像、一共幾張
static void fillTileSrc(TileSrc* s, const pl_frame* f, int e, int n, int tw, int th)
{
    const pl_plane& pc = f->planes[1];
    s->f = f;
    s->y = f->planes[0].texture;
    s->c = pc.texture;
    s->ysz[0] = static_cast<float>(s->y->params.w);
    s->ysz[1] = static_cast<float>(s->y->params.h);
    s->csz[0] = static_cast<float>(s->c->params.w);
    s->csz[1] = static_cast<float>(s->c->params.h);
    s->crop[0] = f->crop.x0;
    s->crop[1] = f->crop.y0;
    s->crop[2] = f->crop.x1 - f->crop.x0;
    s->crop[3] = f->crop.y1 - f->crop.y0;
    if (s->crop[2] <= 0.0f || s->crop[3] <= 0.0f) {
        s->crop[0] = 0.0f;  // 沒給範圍＝（這隻眼自己的）整張貼圖
        s->crop[1] = 0.0f;
        s->crop[2] = s->ysz[0];
        s->crop[3] = s->ysz[1];
    }
    s->rr[0] = std::round(s->ysz[0] / s->csz[0]);
    s->rr[1] = std::round(s->ysz[1] / s->csz[1]);
    s->csh[0] = pc.shift_x;
    s->csh[1] = pc.shift_y;
    s->cas = tilesCasParams(f);
    tilesCasConsts(s->cas, s->casConst);  // §SHARPEN-COST：編譯期常數（推薦二）
    s->g = VrDualEye::tileEyePass(e, n, tw, th, s->crop, s->ysz, s->csz, s->rr, s->csh);
}

// --vr-sharpen（dev，§SHARPEN-COST）：0＝開（能 gather 就用 gather，預設）、1＝開但固定用原本的 textureOffset（A/B 用）、
// 2＝關（真的不取鄰點、不跑 CAS；補幀那張也關）、3＝開但補的那張不補雙線性吃掉的細節（§VR-SYNTH-DEBLUR 的 A/B）。命令列寫進 StreamingPreferences（不存設定），這裡第一次用到時讀一次
static int readSharpenMode()
{
    const StreamingPreferences* prefs = StreamingPreferences::get();
    const int m = prefs != nullptr ? prefs->vrSharpenMode : 0;
    return m >= 0 && m <= 3 ? m : 0;
}

// 下排注視點那兩塊的邊緣漸層，照 Steam 自己的 OpenXR 客戶端（Quest 版 Steam Link，libvrlink_scene.so 內嵌的 GLSL）：
//   alpha = pow(1.05 − 1.06·(|2dx|^10 + |2dy|^10), 1.5)，dx、dy＝離那一塊中心的距離（0～0.5）
// ＝指數 10 的圓角方形：離中心 74% 半寬以內是 1，到邊緣降到 0（圓角只丟掉約 1.4% 的像素）。上排全視野 alpha＝1。
// 預乘在線性光做（見 kInsetFeatherBody 上面的說明；不真的解碼再編碼的寫法也在那裡）。tb＝還沒取 1.5 次方的值：
// alpha＝tb·sqrt(tb)、alpha^(1/2.4)＝tb^0.625。要不要處理用 tb 判斷（clamp 出來的 1.0 是精確值）
static const char* const kTilesMaskBody = R"GLSL(
float ta = 1.0;
vec2 tp = gl_FragCoord.xy - vec2(0.0, vs_ttop + vs_tile.y);
if (tp.y >= 0.0) {
    float tx = tp.x >= vs_tile.x ? tp.x - vs_tile.x : tp.x;
    vec2 td = abs(vec2(tx, tp.y) / vs_tile - 0.5) * 2.0;
    vec2 td2 = td * td;
    vec2 td4 = td2 * td2;
    vec2 td10 = td4 * td4 * td2;
    float tb = clamp(1.05 - 1.06 * (td10.x + td10.y), 0.0, 1.0);
    if (tp.x >= 2.0 * vs_tile.x) {
        tb = 0.0;
    }
    if (tb < 1.0) {
        ta = tb * sqrt(tb);
        if (vs_enc > 0.5) {
            vec3 ts = max(color.rgb, vec3(0.0));
            float tte = pow(tb, 0.625);
            vec3 tsp = ts + 0.055;
            vec3 thi = tsp * tte - 0.055;
            vec3 tx3 = tsp * (tte * (1.0 / 1.055));
            vec3 tdk = tx3 * tx3 * (2.573664 + 26.553442 * tx3);
            color.rgb = mix(ts * ta, mix(tdk, thi, step(vec3(0.04045), thi)), step(vec3(0.04045), ts));
        } else {
            color.rgb *= ta;
        }
    }
}
color.a = ta;
)GLSL";

bool XrVideo::renderInsets(pl_frame* mapped, pl_tex swTex, int top, int iw, int ih, const float fv[4], float cyR, float u0)
{
    // §REVIEW-1119：沒開補幀時 init() 不建 m_Dp。pl_dispatch_create 失敗時 renderUnwarp 退回
    // pl_render_image 仍回傳成功，呼叫端還是會進來。空的 m_Dp 進 pl_dispatch_begin 會解參考。
    if (m_Dp == nullptr) {
        return false;
    }
    if (mapped->num_planes != 2 || mapped->planes[0].texture == nullptr || mapped->planes[1].texture == nullptr) {
        return false;
    }
    PlaneUse planes(this, mapped);
    const pl_plane& pc = mapped->planes[1];
    const pl_tex ty = mapped->planes[0].texture;
    const pl_tex tc = pc.texture;
    const float yw = static_cast<float>(ty->params.w);
    const float yh = static_cast<float>(ty->params.h);
    const float cw = static_cast<float>(tc->params.w);
    const float ch = static_cast<float>(tc->params.h);
    float crop[4] = {mapped->crop.x0, mapped->crop.y0, mapped->crop.x1 - mapped->crop.x0, mapped->crop.y1 - mapped->crop.y0};
    if (crop[2] <= 0.0f || crop[3] <= 0.0f) {
        crop[0] = 0.0f;
        crop[1] = 0.0f;
        crop[2] = yw;
        crop[3] = yh;
    }
    float ysz[2] = {yw, yh};
    float csz[2] = {cw, ch};
    float rr[2] = {std::round(yw / cw), std::round(yh / ch)};
    float csh[2] = {pc.shift_x, pc.shift_y};
    float fvv[4] = {fv[0], fv[1], fv[2], fv[3]};
    float cyr = cyR;
    float fu = u0;
    float topF = static_cast<float>(top);
    float isz[2] = {static_cast<float>(iw), static_cast<float>(ih)};
    // 漸層寬度＝中央區邊長的 20%（11-10 配戴：8% 接縫太明顯，中央 1:1 與周邊的密度差約 4.5 倍、8% 只有約 3°
    // 就換過去；20% 約 8°，完全清晰的範圍仍有中央區的 60%，眼動追蹤下約 ±12°）
    float fe = 0.20f;

    pl_shader sh = pl_dispatch_begin(m_Dp);
    pl_shader_desc dd[2] = {sampledTex("vs_y", ty), sampledTex("vs_uv", tc)};
    pl_shader_var vv[10] = {};
    vv[0].var = pl_var_float("vs_top");
    vv[0].data = &topF;
    vv[1].var = pl_var_vec2("vs_isz");
    vv[1].data = isz;
    vv[2].var = pl_var_vec4("vs_fv");
    vv[2].data = fvv;
    vv[3].var = pl_var_float("vs_cyr");
    vv[3].data = &cyr;
    vv[4].var = pl_var_float("vs_fu");
    vv[4].data = &fu;
    vv[5].var = pl_var_vec4("vs_crop");
    vv[5].data = crop;
    vv[6].var = pl_var_vec2("vs_ysz");
    vv[6].data = ysz;
    vv[7].var = pl_var_vec2("vs_csz");
    vv[7].data = csz;
    vv[8].var = pl_var_vec2("vs_rr");
    vv[8].data = rr;
    vv[9].var = pl_var_vec2("vs_csh");
    vv[9].data = csh;
    for (pl_shader_var& v : vv) {
        v.dynamic = true;
    }
    pl_custom_shader cs = {};
    cs.description = "viple vr fovea centre";
    cs.header = kCatromYHeader;
    cs.body = kInsetBody;
    cs.input = PL_SHADER_SIG_NONE;
    cs.output = PL_SHADER_SIG_COLOR;
    cs.descriptors = dd;
    cs.num_descriptors = 2;
    cs.variables = vv;
    cs.num_variables = 10;
    if (!pl_shader_custom(sh, &cs)) {
        pl_dispatch_abort(m_Dp, &sh);
        return false;
    }
    pl_color_repr repr = mapped->repr;
    repr.alpha = PL_ALPHA_NONE;
    pl_shader_decode_color(sh, &repr, nullptr);
    pl_color_space src = mapped->color;
    pl_color_space dst = pl_color_space_srgb;
    if (m_Mode != TargetMode::SrgbMutable) {
        dst.transfer = PL_COLOR_TRC_LINEAR;
    }
    pl_color_space_infer_map(&src, &dst);
    pl_shader_color_map(sh, nullptr, src, dst, nullptr, false);
    float enc2 = m_Mode == TargetMode::SrgbMutable ? 1.0f : 0.0f;  // 輸出是 sRGB 編碼值 → 預乘前先解回線性
    pl_shader_var fvar[4] = {};
    fvar[0].var = pl_var_float("vs_top2");
    fvar[0].data = &topF;
    fvar[1].var = pl_var_vec2("vs_isz2");
    fvar[1].data = isz;
    fvar[2].var = pl_var_float("vs_fe");
    fvar[2].data = &fe;
    fvar[3].var = pl_var_float("vs_enc2");
    fvar[3].data = &enc2;
    for (pl_shader_var& v : fvar) {
        v.dynamic = true;
    }
    pl_custom_shader fs = {};
    fs.description = "viple vr fovea centre feather";
    fs.body = kInsetFeatherBody;
    fs.input = PL_SHADER_SIG_COLOR;
    fs.output = PL_SHADER_SIG_COLOR;
    fs.variables = fvar;
    fs.num_variables = 4;
    if (!pl_shader_custom(sh, &fs)) {
        pl_dispatch_abort(m_Dp, &sh);
        return false;
    }
    pl_dispatch_params dpar = {};
    dpar.shader = &sh;
    dpar.target = swTex;
    dpar.rect = {0, top, 2 * iw, top + ih};
    if (!m_LoggedInset) {
        m_LoggedInset = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FOVEA] centre layers: %dx%d per eye at y=%d (u0=%.3f a=%.3f) under a %dx%d periphery",
                    iw, ih, top, static_cast<double>(u0), static_cast<double>(fv[0]), m_Sw.width, top);
    }
    return pl_dispatch_finish(m_Dp, &dpar);
}

// §VR-FOVEA-TILES：見 kTilesBody／kTilesMaskBody。只處理「亮度一個平面＋CbCr 交錯一個平面」（同 renderUnwarpYuv），
// 其他排法回 false，呼叫端改用一般轉換（畫面一樣對，只是注視點那塊沒有漸層）。
// §VR-DUAL-TILES-YUV（2026-12-20）：一卡一眼（m_DualRight 有值）時同一支 shader 每隻眼跑一趟，各綁自己的平面、各畫自己那一欄
// （見 VrDualEye::tileEyePass）。兩眼都檢查過才開始畫，有一隻眼畫失敗就算整張失敗
bool XrVideo::renderTiles(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int tw, int th, const char** why)
{
    if (m_Dp == nullptr) {
        m_Dp = pl_dispatch_create(m_Log, m_Vulkan->gpu);  // 沒開合成時 init() 不會建
        if (m_Dp != nullptr && m_Config.passTimers) {
            pl_dispatch_callback(m_Dp, this, &XrVideo::passInfoCb);  // §VR-PASS
        }
    }
    if (m_Dp == nullptr) {
        *why = "no dispatch";
        return false;
    }
    const pl_frame* const eyes[2] = {mapped, m_DualRight};
    const int n = m_DualRight != nullptr ? 2 : 1;
    TileSrc src[2];
    for (int e = 0; e < n; e++) {
        if (const char* bad = tilePlanesWhy(eyes[e])) {
            *why = bad;
            return false;
        }
        fillTileSrc(&src[e], eyes[e], e, n, tw, th);
        if (n > 1 && !VrDualEye::eyeCoversTiles(src[e].crop[2], src[e].crop[3], tw, th)) {
            *why = "an eye picture is smaller than its tiles";
            return false;
        }
    }
    PlaneUse planes(this, mapped);
    float tile[2] = {static_cast<float>(tw), static_cast<float>(th)};
    float enc = m_Mode == TargetMode::SrgbMutable ? 1.0f : 0.0f;
    float gzy = tile[1];          // 注視點那一排從這一列開始（這一趟從 swapchain 的 (0,0) 畫起）
    if (m_SharpenMode < 0) {
        m_SharpenMode = readSharpenMode();
    }
    if (!m_LoggedTiles) {
        m_LoggedTiles = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FOVEA] tiles: %dx%d per tile, frame %dx%d -> swapchain %dx%d 1:1 (whole view on top, gaze tiles below with a rounded soft edge; "
                    "luma sharpened: whole view %.2f, gaze %.2f, black %.4f white %.4f, synthesized frames too%s); "
                    "luma %dx%d chroma %dx%d crop %.0f,%.0f chroma shift %.2f,%.2f sys=%d levels=%d",
                    tw, th, static_cast<int>(src[0].crop[2]), static_cast<int>(src[0].crop[3]), m_Sw.width, m_Sw.height,
                    static_cast<double>(kTilesSharpWhole), static_cast<double>(kTilesSharpGaze),
                    static_cast<double>(src[0].cas.black), static_cast<double>(src[0].cas.white),
                    m_SharpenMode == 2 ? " - OFF by --vr-sharpen off" : "", src[0].y->params.w, src[0].y->params.h,
                    src[0].c->params.w, src[0].c->params.h, src[0].crop[0], src[0].crop[1], src[0].csh[0], src[0].csh[1],
                    static_cast<int>(mapped->repr.sys),
                    static_cast<int>(mapped->repr.levels));
    }

    // §SHARPEN-COST：亮度五點用哪一種取法。gatherWhy＝不用 gather 的原因（nullptr＝用 gather）
    int luma = kTilesLumaUseGather;
    const char* gatherWhy = nullptr;
    {
        const pl_glsl_version& gv = m_Vulkan->gpu->glsl;
        if (m_SharpenMode == 2) {
            luma = kTilesLumaUseOff;
            gatherWhy = "sharpening off (--vr-sharpen off)";
        }
        else if (m_SharpenMode == 1) {
            gatherWhy = "forced by --vr-sharpen offset";
        }
        else if (m_TilesGatherFailed) {
            gatherWhy = "the gather pass failed earlier in this session";
        }
        else if (!src[0].y->params.format->gatherable || (n > 1 && !src[1].y->params.format->gatherable)) {
            // libplacebo 的 pl_fmt.gatherable：這個格式能不能 textureGather()（Vulkan 後端照 format feature 判斷）
            gatherWhy = "luma format is not gatherable";
        }
        else if (gv.version < (gv.gles ? 310 : 400)) {
            gatherWhy = "GLSL version below 400 / ESSL 310";
        }
        if (gatherWhy != nullptr && luma == kTilesLumaUseGather) {
            luma = kTilesLumaUseOffset;
        }
    }

    // §PERF-1113：取樣座標在四個角算好、交給頂點屬性內插（見 kTilesVaBody；四個角在 VrDualEye::tileEyePass 算）。
    // 拿不到頂點格式、或這一版失敗過，就用原本每像素算座標的 kTilesBody
    const pl_fmt vaFmt = m_TilesVaFailed ? nullptr : pl_find_vertex_fmt(m_Vulkan->gpu, PL_FMT_FLOAT, 2);

    // 畫一張來源（單顯卡：整個 packed；一卡一眼：一隻眼那一欄）。回傳 nullptr＝畫好了，否則是失敗的原因
    // lumaSel＝亮度的取法（TilesLuma）
    const auto drawSrc = [&](TileSrc& s, bool useVa, int lumaSel) -> const char* {
        const bool withCas = lumaSel != kTilesLumaUseOff;
        pl_shader sh = pl_dispatch_begin(m_Dp);
        pl_shader_desc dd[2] = {sampledTex("vs_y", s.y), sampledTex("vs_uv", s.c)};
        // 前五個只有每像素算座標的那一版用；最後一個（vs_gzy，分排）只有銳化開著時用
        pl_shader_var vv[6] = {};
        vv[0].var = pl_var_vec4("vs_crop");
        vv[0].data = s.g.crop;
        vv[1].var = pl_var_vec2("vs_ysz");
        vv[1].data = s.ysz;
        vv[2].var = pl_var_vec2("vs_csz");
        vv[2].data = s.csz;
        vv[3].var = pl_var_vec2("vs_rr");
        vv[3].data = s.rr;
        vv[4].var = pl_var_vec2("vs_csh");
        vv[4].data = s.csh;
        vv[5].var = pl_var_float("vs_gzy");
        vv[5].data = &gzy;
        for (pl_shader_var& v : vv) {
            v.dynamic = true;
        }
        pl_shader_va va[2] = {};
        pl_custom_shader cs = {};
        cs.description = "viple vr fovea unwarp tiles";  // PassStats 照 "fovea unwarp" 歸到 unwarp（沿用同一格，方便和之前的數字比）
        cs.input = PL_SHADER_SIG_NONE;
        cs.output = PL_SHADER_SIG_COLOR;
        cs.descriptors = dd;
        cs.num_descriptors = 2;
        if (withCas) {
            cs.constants = s.casConst;
            cs.num_constants = 5;
        }
        if (useVa) {
            dd[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;  // 亮度取所在的那一個像素，內插的捨入誤差不會混進隔壁
            va[0].attr.name = "vs_yc";
            va[0].attr.fmt = vaFmt;
            va[1].attr.name = "vs_cc";
            va[1].attr.fmt = vaFmt;
            for (int i = 0; i < 4; i++) {
                va[0].data[i] = s.g.vaY[i];
                va[1].data[i] = s.g.vaC[i];
            }
            cs.body = kTilesVaBody[lumaSel].c_str();
            cs.vertex_attribs = va;
            cs.num_vertex_attribs = 2;
            cs.variables = &vv[5];
            cs.num_variables = withCas ? 1 : 0;
        }
        else {
            cs.body = kTilesBody[lumaSel].c_str();
            cs.variables = vv;
            cs.num_variables = withCas ? 6 : 5;
        }
        if (!pl_shader_custom(sh, &cs)) {
            pl_dispatch_abort(m_Dp, &sh);
            return "custom shader rejected";
        }
        // 和 pl_render_image 同一套：YCbCr（含 limited range、位元深度）→ RGB，再從影像的色彩空間轉到 swapchain 的
        pl_color_repr repr = s.f->repr;
        repr.alpha = PL_ALPHA_NONE;
        pl_shader_decode_color(sh, &repr, nullptr);
        pl_color_space from = s.f->color;
        pl_color_space dst = targetProto->color;
        pl_color_space_infer_map(&from, &dst);
        pl_shader_color_map(sh, nullptr, from, dst, nullptr, false);
        float ttop = 0.0f;
        pl_shader_var mv[3] = {};
        mv[0].var = pl_var_vec2("vs_tile");
        mv[0].data = tile;
        mv[1].var = pl_var_float("vs_enc");
        mv[1].data = &enc;
        mv[2].var = pl_var_float("vs_ttop");
        mv[2].data = &ttop;
        for (pl_shader_var& v : mv) {
            v.dynamic = true;
        }
        pl_custom_shader ms = {};
        ms.description = "viple vr fovea tiles mask";
        ms.body = kTilesMaskBody;
        ms.input = PL_SHADER_SIG_COLOR;
        ms.output = PL_SHADER_SIG_COLOR;
        ms.variables = mv;
        ms.num_variables = 3;
        if (!pl_shader_custom(sh, &ms)) {
            pl_dispatch_abort(m_Dp, &sh);
            return "mask shader rejected";
        }
        pl_dispatch_params dpar = {};
        dpar.shader = &sh;
        dpar.target = swTex;
        // 只寫這一張影像的範圍（開著補幀時 swapchain 是兩倍高，下半是合成的那一張）
        dpar.rect = {s.g.real.x0, s.g.real.y0, s.g.real.x1, s.g.real.y1};
        if (!pl_dispatch_finish(m_Dp, &dpar)) {
            return "dispatch failed";
        }
        return nullptr;
    };
    // 兩隻眼都畫才算畫好。換一種寫法重畫時也是兩隻眼一起：左右的取樣與銳化不可以不同（沒有混色，重畫直接蓋過）
    const auto drawPass = [&](bool useVa, int lumaSel) -> const char* {
        for (int e = 0; e < n; e++) {
            if (const char* bad = drawSrc(src[e], useVa, lumaSel)) {
                return bad;
            }
        }
        return nullptr;
    };

    // §SHARPEN-COST：用 gather 畫不出來時，同一種座標來源改用原本的 textureOffset 再畫一次。那一次成功＝問題出在 gather，
    // 整場不再試（照 m_TilesVaFailed 的做法）；兩種都失敗＝不是 gather 的問題，交給外層換座標來源（那邊仍會先試 gather）
    const auto drawLuma = [&](bool useVa) -> const char* {
        if (luma != kTilesLumaUseGather) {
            return drawPass(useVa, luma);
        }
        const char* gErr = drawPass(useVa, kTilesLumaUseGather);
        if (gErr == nullptr) {
            return nullptr;
        }
        const char* oErr = drawPass(useVa, kTilesLumaUseOffset);
        if (oErr != nullptr) {
            return oErr;
        }
        m_TilesGatherFailed = true;
        luma = kTilesLumaUseOffset;
        gatherWhy = "the gather pass failed";
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-SHARPEN] tiles: textureGather pass failed (%s) - luma neighbours fetched with textureOffset for this session", gErr);
        return nullptr;
    };
    // 場次開始畫成功的第一張印一次：這一場真幀的亮度用哪一種取法
    const auto logLuma = [&]() {
        if (m_LoggedSharpen) {
            return;
        }
        m_LoggedSharpen = true;
        if (luma == kTilesLumaUseGather) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SHARPEN] tiles: luma centre + 4 neighbours via 2x textureGather (real frames; synthesized frames keep 5x textureOffset)");
        }
        else if (luma == kTilesLumaUseOffset) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SHARPEN] tiles: luma centre + 4 neighbours via 5 samples (textureOffset): %s", gatherWhy != nullptr ? gatherWhy : "?");
        }
        else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-SHARPEN] tiles: luma sharpening OFF (--vr-sharpen off): centre sample only, no neighbour fetch, real and synthesized frames");
        }
    };

    if (!m_TilesVaFailed) {
        // 拿不到頂點格式也當成這一版失敗：記下來，之後每格不必再查格式表，log 也留得下原因
        const char* vaErr = vaFmt != nullptr ? drawLuma(true) : "no vertex format";
        if (vaErr == nullptr) {
            if (!m_LoggedTilesVa) {
                m_LoggedTilesVa = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-FOVEA] tiles: sampling positions come from vertex attributes (interpolated from the four corners)");
            }
            logLuma();
            return true;
        }
        // 這一版畫不出來：整場改回每像素算座標，這一張馬上用那一版重畫（一卡一眼時左眼可能已經寫過，整張蓋掉）
        m_TilesVaFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FOVEA] tiles: vertex-attribute sampling positions not used (%s) - computing them per pixel as before", vaErr);
    }
    const char* err = drawLuma(false);
    if (err != nullptr) {
        *why = err;
        return false;
    }
    logLuma();
    return true;
}

// §VR-SYNTH＋§VR-FOVEA-TILES（2026-11-11）：分塊畫面的補幀。位移場只從上排（兩眼的全視野，沒有幾何變形）估；
// 縮圖直接從亮度平面縮（灰階就夠比對），不經過 RGB 的中間圖。
static const char* const kTilesDownBody = R"GLSL(
vec2 osz = vec2(textureSize(vs_ref, 0));
vec2 c = vs_crop.xy + gl_FragCoord.xy / osz * vs_crop.zw;
float acc = 0.0;
for (int j = 0; j < 4; j++) {
    for (int i = 0; i < 4; i++) {
        acc += texture(vs_y, (c + (vec2(float(i), float(j)) * 2.0 - 3.0)) / vs_ysz).r;
    }
}
color = vec4(vec3(acc / 16.0), 1.0);
)GLSL";

// 合成的那一張（寫在 swapchain 下半，排法和上半一樣）：每一塊各自把這一張沿位移場往前推半個串流週期。
// 位移場的座標是上排（兩眼並排）的 UV。全視野那塊的像素直接對到它；注視點那塊的像素先換成它在該眼全視野裡的位置
// （vs_org＝那一塊左上角的算圖像素、vs_rsz＝每眼算圖尺寸），位移再乘回算圖像素。取樣不離開自己那一塊。
// 位移的平滑與物體邊緣的處理照 kCombineBody。輸出 (Y, Cb, Cr)。
// §REVIEW-1120：取樣的是和真幀同一張亮度貼圖（還沒轉 RGB），所以在位移後的位置做同一段銳化（kTilesCasCore）；
// 中心點是雙線性取樣，四個鄰點是同一個座標各偏一個像素。位移是 0 時（靜止畫面）取到的五點和真幀完全相同。
// 鄰點最多跨到隔壁那一塊一個像素，和真幀一樣（sp 已經夾在自己那一塊內）。
// §SHARPEN-COST：這一支維持 5 次 textureOffset（中心是小數座標的雙線性，五點合起來是 4×4 去掉四角，gather 要 4 次還要自己
// 算雙線性，不划算），只套推薦二（黑白位準與權重改成編譯期常數）。
static const std::string kTilesSynthHead = std::string(R"GLSL(
vec2 fc = gl_FragCoord.xy - vec2(0.0, vs_stop);
bool gaze = fc.y >= vs_stile.y;
bool right = fc.x >= vs_stile.x;
vec2 tp = vec2(right ? fc.x - vs_stile.x : fc.x, gaze ? fc.y - vs_stile.y : fc.y);
vec2 ev = gaze ? ((right ? vs_org.zw : vs_org.xy) + tp) / vs_rsz : tp / vs_stile;
vec2 uv = vec2((right ? 0.5 : 0.0) + 0.5 * clamp(ev.x, 0.0, 1.0), clamp(ev.y, 0.0, 1.0));
vec2 tsz = vec2(2.0 * vs_stile.x, vs_stile.y);
vec2 fpx = 0.75 / vec2(textureSize(vs_flow, 0));
float fmin = (right ? 0.5 : 0.0) + fpx.x;
float fmax = fmin + 0.5 - 2.0 * fpx.x;
#define VS_FLOW(q) texture(vs_flow, q)
#define VS_TOENC(v) (v)
#define VS_K vs_k
)GLSL") + kSynthMvSelect + R"GLSL(
vec2 dpx = vs_k * mv * (gaze ? vec2(2.0 * vs_rsz.x, vs_rsz.y) : tsz);
vec2 sp = clamp(tp + dpx, vec2(0.5), vs_stile - 0.5);
vec2 lp = vs_crop.xy + vec2(right ? vs_stile.x : 0.0, gaze ? vs_stile.y : 0.0) + sp;
vec2 yuv_pos = lp / vs_ysz;
)GLSL";
// §VR-SYNTH-DEBLUR（2026-12-27）：補的那一張在小數座標取樣，雙線性會吃掉細節（位移剛好半個像素時最多，整數時沒有），
// 真的與補的交替顯示就是一張清楚、一張糊。照小數位置把少掉的加回去再做銳化，用的是銳化本來就取好的那五點，不多取樣。
// 實際串流畫面離線比（標準答案＝理想的小數位移再做同一段銳化）：清晰度 79% → 95%，誤差少三分之一；9 次取樣的 Catmull-Rom
// 誤差只再少一成。不分塊直接畫的那條在 xryuvdirect.h 的 kSynthTail，係數相同。0.15 是兩種銳化強度下誤差最小的一帶（0.22 起過頭）。位移是整數像素時 ph＝0，結果不變。
// 只靠加強銳化權重做不到：權重跟著對比走，強到夠用時高對比邊緣會過衝。
static const char* const kTilesSynthDeblur = R"GLSL(
{
    vec2 pf = fract(yuv_pos * vec2(textureSize(vs_y, 0)) - 0.5);
    float ph = 2.0 * dot(pf, 1.0 - pf);
    yy = clamp(yy + 0.15 * ph * (4.0 * yy - ya - yb - yd - ye), 0.0, 1.0);
}
)GLSL";
// [0]＝銳化、[1]＝--vr-sharpen off（只取中心點）、[2]＝--vr-sharpen blurry-synth（A/B 用：不補雙線性吃掉的細節）
static std::string tilesSynthBodyWith(const std::string& head, int variant)
{
    if (variant == 1) {
        return head + kTilesLumaPlain + kTilesTail;
    }
    return head + kTilesLumaOffset + (variant == 0 ? kTilesSynthDeblur : "") + "float yk = gaze ? vs_cwg : vs_cww;\n" + kTilesCasCore +
           kTilesTail;
}
static const std::string kTilesSynthBody[3] = {tilesSynthBodyWith(kTilesSynthHead, 0), tilesSynthBodyWith(kTilesSynthHead, 1),
                                               tilesSynthBodyWith(kTilesSynthHead, 2)};

// §VR-FRUC-SRV：tiles 模式均勻 RG16F 無深度輕量 4-tap 前景選格（對齊離線 warp_server_snap_bgra，靜止區跳過分支）
static const std::string kTilesSynthFastHead = R"GLSL(
vec2 fc = gl_FragCoord.xy - vec2(0.0, vs_stop);
bool gaze = fc.y >= vs_stile.y;
bool right = fc.x >= vs_stile.x;
vec2 tp = vec2(right ? fc.x - vs_stile.x : fc.x, gaze ? fc.y - vs_stile.y : fc.y);
vec2 ev = gaze ? ((right ? vs_org.zw : vs_org.xy) + tp) / vs_rsz : tp / vs_stile;
vec2 uv = vec2((right ? 0.5 : 0.0) + 0.5 * clamp(ev.x, 0.0, 1.0), clamp(ev.y, 0.0, 1.0));
vec2 tsz = vec2(2.0 * vs_stile.x, vs_stile.y);
vec2 fpx = 0.75 / vec2(textureSize(vs_flow, 0));
float fmin = (right ? 0.5 : 0.0) + fpx.x;
float fmax = fmin + 0.5 - 2.0 * fpx.x;
vec2 mv = vec2(0.0);
vec2 mvMax = vec2(0.0);
float maxD2 = 0.0;
for (int j = -1; j <= 1; j += 2) {
    for (int i = -1; i <= 1; i += 2) {
        vec2 fq = vec2(clamp(uv.x + float(i) * fpx.x, fmin, fmax), clamp(uv.y + float(j) * fpx.y, fpx.y, 1.0 - fpx.y));
        vec2 f = texture(vs_flow, fq).xy;
        mv += f;
        float d2 = dot(f, f);
        if (d2 > maxD2) { maxD2 = d2; mvMax = f; }
    }
}
mv *= 0.25;
if (maxD2 > 0.0 && length(mvMax * tsz) > 1.5 * length(mv * tsz) + 1.0) {
    vec2 sq = vec2(clamp(uv.x + vs_k * mvMax.x, fmin, fmax), clamp(uv.y + vs_k * mvMax.y, fpx.y, 1.0 - fpx.y));
    vec2 cq = vec2(clamp(uv.x, fmin, fmax), clamp(uv.y, fpx.y, 1.0 - fpx.y));
    vec2 ms = texture(vs_flow, sq).xy;
    vec2 mc = texture(vs_flow, cq).xy;
    bool onObj = dot(ms, ms) > 0.25 * maxD2 || dot(mc, mc) > 0.25 * maxD2;
    bool small = length(mvMax * tsz) <= 12.8;  // §VR-SYNTH-LINE
    mv = onObj ? (small ? mv : mvMax) : (small ? mc : vec2(0.0));
}
vec2 dpx = vs_k * mv * (gaze ? vec2(2.0 * vs_rsz.x, vs_rsz.y) : tsz);
vec2 sp = clamp(tp + dpx, vec2(0.5), vs_stile - 0.5);
vec2 lp = vs_crop.xy + vec2(right ? vs_stile.x : 0.0, gaze ? vs_stile.y : 0.0) + sp;
vec2 yuv_pos = lp / vs_ysz;
)GLSL";
static const std::string kTilesSynthFastBody[3] = {tilesSynthBodyWith(kTilesSynthFastHead, 0), tilesSynthBodyWith(kTilesSynthFastHead, 1),
                                                   tilesSynthBodyWith(kTilesSynthFastHead, 2)};

// §VR-SYNTH-SHARED：合成那一張寫在自己的普通高度 swapchain（排法和真的同一張：上排全視野、下排注視點）。
// 真的那一張已經由 caller 畫在另一條，這裡不再先畫一次真的。傳回 false＝這一條需要 caller 退回畫真的（合成關掉）。
// org＝兩眼注視點那塊左上角的算圖像素（Lx, Ly, Rx, Ry）；*synthOk＝這一條可以拿來顯示。
bool XrVideo::renderTilesSynth(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int tw, int th, int rw, int rh,
                               const float org[4], bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, bool* synthOk,
                               VIPLE_VR_FRAME_META* synthMeta)
{
    *synthOk = false;
    const char* why = nullptr;
    pl_gpu g = m_Vulkan->gpu;
    const auto fail = [this](const char* what) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-SYNTH] tiles: %s - frame synthesis off for this session", what);
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_SynthFailed = true;  // §REVIEW-1119：見 synthFlow
        }
        return false;  // caller 會把真的畫進這一條再 release，不會顯示寫一半的影像
    };
    const auto caps = static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
    pl_fmt fmtSmall = pl_find_fmt(g, PL_FMT_UNORM, 4, 8, 8, caps);
    pl_fmt fmtFlow = pl_find_fmt(g, PL_FMT_FLOAT, 4, 16, 16, caps);
    // 上排＝2tw×th；縮圖 1/8、再 1/16（和不分塊時同樣的層級）
    // 一卡一眼（§VR-SYNTH-DUAL-TILES）：縮圖與合成每隻眼一趟；1/16 縮圖、位移場與它的濾波兩眼並排一次做完，和單顯卡一樣
    const int n = m_DualRight != nullptr ? 2 : 1;
    const int sw = VrDualEye::tilesSmallW(n, tw), sh = std::max(16, th / 8);
    const int mw = std::max(8, sw / 2), mh = std::max(8, sh / 2);
    const int prevSmallW = m_Small[0] != nullptr ? m_Small[0]->params.w : 0;
    const int prevSmallH = m_Small[0] != nullptr ? m_Small[0]->params.h : 0;
    const bool devRead = !m_Config.dumpPath.isEmpty();
    // §SYNTH-PREV-KEEP（2026-11-26）：pl_tex_recreate 在參數相同時會呼叫 pl_tex_invalidate（libplacebo gpu.c），Vulkan 後端
    // 把貼圖標成 may_invalidate、下次使用從 UNDEFINED 轉換＝內容可以被丟掉。原本每張都對兩張縮圖 recreate，光流要讀的
    // 「上一張」（m_Small[prev]、m_Mid[prev]）在被讀之前就已作廢；Adreno 這種分塊 GPU 上可能讀到垃圾、估錯位移。
    // keep＝true 的貼圖參數沒變就原樣留著；這一格要寫的那張（cur）在下面另外明確作廢（省掉載入舊內容的頻寬）。
    auto mk = [g, devRead](pl_tex* t, int w, int h, pl_fmt f, bool keep = false) {
        pl_tex_params tp = {};
        tp.w = w;
        tp.h = h;
        tp.format = f;
        tp.sampleable = true;
        tp.renderable = true;
        tp.host_readable = devRead && (f->caps & PL_FMT_CAP_HOST_READABLE) != 0;
        if (keep && *t != nullptr && (*t)->params.w == w && (*t)->params.h == h && (*t)->params.format == f &&
            (*t)->params.sampleable && (*t)->params.renderable && (*t)->params.host_readable == tp.host_readable) {
            return true;
        }
        return pl_tex_recreate(g, t, &tp);
    };
    // §VR-SYNTH-TIMELINE：再補一格時位移場要留著，不可以重建（mk 會讓內容作廢）
    if (!m_SynthRedraw &&
        (fmtSmall == nullptr || fmtFlow == nullptr ||
         !mk(&m_Mid[0], mw, mh, fmtSmall, true) || !mk(&m_Mid[1], mw, mh, fmtSmall, true) || !mk(&m_FlowC, mw, mh, fmtFlow) ||
         !mk(&m_Small[0], sw, sh, fmtSmall, true) || !mk(&m_Small[1], sw, sh, fmtSmall, true) || !mk(&m_Flow, sw, sh, fmtFlow))) {
        return fail("texture setup failed");
    }
    if (m_FrameH != th) {
        m_FrameH = th;
        m_HavePrevSmall = false;
        m_HavePrevMeta = false;
    }
    if ((prevSmallW != 0 && prevSmallW != sw) || (prevSmallH != 0 && prevSmallH != sh)) {
        m_HavePrevSmall = false;
    }

    // renderTiles 已經檢查過平面的排法；這裡直接取用
    PlaneUse planes(this, mapped);
    const pl_frame* const eyes[2] = {mapped, m_DualRight};
    TileSrc src[2];
    for (int e = 0; e < n; e++) {
        fillTileSrc(&src[e], eyes[e], e, n, tw, th);
    }
    float tile[2] = {static_cast<float>(tw), static_cast<float>(th)};

    const int cur = m_SmallCur, prev = cur ^ 1;
    // §VR-FRUC-SRV：先檢查是否可用極速 server-assist RG16F 路徑（或 --vr-synth-mode server 退回 ATW）；
    // 成立時完全跳過 m_Small[cur]／m_Mid[cur] 與 synthFlowForFrame
    bool skipLocal = false;
    // 上排沒有幾何變形：a＝1、不用分段曲線；中心用每眼正前方在影像裡的位置（頭部轉動的補償要用）
    float fv[4];
    float fvCyR;
    float fvU0;
    loadFoveation(fv, &fvCyR, &fvU0);
    fv[0] = 1.0f;
    fvU0 = 0.0f;
    const float srvCentre[4] = {fv[1], fv[2], fv[3], fvCyR};  // §VR-SYNTH-TEMPORAL：核對主機向量時算頭部轉動用
    const bool fastSrvMv = m_SynthRedraw ? m_SynthLastFast : tryFastServerMv(hasMeta, meta, pts, true, &skipLocal, srvCentre, sw);
    m_SynthLastFast = fastSrvMv;
    bool smallOk = false;
    if (!fastSrvMv && !skipLocal && !m_SynthRedraw) {
        // §SYNTH-PREV-KEEP：這一格整張重寫的兩張先作廢（舊內容不必載入）；prev 那兩張保留給光流讀
        pl_tex_invalidate(g, m_Small[cur]);
        pl_tex_invalidate(g, m_Mid[cur]);
        smallOk = true;
        for (int e = 0; e < n && smallOk; e++) {  // 一卡一眼：左右各畫一半（上面的作廢只能做一次，不可以放進迴圈）
            smallOk = false;
            pl_shader shd = pl_dispatch_begin(m_Dp);
            pl_shader_desc dd[2] = {sampledTex("vs_y", src[e].y), sampledTex("vs_ref", m_Small[prev])};
            pl_shader_var dv[2] = {};
            dv[0].var = pl_var_vec4("vs_crop");
            dv[0].data = src[e].g.topCrop;
            dv[0].dynamic = true;
            dv[1].var = pl_var_vec2("vs_ysz");
            dv[1].data = src[e].ysz;
            dv[1].dynamic = true;
            pl_custom_shader cs = {};
            cs.description = "viple vr synth downscale";
            cs.body = kTilesDownBody;
            cs.input = PL_SHADER_SIG_NONE;
            cs.output = PL_SHADER_SIG_COLOR;
            cs.descriptors = dd;
            cs.num_descriptors = 2;
            cs.variables = dv;
            cs.num_variables = 2;
            if (pl_shader_custom(shd, &cs)) {
                pl_dispatch_params dpar = {};
                dpar.shader = &shd;
                dpar.target = m_Small[cur];
                const VrDualEye::TileRect rc = VrDualEye::tilesSmallRect(e, n, sw, sh);
                dpar.rect = {rc.x0, rc.y0, rc.x1, rc.y1};
                smallOk = pl_dispatch_finish(m_Dp, &dpar);
            }
            else {
                pl_dispatch_abort(m_Dp, &shd);
            }
        }
        if (smallOk) {
            pl_shader shd = pl_dispatch_begin(m_Dp);
            pl_shader_desc dd[2] = {sampledTex("vs_full", m_Small[cur]), sampledTex("vs_ref", m_Mid[prev])};
            pl_custom_shader cs = {};
            cs.description = "viple vr synth downscale 16";
            cs.body = "color = vec4(texture(vs_full, gl_FragCoord.xy / vec2(textureSize(vs_ref, 0))).rgb, 1.0);";
            cs.input = PL_SHADER_SIG_NONE;
            cs.output = PL_SHADER_SIG_COLOR;
            cs.descriptors = dd;
            cs.num_descriptors = 2;
            smallOk = false;
            if (pl_shader_custom(shd, &cs)) {
                pl_dispatch_params dpar = {};
                dpar.shader = &shd;
                dpar.target = m_Mid[cur];
                smallOk = pl_dispatch_finish(m_Dp, &dpar);
            }
            else {
                pl_dispatch_abort(m_Dp, &shd);
            }
        }
    }

    // 縮圖是 kTilesDownBody 從亮度平面縮的（再縮一半那一張也是）：灰階。§VR-GAME-MV 也接在同一個入口
    const bool flowOk = fastSrvMv || m_SynthRedraw ? true : (skipLocal ? false : synthFlowForFrame(smallOk, hasMeta, meta, pts, fv, fvCyR, fvU0, true));
    if (m_SynthFailed) {
        // 這一條仍然要 release，畫乾淨的真的進去（不會標 synthOk）
        renderTiles(mapped, targetProto, swTex, tw, th, &why);
        return true;
    }
    if (!flowOk) {
        // §REVIEW-1119：沒有位移場時這一張不拿來顯示（*synthOk 為假）。這一條仍然要 release，畫真的進去；
        // 快速轉頭時每一幀都白跑一整張合成。縮圖狀態仍要更新，下一幀才比得了。
        renderTiles(mapped, targetProto, swTex, tw, th, &why);
        m_HavePrevSmall = smallOk;
        m_HavePrevMeta = hasMeta;
        m_PrevMeta = meta;
        m_PrevPts = pts;
        m_SmallCur = prev;
        return true;
    }

    // §VR-SYNTH-GAP：位移場跨了 m_PairSpan 個串流週期（少一張時約 2），要推的仍是半個週期；主機／遊戲給的向量
    // 是主機上相鄰兩張之間的量，照推 0.5
    float k = flowOk ? (m_PairSpan > 0.0f ? xrsynth::extrapolateK(m_PairSpan, m_FlowExternal) : 0.5f) : 0.0f;
    k *= static_cast<float>(m_SynthStep);  // §VR-SYNTH-TIMELINE
    if (m_PairSpan > 1.0f && !m_SynthRedraw) {
        m_SynthGap.fetch_add(1, std::memory_order_relaxed);
    }
    float ttop = 0.0f;  // 目標就是這一張自己的頂端（不再從兩倍高的下半算起）
    float rsz[2] = {static_cast<float>(rw), static_cast<float>(rh)};
    float orgv[4] = {org[0], org[1], org[2], org[3]};
    float enc = m_Mode == TargetMode::SrgbMutable ? 1.0f : 0.0f;
    const bool sharpen = m_SharpenMode != 2;      // renderTiles 已經讀過 --vr-sharpen
    float zedge = m_Config.gameMvDepth ? 1.0f : 0.0f;  // §VR-GAME-MV（M-MV3）
    // 一卡一眼：每隻眼一趟，綁自己的平面、同一張位移場、同一個 k。有一隻眼畫失敗就整張不算（*synthOk 在兩隻都畫完才設）
    for (int e = 0; e < n; e++) {
        TileSrc& it = src[e];
        pl_shader shs = pl_dispatch_begin(m_Dp);
        pl_shader_desc dd[3] = {sampledTex("vs_y", it.y), sampledTex("vs_uv", it.c), sampledTex("vs_flow", fastSrvMv ? m_SrvMvTex : m_Flow)};
        pl_shader_var vv[11] = {};
        vv[0].var = pl_var_vec4("vs_crop");
        vv[0].data = it.g.crop;
        vv[1].var = pl_var_vec2("vs_ysz");
        vv[1].data = it.ysz;
        vv[2].var = pl_var_vec2("vs_csz");
        vv[2].data = it.csz;
        vv[3].var = pl_var_vec2("vs_rr");
        vv[3].data = it.rr;
        vv[4].var = pl_var_vec2("vs_csh");
        vv[4].data = it.csh;
        vv[5].var = pl_var_vec2("vs_stile");  // 名字不能和後面遮罩那一段的 vs_tile／vs_ttop 相同（同一支 shader）
        vv[5].data = tile;
        vv[6].var = pl_var_float("vs_stop");
        vv[6].data = &ttop;
        vv[7].var = pl_var_float("vs_k");
        vv[7].data = &k;
        vv[8].var = pl_var_vec4("vs_org");
        vv[8].data = orgv;
        vv[9].var = pl_var_vec2("vs_rsz");
        vv[9].data = rsz;
        vv[10].var = pl_var_float("vs_zedge");
        vv[10].data = &zedge;
        for (pl_shader_var& v : vv) {
            v.dynamic = true;
        }
        pl_custom_shader cs = {};
        cs.description = "viple vr synth combine";
        cs.body = (fastSrvMv ? kTilesSynthFastBody : kTilesSynthBody)[m_SharpenMode == 2 ? 1 : m_SharpenMode == 3 ? 2 : 0].c_str();
        cs.input = PL_SHADER_SIG_NONE;
        cs.output = PL_SHADER_SIG_COLOR;
        cs.descriptors = dd;
        cs.num_descriptors = 3;
        cs.variables = vv;
        cs.num_variables = 11;
        if (sharpen) {
            cs.constants = it.casConst;  // §REVIEW-1120：和 renderTiles 同一組，兩種幀的銳化才會一樣
            cs.num_constants = 5;
        }
        if (!pl_shader_custom(shs, &cs)) {
            pl_dispatch_abort(m_Dp, &shs);
            return fail("synth shader rejected");
        }
        pl_color_repr repr = it.f->repr;
        repr.alpha = PL_ALPHA_NONE;
        pl_shader_decode_color(shs, &repr, nullptr);
        pl_color_space from = it.f->color;
        pl_color_space dst = targetProto->color;
        pl_color_space_infer_map(&from, &dst);
        pl_shader_color_map(shs, nullptr, from, dst, nullptr, false);
        pl_shader_var mv[3] = {};
        mv[0].var = pl_var_vec2("vs_tile");
        mv[0].data = tile;
        mv[1].var = pl_var_float("vs_enc");
        mv[1].data = &enc;
        mv[2].var = pl_var_float("vs_ttop");
        mv[2].data = &ttop;
        for (pl_shader_var& v : mv) {
            v.dynamic = true;
        }
        pl_custom_shader ms = {};
        ms.description = "viple vr fovea tiles mask";
        ms.body = kTilesMaskBody;
        ms.input = PL_SHADER_SIG_COLOR;
        ms.output = PL_SHADER_SIG_COLOR;
        ms.variables = mv;
        ms.num_variables = 3;
        if (!pl_shader_custom(shs, &ms)) {
            pl_dispatch_abort(m_Dp, &shs);
            return fail("mask shader rejected");
        }
        pl_dispatch_params dpar = {};
        dpar.shader = &shs;
        dpar.target = swTex;
        dpar.rect = {it.g.real.x0, it.g.real.y0, it.g.real.x1, it.g.real.y1};
        if (!pl_dispatch_finish(m_Dp, &dpar)) {
            return fail("synth pass failed");
        }
    }
    if (flowOk) {
        *synthMeta = meta;
        *synthOk = true;
    }
    if (m_SynthRedraw) {
        return true;
    }
    m_HavePrevSmall = smallOk;
    m_HavePrevMeta = hasMeta;
    m_PrevMeta = meta;
    m_PrevPts = pts;
    m_SmallCur = prev;
    return true;
}

bool XrVideo::renderUnwarp(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int fw, int fh,
                           bool hasMeta, const VIPLE_VR_FRAME_META& meta)
{
    bool ok = false;
    if (m_Dp == nullptr) {
        m_Dp = pl_dispatch_create(m_Log, m_Vulkan->gpu);  // 沒開合成時 init() 不會建
        if (m_Dp != nullptr && m_Config.passTimers) {
            pl_dispatch_callback(m_Dp, this, &XrVideo::passInfoCb);  // §VR-PASS
        }
    }
    if (m_Dp != nullptr && m_Config.unwarpYuv && !m_UnwarpYuvFailed) {
        // §VR-UNWARP-YUV：成功就不需要 m_Full；失敗（格式不合或 shader 失敗）整場改回原本的兩趟
        const char* why = nullptr;
        if (renderUnwarpYuv(mapped, targetProto, swTex, hasMeta, meta, &why)) {
            if (!m_LoggedUnwarpYuv) {
                m_LoggedUnwarpYuv = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-FOVEA] unwarp reads the decoded YUV planes directly (no RGB intermediate)");
            }
            return true;
        }
        m_UnwarpYuvFailed = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FOVEA] direct YUV unwarp not used (%s) - converting to RGB first as before", why ? why : "?");
    }
    if (m_Dp != nullptr && ensureFull(fw, fh)) {
        pl_frame tFull = *targetProto;
        tFull.planes[0].texture = m_Full;
        // 2026-10-10：targetProto 的 crop 是 swapchain 上的範圍——開著合成（§VR-SYNTH）時是兩倍高影像的上半，比 m_Full
        // 大。帶到中間這一張，libplacebo 會把目的範圍夾在 m_Full 之內、來源跟著裁：只畫到原始影像左上角的一部分
        // （每眼 1152、注視點 150% 時是左上 2/3）再放大，右眼看到的大半是左眼的內容。第二次發布的那一張上半是
        // renderSynth 重畫的（對的），所以只有「第一次顯示時第二次發布還沒完成」的幀會顯示到這一張：配戴實測佔串流幀
        // 的 16～32%，每秒十幾格整張錯位的畫面。歸零＝畫滿整張 m_Full。
        tFull.crop.x0 = 0.0f;
        tFull.crop.y0 = 0.0f;
        tFull.crop.x1 = 0.0f;
        tFull.crop.y1 = 0.0f;
        if (!pl_render_image(m_Renderer, mapped, &tFull, &m_RenderParams)) {
            return false;
        }
        float fv[4];
        float fvCyR;
        float fvU0;
        loadFoveation(fv, &fvCyR, &fvU0);
        if (hasMeta && meta.foveated) {
            // §REVIEW-1119：見 renderSynth。RGB 退回這條同樣把未夾限的中心送進 vs_inv1。
            fv[1] = std::clamp(meta.foveaCentre[0][0], 0.05f, 0.95f);
            fv[2] = std::clamp(meta.foveaCentre[1][0], 0.05f, 0.95f);
            fv[3] = std::clamp(meta.foveaCentre[0][1], 0.05f, 0.95f);
            fvCyR = std::clamp(meta.foveaCentre[1][1], 0.05f, 0.95f);
        }
        // §REVIEW-1119：和 renderUnwarpYuv 一樣。crop.y1 是這一張真正要畫的高度（補幀的上半，或中央區上面的周邊）。
        // 不看 crop、又不設 rect 時會畫滿整張 swapchain：補幀多畫一倍用不到的下半；中央區退回這一幀則把畫面拉高、底下被裁掉。
        const int outH = targetProto->crop.y1 > 0.0f ? static_cast<int>(targetProto->crop.y1 + 0.5f)
                                                     : m_Sw.height;
        float osz[2] = {static_cast<float>(m_Sw.width), static_cast<float>(outH)};
        pl_shader sh = pl_dispatch_begin(m_Dp);
        pl_shader_desc dd[1] = {sampledTex("vs_full", m_Full)};
        float fsz[2] = {static_cast<float>(fw), static_cast<float>(fh)};
        pl_shader_var vv[5] = {};
        vv[0].var = pl_var_vec2("vs_osz");
        vv[0].data = osz;
        vv[0].dynamic = true;
        vv[1].var = pl_var_vec4("vs_fv");
        vv[1].data = fv;
        vv[1].dynamic = true;
        vv[2].var = pl_var_float("vs_cyr");
        vv[2].data = &fvCyR;
        vv[2].dynamic = true;
        vv[3].var = pl_var_vec2("vs_fsz");  // §VR-UPSCALE
        vv[3].data = fsz;
        vv[3].dynamic = true;
        vv[4].var = pl_var_float("vs_fu");  // §VR-FOVEA-INSET
        vv[4].data = &fvU0;
        vv[4].dynamic = true;
        static const std::string s_UnwarpHeader = std::string(kFovHeader) + kCatromHeader;
        pl_custom_shader cs = {};
        cs.description = "viple vr fovea unwarp";
        cs.header = s_UnwarpHeader.c_str();
        cs.body = kUnwarpBody;
        cs.input = PL_SHADER_SIG_NONE;
        cs.output = PL_SHADER_SIG_COLOR;
        cs.descriptors = dd;
        cs.num_descriptors = 1;
        cs.variables = vv;
        cs.num_variables = 5;
        if (pl_shader_custom(sh, &cs)) {
            pl_dispatch_params dpar = {};
            dpar.shader = &sh;
            dpar.target = swTex;
            dpar.rect = {0, 0, m_Sw.width, outH};  // §REVIEW-1119：見上面 outH
            ok = pl_dispatch_finish(m_Dp, &dpar);
        }
        else {
            pl_dispatch_abort(m_Dp, &sh);
        }
    }
    if (ok) {
        return true;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-FOVEA] unwarp pass failed - showing the stream without undoing the foveated encoding for this session");
    m_UnwarpFailed = true;
    return pl_render_image(m_Renderer, mapped, targetProto, &m_RenderParams);
}

// ── §VR-PLAYER（V2）：180°／360° ──

namespace {

// 每個輸出像素：這一眼的視線（view 空間的 tan → 世界方向，扣掉內容的正前方朝向）→ 經緯度 → 全景影像上的位置。
// vs_tan＝(tan 左, tan 右, tan 上, tan 下)（左、下是負的）；vs_src＝這一眼在全景影像裡的範圍（x0, y0, 寬, 高，0..1）；
// vs_mode.x＝1（180°）或 2（360°）、vs_mode.y＝1 時輸出要換成線性值（swapchain 不是 sRGB 格式）
// 等角立方體（EAC，YouTube 的 360°）：方向 → 六個面之一 → 面上的角度（等角）→ 3×2 排法裡的位置。排法與每個面的
// 轉向照 FFmpeg v360 的 eac（上排左、前、右；下排下、後、上，各轉 270／90／270 度）；座標換成 v360 的（y 朝下、z 朝前）。
// 2026-10-19 用 v360 轉出來的 EAC 再用這個公式轉回經緯圖驗過（和原圖每像素平均差 1.7／765）
// §PERF-1113：這一趟每個顯示格、兩眼各 2048² 都跑。選面改成比三個分量誰最大——和原本「方位角分四段、仰角再和
// atan(cos(·)) 比」是同一個判斷，但不必算 atan2／asin／cos，只剩面上兩個座標各一次 atan；只用到分量的比值，
// 所以方向不必先正規化。剛好壓在兩個面交界上的方向可能判到隔壁那一面，兩邊對到的是同一個方向的內容
const char* kEquiHeader = R"GLSL(
vec2 vs_eac(vec3 d) {
    vec3 v = vec3(d.x, -d.y, -d.z);
    vec3 a = abs(v);
    vec2 r;
    float face;
    if (a.y > max(a.x, a.z)) {
        // 上、下（已經轉過 270 度）
        r = v.y > 0.0 ? vec2(-v.z, -v.x) / v.y : vec2(-v.z, v.x) / v.y;
        face = v.y > 0.0 ? 3.0 : 5.0;
    } else if (a.x >= a.z) {
        // 右、左
        r = v.x > 0.0 ? vec2(-v.z, v.y) / v.x : vec2(-v.z, -v.y) / v.x;
        face = v.x > 0.0 ? 2.0 : 0.0;
    } else {
        // 前、後（後面那一面已經轉過 90 度）
        r = v.z > 0.0 ? vec2(v.x, v.y) / v.z : vec2(v.y, v.x) / v.z;
        face = v.z > 0.0 ? 1.0 : 4.0;
    }
    r = 0.63661977 * atan(r) + 0.5;
    return vec2((r.x + mod(face, 3.0)) / 3.0, r.y * 0.5 + 0.5 * floor(face / 3.0));
}
)GLSL";

// 先依投影方式分支（vs_mode 是 uniform）：等角立方體用不到經緯度，不算 normalize／atan2／asin；經緯度那一支照舊
// §VR-PLAYER-DETECT（2026-12-01）：vs_mode.x ≥ 4＝等距魚眼，視角＝(vs_mode.x − 4)×1000 度：離正前方 θ 的方向落在
// 內切圓半徑 θ÷視角 的位置（整張寬＝1），超過半個視角的畫成黑色
const char* kEquiBody = R"GLSL(
vec2 uv = (gl_FragCoord.xy - vs_off) / vs_esz;
vec3 dv = vec3(mix(vs_tan.x, vs_tan.y, uv.x), mix(vs_tan.z, vs_tan.w, uv.y), -1.0);
vec3 rd = vs_rot * dv;
vec2 e2;
bool outside = false;
if (vs_mode.x > 3.5) {
    vec3 d = normalize(rd);
    float fov = (vs_mode.x - 4.0) * 1000.0 * 0.017453293;
    float th = acos(clamp(-d.z, -1.0, 1.0));
    float l = length(d.xy);
    vec2 dir2 = l > 1e-6 ? vec2(d.x, -d.y) / l : vec2(0.0);
    e2 = vec2(0.5) + (th / fov) * dir2;
    outside = th > 0.5 * fov;
} else if (vs_mode.x > 2.5) {
    e2 = vs_eac(rd);
} else {
    vec3 d = normalize(rd);
    float lon = atan(d.x, -d.z);
    float lat = asin(clamp(d.y, -1.0, 1.0));
    float ex = vs_mode.x > 1.5 ? fract(0.5 + lon * 0.15915494) : 0.5 + lon * 0.31830989;
    float ey = 0.5 - lat * 0.31830989;
    e2 = vec2(ex, ey);
    outside = vs_mode.x < 1.5 && abs(lon) > 1.5707964;
}
vec3 c = texture(vs_equi, vs_src.xy + e2 * vs_src.zw).rgb;
if (vs_mode.y > 0.5) {
    c = pow(c, vec3(2.2));
}
color = outside ? vec4(0.0, 0.0, 0.0, 1.0) : vec4(c, 1.0);
)GLSL";

}  // namespace

bool XrVideo::immersiveReady()
{
    std::lock_guard<std::mutex> lk(m_EquiMutex);
    return m_EquiReady >= 0;
}

// §REVIEW-1224 P7-6：不修——先轉成同尺寸 RGBA 再投影，看起來多一趟，但每張影片幀只做一次（每秒 30～60 次）。
// 改成投影時直接取樣 YUV 是把成本搬到每一個顯示格（144 次／秒，每眼一次），解碼緩衝也要多留一張，可能反而更慢。
// 還沒有 180°／360° 影片掉幀的紀錄；真的遇到時先量 5.7K／8K 的 gpu 時間與投影那一趟再決定。
bool XrVideo::renderEquiFrame(AVFrame* frame, uint64_t t0)
{
    pl_gpu g = m_Vulkan->gpu;
    int slot = 0;
    {
        // 寫另一張；frame thread 正在取樣那一張時等它一下（它每一格只取樣一次，很快）
        std::unique_lock<std::mutex> lk(m_EquiMutex);
        slot = m_EquiReady == 0 ? 1 : 0;
        m_EquiCv.wait_for(lk, std::chrono::milliseconds(50), [&] { return m_EquiInUse != slot; });
        if (m_EquiInUse == slot) {
            av_frame_free(&frame);
            return false;
        }
    }
    const auto caps = static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
    pl_fmt fmt = pl_find_fmt(g, PL_FMT_UNORM, 4, 8, 8, caps);
    pl_tex_params tp = {};
    tp.w = frame->width;
    tp.h = frame->height;
    tp.format = fmt;
    tp.sampleable = true;
    tp.renderable = true;
    std::unique_lock<std::mutex> submitLock(m_PlSubmitMutex);
    if (fmt == nullptr || !pl_tex_recreate(g, &m_Equi[slot], &tp)) {
        av_frame_free(&frame);
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_RenderErrors++;
        return false;
    }
#ifdef Q_OS_ANDROID
    if (m_Ahb != nullptr) {
        m_Ahb->releaseRightSlot(g);
    }
#endif
    pl_frame mapped;
    std::memset(&mapped, 0, sizeof(mapped));
    const bool mappedOk = mapFrame(frame, &mapped, m_Tex, true);
    if (!mappedOk) {
        // §REVIEW-1119：這張沒送進 GPU。接著 poll 若看到材質還被別的工作佔著，會把沒被參照的幀塞進 m_WedgedFrames，
        // 並把整場判成 GPU 卡住。
        av_frame_free(&frame);
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_RenderErrors++;
        return false;
    }
    bool ok = false;
    if (mappedOk) {
        // 存 sRGB 編碼的值（和平面模式寫進 swapchain 的值相同），frame thread 取樣時視需要再換成線性
        pl_frame target;
        std::memset(&target, 0, sizeof(target));
        target.num_planes = 1;
        target.planes[0].texture = m_Equi[slot];
        target.planes[0].components = 4;
        target.planes[0].component_mapping[0] = PL_CHANNEL_R;
        target.planes[0].component_mapping[1] = PL_CHANNEL_G;
        target.planes[0].component_mapping[2] = PL_CHANNEL_B;
        target.planes[0].component_mapping[3] = PL_CHANNEL_A;
        target.repr = pl_color_repr_rgb;
        target.color = pl_color_space_srgb;
        ok = pl_render_image(m_Renderer, &mapped, &target, &m_RenderParams);
        if (!ok) {
            static ThrottledFailLog s_EquiRenderFail;  // §REVIEW-1127 qt_xr #12：原本每幀一行
            if (throttledFailShouldLog(s_EquiRenderFail)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] equirect: pl_render_image failed (total %llu)",
                             (unsigned long long)s_EquiRenderFail.total);
            }
        }
    }
    const uint64_t tCpu = nowUs();
    // GPU 做完才發布、才放掉解碼幀（有上限：GPU 卡住時不要永遠等）
    pl_gpu_flush(g);
    submitLock.unlock();
    // 輪詢也會回收 libplacebo 的 command buffer：在鎖內只查不等（0 逾時），等待放在鎖外，frame thread 不會被擋
    bool busy = true;
    const uint64_t pollEnd = nowUs() + 1000000ull;
    for (;;) {
        {
            std::lock_guard<std::mutex> pl(m_PlSubmitMutex);
            busy = pl_tex_poll(g, m_Equi[slot], 0);
        }
        if (!busy || nowUs() >= pollEnd) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    if (busy) {
        m_WedgedFrames.push_back(frame);
        m_Ctx->markGpuWedged("equirect render did not finish within 1 s");
        markUnusable("GPU wedged");
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_RenderErrors++;
        return false;
    }
    if (mappedOk) {
        std::lock_guard<std::mutex> ul(m_PlSubmitMutex);
        pl_unmap_avframe(g, &mapped);
    }
    av_frame_free(&frame);
    const uint64_t tEnd = nowUs();
    if (ok) {
        std::lock_guard<std::mutex> lk(m_EquiMutex);
        // §REVIEW-1119：和 setImmersive(false) 清 m_EquiReady 用同一把鎖。切回平面之後才寫回來，下一部全景會先顯示這張舊畫面。
        if (m_Immersive.load(std::memory_order_acquire)) {
            m_EquiReady = slot;
        }
    }
    std::lock_guard<std::mutex> lk(m_StatsMutex);
    if (ok) {
        m_Drawn++;
        m_CpuUs.push_back(static_cast<uint32_t>(std::min<uint64_t>(tCpu - t0, 0xffffffffu)));
        m_GpuUs.push_back(static_cast<uint32_t>(std::min<uint64_t>(tEnd - tCpu, 0xffffffffu)));
    }
    else {
        m_RenderErrors++;
    }
    return ok;
}

bool XrVideo::ensureProjSwapchain(XrSession session, int width, int height)
{
    if (m_Proj.swapchain != XR_NULL_HANDLE && m_Proj.width == width && m_Proj.height == height) {
        return true;
    }
    // §REVIEW-1119：寬高不是正數時先返回，不要先拆掉現有的。轉成 uint32_t 之後會變成很大的尺寸。
    if (width <= 0 || height <= 0) {
        return false;
    }
    // §REVIEW-1111（第二輪）：換尺寸：舊的那一組可能還有送出去沒做完的 GPU 工作，等做完再銷毀
    // §REVIEW-1119：pl_gpu_finish／銷毀材質必須和 renderEquiFrame 的送出互斥，否則驅動會在 tu_autotune::on_submit 崩潰。
    // 尺寸沒變時函式開頭就返回，這段不是每幀路徑。
    if (m_Proj.swapchain != XR_NULL_HANDLE && m_Vulkan != nullptr) {
        std::lock_guard<std::mutex> lk(m_PlSubmitMutex);
        pl_gpu_finish(m_Vulkan->gpu);
        destroySwapchainSet(m_Proj);
    } else {
        destroySwapchainSet(m_Proj);
    }
    uint32_t n = 0;
    // §REVIEW-1111（第二輪）：查不到格式清單時這一次不建（下一張再試），不要拿空清單把每個候選都判成不支援
    if (XR_FAILED(xrEnumerateSwapchainFormats(session, 0, &n, nullptr)) || n == 0) {
        return false;
    }
    std::vector<int64_t> formats(n);
    if (XR_FAILED(xrEnumerateSwapchainFormats(session, n, &n, formats.data()))) {
        return false;
    }
    formats.resize(std::min<size_t>(n, formats.size()));
    struct Cand {
        VkFormat sw;
        VkFormat view;
        bool linear;
    };
    // 同影像 swapchain 的順序：sRGB 格式用 UNORM 的 view 寫 sRGB 編碼的值；只有線性格式時把值換回線性
    const Cand cands[] = {
        {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, false},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM, false},
        {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, true},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, true},
        {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, true},
    };
    const VkImageUsageFlags vkUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    for (const Cand& c : cands) {
        if (std::find(formats.begin(), formats.end(), static_cast<int64_t>(c.sw)) == formats.end()) {
            continue;
        }
        XrSwapchainCreateInfo ci = xrS<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        if (c.sw != c.view) {
            ci.usageFlags |= XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
        }
        ci.format = c.sw;
        ci.sampleCount = 1;
        ci.width = static_cast<uint32_t>(width);
        ci.height = static_cast<uint32_t>(height);
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = 1;
        XrSwapchain sc = XR_NULL_HANDLE;
        if (XR_FAILED(xrCreateSwapchain(session, &ci, &sc))) {
            continue;
        }
        uint32_t count = 0;
        xrEnumerateSwapchainImages(sc, 0, &count, nullptr);
        std::vector<XrSwapchainImageVulkan2KHR> imgs(count, xrS<XrSwapchainImageVulkan2KHR>(XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR));
        if (count == 0 ||
            XR_FAILED(xrEnumerateSwapchainImages(sc, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())))) {
            xrDestroySwapchain(sc);
            continue;
        }
        std::vector<pl_tex> wrapped;
        bool wrapOk = true;
        {
            // §REVIEW-1119：pl_vulkan_wrap／pl_tex_destroy 和 renderEquiFrame 的送出互斥（見 m_PlSubmitMutex）。
            std::lock_guard<std::mutex> lk(m_PlSubmitMutex);
            for (uint32_t i = 0; i < count; i++) {
                pl_vulkan_wrap_params wp = {};
                wp.image = imgs[i].image;
                wp.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
                wp.width = width;
                wp.height = height;
                wp.format = c.view;
                wp.usage = vkUsage;
                wp.debug_tag = PL_DEBUG_TAG;
                pl_tex t = pl_vulkan_wrap(m_Vulkan->gpu, &wp);
                if (t == nullptr || !t->params.renderable) {
                    if (t != nullptr) {
                        pl_tex_destroy(m_Vulkan->gpu, &t);
                    }
                    wrapOk = false;
                    break;
                }
                wrapped.push_back(t);
            }
            if (!wrapOk) {
                for (pl_tex& t : wrapped) {
                    pl_tex_destroy(m_Vulkan->gpu, &t);
                }
            }
        }
        if (!wrapOk) {
            xrDestroySwapchain(sc);
            continue;
        }
        m_Proj.swapchain = sc;
        m_Proj.width = width;
        m_Proj.height = height;
        m_Proj.wrapped = std::move(wrapped);
        m_ProjLinear = c.linear;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] immersive swapchain %dx%d fmt=%d linear=%d images=%u", width, height,
                    static_cast<int>(c.sw), c.linear ? 1 : 0, count);
        return true;
    }
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] no usable immersive swapchain format for %dx%d", width, height);
    // §REVIEW-1119：走完候選仍沒有格式才是這個 session 不再試。查格式暫時失敗的那幾條在上面直接返回，下一張再試。
    m_ProjFailed = true;
    return false;
}

bool XrVideo::renderImmersive(XrSession session, const XrView views[2], int proj, int stereo, float yawRad, float eyeOffsetRad, int eyeW,
                              int eyeH, XrSwapchainSubImage out[2])
{
    if (m_ProjFailed || m_Vulkan == nullptr) {
        return false;
    }
    pl_gpu g = m_Vulkan->gpu;
    if (m_DpFrame == nullptr) {
        // §REVIEW-1119：和全景 render thread 同一顆 pl_gpu。建立 dispatch／semaphore 也拿送出鎖，只做一次。
        std::lock_guard<std::mutex> lk(m_PlSubmitMutex);
        m_DpFrame = pl_dispatch_create(m_Log, g);
        pl_vulkan_sem_params sp = {};
        sp.type = VK_SEMAPHORE_TYPE_TIMELINE;
        sp.initial_value = 0;
        m_ProjSem = pl_vulkan_sem_create(g, &sp);
        if (m_DpFrame == nullptr || m_ProjSem == VK_NULL_HANDLE) {
            m_ProjFailed = true;
            return false;
        }
    }
    if (!ensureProjSwapchain(session, eyeW * 2, eyeH)) {
        // §REVIEW-1119：查格式暫時失敗時函式故意不建、下一張再試。這裡一律設 m_ProjFailed 會把恢復關掉。
        // 真的沒有可用格式時，ensureProjSwapchain 自己會設。
        return false;
    }
    int slot = -1;
    {
        std::lock_guard<std::mutex> lk(m_EquiMutex);
        if (m_EquiReady < 0 || m_Equi[m_EquiReady] == nullptr) {
            return false;
        }
        slot = m_EquiReady;
        m_EquiInUse = slot;
    }
    struct InUse {
        XrVideo* v;
        ~InUse()
        {
            if (v == nullptr) {
                return;
            }
            {
                std::lock_guard<std::mutex> lk(v->m_EquiMutex);
                v->m_EquiInUse = -1;
            }
            v->m_EquiCv.notify_all();
        }
    } inUse{this};

    uint32_t idx = 0;
    // §REVIEW-1119：同 renderNewFrame 的 acquire。逾時時影像仍是 acquired，下一格要沿用同一個索引繼續等。
    if (m_Proj.pendingWait >= 0) {
        idx = static_cast<uint32_t>(m_Proj.pendingWait);
        if (m_Proj.swapchain == XR_NULL_HANDLE || idx >= m_Proj.wrapped.size()) {
            m_Proj.pendingWait = -1;
            return false;
        }
    } else {
        XrSwapchainImageAcquireInfo ai = xrS<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
        {
            std::lock_guard<std::mutex> lk(m_Ctx->queueMutex());
            if (XR_FAILED(xrAcquireSwapchainImage(m_Proj.swapchain, &ai, &idx))) {
                return false;
            }
            if (idx >= m_Proj.wrapped.size()) {
                XrSwapchainImageReleaseInfo ri = xrS<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
                xrReleaseSwapchainImage(m_Proj.swapchain, &ri);
                return false;
            }
        }
        m_Proj.pendingWait = static_cast<int>(idx);
    }
    XrSwapchainImageWaitInfo wi = xrS<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
    wi.timeout = 50000000;  // 50 ms
    {
        // §REVIEW-1111（第二輪）：同 renderNewFrame——逾時再等（共 250 ms），失敗就不畫
        XrResult wr = xrWaitSwapchainImage(m_Proj.swapchain, &wi);
        for (int again = 0; wr == XR_TIMEOUT_EXPIRED && again < 4; again++) {
            wr = xrWaitSwapchainImage(m_Proj.swapchain, &wi);
        }
        // §REVIEW-1119：XR_TIMEOUT_EXPIRED 不是失敗碼，但影像還在合成器手上，不可以畫。
        // 逾時留著 pendingWait。硬失敗才 release，否則這張影像一直佔著，後面的 acquire 會失敗。
        if (wr != XR_SUCCESS) {
            if (XR_FAILED(wr)) {
                XrSwapchainImageReleaseInfo ri = xrS<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
                std::lock_guard<std::mutex> lk(m_Ctx->queueMutex());
                xrReleaseSwapchainImage(m_Proj.swapchain, &ri);
                m_Proj.pendingWait = -1;
            }
            return false;
        }
        m_Proj.pendingWait = -1;
    }
    std::unique_lock<std::mutex> submitLock(m_PlSubmitMutex);
    pl_tex dst = m_Proj.wrapped[idx];
    pl_vulkan_release_params rp = {};
    rp.tex = dst;
    rp.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    rp.qf = VK_QUEUE_FAMILY_IGNORED;
    pl_vulkan_release_ex(g, &rp);

    bool ok = true;
    // 一隻眼：畫進 target 的 [x0, x0+eyeW) 那一段（dev 讀回時畫進另一張可讀回的材質）
    auto drawEye = [&](int e, pl_tex target, int x0, bool linear) -> bool {
        // 遠近：左眼的內容往左轉、右眼往右轉（加一點不交叉的視差，景物往遠處退；使用者 2026-10-19：VR180 的片太近、要鬥雞眼）
        const float eyeYaw = yawRad + (e == 0 ? eyeOffsetRad : -eyeOffsetRad);
        const float cy = std::cos(-eyeYaw), sy = std::sin(-eyeYaw);
        // 這一眼的朝向（四元數 → 矩陣），再繞 Y 轉 −yaw：內容的正前方對到置中時的頭部朝向
        const XrQuaternionf& q = views[e].pose.orientation;
        const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
        const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z, wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
        const float r[3][3] = {{1 - 2 * (yy + zz), 2 * (xy - wz), 2 * (xz + wy)},
                               {2 * (xy + wz), 1 - 2 * (xx + zz), 2 * (yz - wx)},
                               {2 * (xz - wy), 2 * (yz + wx), 1 - 2 * (xx + yy)}};
        // Ry(-yaw)：x' = c·x + s·z、z' = −s·x + c·z
        float m[3][3];
        for (int col = 0; col < 3; col++) {
            m[0][col] = cy * r[0][col] + sy * r[2][col];
            m[1][col] = r[1][col];
            m[2][col] = -sy * r[0][col] + cy * r[2][col];
        }
        float rot[9];  // GLSL mat3 是 column-major
        for (int col = 0; col < 3; col++) {
            for (int row = 0; row < 3; row++) {
                rot[col * 3 + row] = m[row][col];
            }
        }
        const XrFovf& f = views[e].fov;
        float tanv[4] = {std::tan(f.angleLeft), std::tan(f.angleRight), std::tan(f.angleUp), std::tan(f.angleDown)};
        float src[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        if (stereo == 1) {
            src[0] = e == 0 ? 0.0f : 0.5f;
            src[2] = 0.5f;
        }
        else if (stereo == 2) {
            src[1] = e == 0 ? 0.0f : 0.5f;
            src[3] = 0.5f;
        }
        float off[2] = {static_cast<float>(x0), 0.0f};
        float esz[2] = {static_cast<float>(eyeW), static_cast<float>(eyeH)};
        // §VR-PLAYER-DETECT：魚眼的 proj＝1000＋視角（playerfmt::layoutCode）→ 4＋視角÷1000
        float mode[2] = {proj >= 1000 ? 4.0f + static_cast<float>(proj - 1000) / 1000.0f : static_cast<float>(proj), linear ? 1.0f : 0.0f};
        pl_shader sh = pl_dispatch_begin(m_DpFrame);
        pl_shader_desc dd[1] = {sampledTex("vs_equi", m_Equi[slot])};
        pl_shader_var vv[6] = {};
        vv[0].var = pl_var_mat3("vs_rot");
        vv[0].data = rot;
        vv[0].dynamic = true;
        vv[1].var = pl_var_vec4("vs_tan");
        vv[1].data = tanv;
        vv[1].dynamic = true;
        vv[2].var = pl_var_vec4("vs_src");
        vv[2].data = src;
        vv[2].dynamic = true;
        vv[3].var = pl_var_vec2("vs_off");
        vv[3].data = off;
        vv[3].dynamic = true;
        vv[4].var = pl_var_vec2("vs_esz");
        vv[4].data = esz;
        vv[4].dynamic = true;
        vv[5].var = pl_var_vec2("vs_mode");
        vv[5].data = mode;
        vv[5].dynamic = true;
        pl_custom_shader cs = {};
        cs.description = "viple player equirect";
        cs.header = kEquiHeader;
        cs.body = kEquiBody;
        cs.input = PL_SHADER_SIG_NONE;
        cs.output = PL_SHADER_SIG_COLOR;
        cs.descriptors = dd;
        cs.num_descriptors = 1;
        cs.variables = vv;
        cs.num_variables = 6;
        if (!pl_shader_custom(sh, &cs)) {
            pl_dispatch_abort(m_DpFrame, &sh);
            return false;
        }
        pl_dispatch_params dpar = {};
        dpar.shader = &sh;
        dpar.target = target;
        dpar.rect.x0 = x0;
        dpar.rect.y0 = 0;
        dpar.rect.x1 = x0 + eyeW;
        dpar.rect.y1 = eyeH;
        return pl_dispatch_finish(m_DpFrame, &dpar);
    };
    for (int e = 0; e < 2 && ok; e++) {
        ok = drawEye(e, dst, e * eyeW, m_ProjLinear);
    }
    // dev（--xr-dump-frame）：第 600 格把左眼另外畫一張可讀回的存成 PNG（swapchain 影像讀不回來）。只做一次，那一格會卡一下
    if (ok && !m_Config.dumpPath.isEmpty() && ++m_ImmFrames == 600) {
        pl_tex_params tp = {};
        tp.w = eyeW;
        tp.h = eyeH;
        tp.format = pl_find_fmt(g, PL_FMT_UNORM, 4, 8, 8, static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
        tp.renderable = true;
        tp.host_readable = true;
        pl_tex dumpTex = tp.format != nullptr ? pl_tex_create(g, &tp) : nullptr;
        if (dumpTex != nullptr && drawEye(0, dumpTex, 0, false)) {
            QString path = m_Config.dumpPath;
            const int dot = path.lastIndexOf(QLatin1Char('.'));
            // §REVIEW-1119：和 dumpPathFor 一樣。Windows 路徑的資料夾名稱若含 '.'，只看 '/' 會把後綴插進資料夾。
            const int sep = std::max(path.lastIndexOf(QLatin1Char('/')), path.lastIndexOf(QLatin1Char('\\')));
            path.insert(dot > sep ? dot : path.size(), QStringLiteral("-immersive"));
            saveDump(readbackTexture(dumpTex, true), path, eyeW, eyeH);
        }
        pl_tex_destroy(g, &dumpTex);
    }
    // 還給 runtime 之前：交回影像（layout 回到 COLOR_ATTACHMENT_OPTIMAL，GPU 工作在這裡送出）。不等 GPU 做完：
    // runtime 會和 session 用的同一條 queue 同步（OpenXR 的 Vulkan 綁定；範例程式也是送出就 release）。2026-10-19 頭盔：
    // 原本每一格等做完，frame thread 一格要 6.5 ms、漏幀 1.3%（GPU 同時在跑合成器，等的大多是排隊）。
    // 全景材質不必等：render thread 之後寫它的工作排在這一批後面（同一條 queue，libplacebo 會插 barrier）
    pl_vulkan_hold_params hp = {};
    hp.tex = dst;
    hp.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    hp.qf = VK_QUEUE_FAMILY_IGNORED;
    hp.semaphore.sem = m_ProjSem;
    hp.semaphore.value = ++m_ProjSemValue;
    if (!pl_vulkan_hold_ex(g, &hp)) {
        pl_gpu_finish(g);
    }
    submitLock.unlock();
    {
        XrSwapchainImageReleaseInfo ri = xrS<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
        std::lock_guard<std::mutex> lk(m_Ctx->queueMutex());
        xrReleaseSwapchainImage(m_Proj.swapchain, &ri);
    }
    if (!ok) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] immersive shader failed - 180/360 view disabled for this session");
        m_ProjFailed = true;
        return false;
    }
    for (int e = 0; e < 2; e++) {
        out[e].swapchain = m_Proj.swapchain;
        out[e].imageRect.offset = {e * eyeW, 0};
        out[e].imageRect.extent = {eyeW, eyeH};
        out[e].imageArrayIndex = 0;
    }
    return true;
}

void XrVideo::frameEnded(uint64_t generation, uint64_t relNo, bool lower)
{
    const uint64_t t = nowUs();
    std::lock_guard<std::mutex> lk(m_SwMutex);
    if (generation > m_XrAckGeneration) {
        m_XrAckGeneration = generation;
    }
    m_SubLog.note(generation, relNo, lower, t);  // §VR-SYNTH-RING：reuseReal 的送出紀錄（relNo＝0 不記）
}

std::function<std::string()> XrVideo::takeStatsDeferred()
{
    // §VR-LOGASYNC（2026-10-18）：原本整行在 frame thread 算（頭盔上約 200～250 µs，而且三次排序是在 m_StatsMutex 裡做的，
    // decoder 與影像 render thread 也跟著等）。改成鎖裡只把這個視窗的資料整包換出來，排序與組字串在回傳的函式裡做，
    // XrContext 交給 log 執行緒呼叫。換進來的是事先配好空間的新容器，render thread 往裡面推不必配置記憶體
    struct Snap {
        uint64_t received = 0, drawn = 0, overwritten = 0, renderErrors = 0, stallDropped = 0, noMetaDropped = 0;
        uint64_t synthDrawn = 0, synthShown = 0;
        uint32_t synthGap = 0, synthGapUnchecked = 0, synthBusySkip = 0, synthTemporal = 0, srvTemporalDrop = 0;  // §VR-SYNTH-GAP／BUSY／TEMPORAL
        uint32_t srvNoRef = 0, srvRingRef = 0;  // §VR-SYNTH-SRVREF
        uint32_t reuseEarly = 0, reuseEarlyMaxUs = 0, reuseSkip = 0, reuseGap[4] = {};  // §VR-SWAP-REUSE
        uint32_t reuseReal[3] = {};  // §VR-SYNTH-RING
        uint32_t swapSwitch = 0, switchMissed = 0;  // §VR-SYNTH-SHARED：10 秒視窗的切換次數與切換時漏掉的影格
        bool tl = false;  // §VR-SYNTH-TIMELINE
        xrtl::Cadence cad;
        int64_t tlDelay = 0;
        uint32_t tlUp = 0, tlDown = 0, tlExtra = 0, mvWaitN = 0, mvWaitHit = 0, mvWaitMaxUs = 0, mvReuse = 0;
        int ring = 0;
        bool synth = false, synthFailed = false, jitter = false, swapRing = false;
        bool flat = false;
        uint32_t flatVec = 0, flatStatic = 0, flatLow = 0, flatNone = 0, flatHold = 0, flatSlow = 0;
        float flatK = 0.5f;
        const char* mode = "";
        uint32_t w = 0, h = 0;
        std::vector<uint32_t> cpu, gpu, synthGpu, jit;
        RenderDiag diag;
    };
    auto snap = std::make_shared<Snap>();
    for (std::vector<uint32_t>* v : {&snap->cpu, &snap->gpu, &snap->synthGpu, &snap->jit}) {
        v->reserve(2048);
    }
    // 換進 m_Diag 的那一包（鎖外先配好；分位數的緩衝區 rank 不在這裡配，到了算的時候才配，不在 frame thread 清 64 KB）
    for (std::vector<uint32_t>* v : {&snap->diag.mboxUs, &snap->diag.swWaitUs, &snap->diag.subPhaseUs, &snap->diag.donePhaseUs,
                                     &snap->diag.synthSubPhaseUs, &snap->diag.synthDonePhaseUs}) {
        v->reserve(2048);
    }
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        snap->received = m_Received;
        snap->drawn = m_Drawn;
        snap->overwritten = m_Overwritten;
        snap->renderErrors = m_RenderErrors;
        snap->stallDropped = m_TestStallDropped.load(std::memory_order_relaxed);
        snap->noMetaDropped = m_NoMetaDropped;
        snap->mode = modeName(static_cast<int>(m_Mode));
        snap->w = m_Sw.width;
        snap->h = m_Sw.height;
        if (snap->w == 0 && ringOn()) {
            // §PERF-1113（量測修正）：開緩衝時 swapchain 都放在 m_RingSets，只有正在畫的那一張會暫時換進 m_Sw
            // （換進換出都在這把 m_StatsMutex 內），其餘時間 m_Sw 是空的，這一行就印成 0x0。改讀任一條有尺寸的
            for (int i = 0; i < ringSize(); i++) {
                if (m_RingSets[i].width != 0) {
                    snap->w = m_RingSets[i].width;
                    snap->h = m_RingSets[i].height;
                    break;
                }
            }
        }
        snap->synth = m_Config.synth;
        snap->flat = m_Config.flatSynth;
        if (snap->flat) {
            snap->flatVec = m_FlatVec.exchange(0, std::memory_order_relaxed);
            snap->flatStatic = m_FlatStatic.exchange(0, std::memory_order_relaxed);
            snap->flatLow = m_FlatLow.exchange(0, std::memory_order_relaxed);
            snap->flatNone = m_FlatNone.exchange(0, std::memory_order_relaxed);
            snap->flatHold = m_FlatHold.exchange(0, std::memory_order_relaxed);
            snap->flatSlow = m_FlatSlow.exchange(0, std::memory_order_relaxed);
            snap->flatK = m_FlatSlotK.load(std::memory_order_relaxed);
        }
        snap->jitter = m_Jitter.enabled();
        snap->swapRing = m_SynthCapable;
        if (m_SynthCapable) {
            const uint32_t sw = m_SwitchStats.switches();
            const uint32_t ms = m_SwitchStats.missed() + m_SwitchStats.windowMissed();
            snap->swapSwitch = sw - m_StatSwitchLast;
            snap->switchMissed = ms - m_StatMissedLast;
            m_StatSwitchLast = sw;
            m_StatMissedLast = ms;
        }
        snap->cpu.swap(m_CpuUs);
        snap->gpu.swap(m_GpuUs);
        if (snap->synth) {
            // §VR-SYNTH：這個視窗合成了幾張、顯示了幾次合成的那一格
            snap->synthDrawn = m_SynthDrawn;
            snap->synthShown = m_SynthShown.exchange(0, std::memory_order_relaxed);
            snap->synthFailed = m_SynthFailed.load(std::memory_order_relaxed);
            snap->synthGpu.swap(m_SynthGpuUs);
            m_SynthDrawn = 0;
            snap->synthGap = m_SynthGap.exchange(0, std::memory_order_relaxed);
            snap->synthGapUnchecked = m_SynthGapUnchecked.exchange(0, std::memory_order_relaxed);
            snap->synthBusySkip = m_SynthBusySkip.exchange(0, std::memory_order_relaxed);
            snap->synthTemporal = m_SynthTemporal.exchange(0, std::memory_order_relaxed);
            snap->srvTemporalDrop = m_SrvTemporalDrop.exchange(0, std::memory_order_relaxed);
            snap->srvNoRef = m_SrvNoRef.exchange(0, std::memory_order_relaxed);
            snap->srvRingRef = m_SrvRingRef.exchange(0, std::memory_order_relaxed);
            snap->reuseEarly = m_ReuseEarly.exchange(0, std::memory_order_relaxed);
            snap->reuseEarlyMaxUs = m_ReuseEarlyMaxUs.exchange(0, std::memory_order_relaxed);
            snap->reuseSkip = m_ReuseSkip.exchange(0, std::memory_order_relaxed);
            for (int c = 0; c < 4; c++) {
                snap->reuseGap[c] = m_ReuseGap[c].exchange(0, std::memory_order_relaxed);
            }
            for (int c = 0; c < 3; c++) {
                snap->reuseReal[c] = m_ReuseReal[c].exchange(0, std::memory_order_relaxed);
            }
            snap->ring = ringOn() ? ringSize() : 1;
            snap->tl = timelineOn();
            {
                std::lock_guard<std::mutex> sw(m_SwMutex);
                snap->cad = m_TlCad.take();
                snap->tlDelay = m_TlClock.want() == xrtl::kNone ? 0 : m_TlClock.want() - m_Published.at;
                snap->tlUp = m_TlClock.ups();
                snap->tlDown = m_TlClock.downs();
            }
            snap->tlExtra = m_TlExtra.exchange(0, std::memory_order_relaxed);
            snap->mvWaitN = m_MvWaitN.exchange(0, std::memory_order_relaxed);
            snap->mvWaitHit = m_MvWaitHit.exchange(0, std::memory_order_relaxed);
            snap->mvWaitMaxUs = m_MvWaitMaxUs.exchange(0, std::memory_order_relaxed);
            snap->mvReuse = m_MvReuse.exchange(0, std::memory_order_relaxed);
        }
        if (snap->jitter) {
            snap->jit.swap(m_JitUs);
        }
        m_Received = m_Drawn = m_Overwritten = m_RenderErrors = 0;
        std::swap(m_Diag, snap->diag);  // 新的那一包已經配好空間；換出來的這一包交給回傳的函式
    }
    return [snap]() -> std::string {
        auto pct = [](std::vector<uint32_t>& v, double* p50, double* p95) {
            *p50 = *p95 = 0.0;
            if (v.empty()) {
                return;
            }
            std::sort(v.begin(), v.end());
            *p50 = v[v.size() / 2] / 1000.0;
            *p95 = v[std::min(v.size() - 1, (v.size() * 95) / 100)] / 1000.0;
        };
        Snap& d = *snap;
        double c50, c95, g50, g95, s50, s95;
        pct(d.cpu, &c50, &c95);
        pct(d.gpu, &g50, &g95);
        pct(d.synthGpu, &s50, &s95);
        QString line = QStringLiteral("recv=%1 drawn=%2 overwritten=%3 errors=%4 renderThread cpu p50=%5 p95=%6 ms "
                                      "gpu p50=%7 p95=%8 ms mode=%9 %10x%11 stallDropped=%12 noMetaDropped=%13")
                           .arg(d.received).arg(d.drawn).arg(d.overwritten).arg(d.renderErrors)
                           .arg(c50, 0, 'f', 2).arg(c95, 0, 'f', 2).arg(g50, 0, 'f', 2).arg(g95, 0, 'f', 2)
                           .arg(QLatin1String(d.mode))
                           .arg(d.w).arg(d.h).arg(d.stallDropped).arg(d.noMetaDropped);
        if (d.synth) {
            // 第五版起真的那一張先發布：上面的 gpu 是真的那一張，synthGpu 是之後合成那一張多花的時間
            line += QStringLiteral(" synth drawn=%1 shown=%2 synthGpu p50=%3 p95=%4 ms%5").arg(d.synthDrawn)
                        .arg(d.synthShown)
                        .arg(s50, 0, 'f', 2).arg(s95, 0, 'f', 2)
                        .arg(d.synthFailed ? QStringLiteral(" (FAILED: off)") : QString());
        }
        if (d.jitter) {
            // dev（--vr-test-jitter）：這個視窗有幾張被延後、延後時間的 p95
            double j50, j95;
            const size_t n = d.jit.size();
            pct(d.jit, &j50, &j95);
            line += QStringLiteral(" jit n=%1 p95=%2 ms").arg(n).arg(j95, 0, 'f', 2);
        }
        d.diag.rank.prepare();  // 已經配過的話不會再配
        std::string out = line.toStdString() + d.diag.statsTail(d.synth);
        if (d.synth) {
            // 行尾新增（前面的欄位不動）：gap＝中間少一張仍然補了的張數、gapNoRef＝少一張但沒有上一張的位移場可以核對所以沒補、
            // busySkip＝下一張已經在等所以沒畫補出來那一半的張數、tCheck＝位移場和上一張核對過的張數、
            // srvDrop＝主機向量被核對掉的格數（頭盔自己估的在 shader 裡做，沒有格數）
            // §VR-SYNTH-SRVREF（行尾再新增）：srvNoRef＝主機向量沒有前一張的可以核對所以沒補的張數、
            // srvRingRef＝參考的那一份是從收包的環裡查到的張數（上一張被略過、被蓋掉或向量晚到）
            // §VR-SWAP-REUSE（行尾再新增）：reuseSkip＝補幀那一半要用的 swapchain 影像太快輪回來所以沒補的張數、
            // reuseEarly＝拿到影像時不到一個顯示週期、但照樣畫了的次數／離一個顯示週期最多還差多久（µs；沒有處理，只量測：
            // 真的那一半與輪流順序猜錯的時候）、reuseGap＝要改寫的那一塊距離「最後一次可能被送出去」
            // 不到 0.5／0.75／1／1.25 個顯示週期的次數（處理之前量的；前三級的總和＝reuseSkip＋reuseEarly）
            out += QStringLiteral(" | synth gap=%1 gapNoRef=%2 busySkip=%3 tCheck=%4 srvDrop=%5 srvNoRef=%6 srvRingRef=%7 reuseSkip=%8 reuseEarly=%9/%10us")
                       .arg(d.synthGap).arg(d.synthGapUnchecked).arg(d.synthBusySkip).arg(d.synthTemporal).arg(d.srvTemporalDrop)
                       .arg(d.srvNoRef).arg(d.srvRingRef).arg(d.reuseSkip).arg(d.reuseEarly).arg(d.reuseEarlyMaxUs)
                       .toStdString();
            out += QStringLiteral(" reuseGap=%1,%2,%3,%4").arg(d.reuseGap[0]).arg(d.reuseGap[1]).arg(d.reuseGap[2]).arg(d.reuseGap[3]).toStdString();
            // §VR-SYNTH-RING（行尾再新增）：ring＝補幀輪流用幾條 swapchain（1＝2.0.438 以前的單一條）；reuseReal＝改寫的那一塊
            // 真的被 xrEndFrame 送出過、離最後一次送出不到 0.5／0.75／1 個顯示週期的次數（frame thread 的送出紀錄，不是上界）
            out += QStringLiteral(" ring=%1 reuseReal=%2,%3,%4").arg(d.ring).arg(d.reuseReal[0]).arg(d.reuseReal[1]).arg(d.reuseReal[2])
                       .toStdString();
        }
        if (d.synth && d.tl) {
            // §VR-SYNTH-TIMELINE（行尾再新增；說明在 docs/log_tags.md）
            const xrtl::Cadence& c = d.cad;
            out += QStringLiteral(" | timeline even=%1/%2 stuck=%3 back=%4 jump=%5 shown=%6,%7,%8,%9,%10,%11")
                       .arg(c.even).arg(c.total).arg(c.stuck).arg(c.back).arg(c.jump)
                       .arg(c.step[0]).arg(c.step[1]).arg(c.step[2]).arg(c.step[3]).arg(c.step[4]).arg(c.step[5]).toStdString();
            out += QStringLiteral(" ahead=%1 adj=%2/%3 extra=%4 mvWait=%5/%6 max=%7us mvReuse=%8")
                       .arg(d.tlDelay).arg(d.tlUp).arg(d.tlDown).arg(d.tlExtra).arg(d.mvWaitHit).arg(d.mvWaitN).arg(d.mvWaitMaxUs)
                       .arg(d.mvReuse).toStdString();
        }
        if (d.swapRing) {
            // §VR-SYNTH-SHARED：四條共用 swapchain 的會話，行尾多這兩個（全速與補幀的視窗都印）：
            // swapSwitch＝這 10 秒內全速↔半速補幀的切換次數、switchMissed＝切換視窗內丟掉的影格數
            out += QStringLiteral(" swapSwitch=%1 switchMissed=%2").arg(d.swapSwitch).arg(d.switchMissed).toStdString();
        }
        if (d.flat) {
            // §FLAT-SYNTH：平面桌面補幀的 10 秒分項（有向量／靜止／低信心／沒有可用向量；k＝一格推幾個向量、hold＝重複影像接著推、slow＝內容太慢不補）
            out += QStringLiteral(" | flat synth vec=%1 static=%2 low=%3 none=%4 k=%5 hold=%6 slow=%7")
                       .arg(d.flatVec).arg(d.flatStatic).arg(d.flatLow).arg(d.flatNone)
                       .arg(d.flatK, 0, 'f', 3).arg(d.flatHold).arg(d.flatSlow).toStdString();
        }
        return out;
    };
}
