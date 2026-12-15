// VipleStream §I.F — NCNN-Vulkan FRUC backend (phase 1: probe-only).

#ifdef _WIN32

#include "ncnnfruc.h"
#include "ncnn_rife_warp.h"
#include "rife_native_vk.h"  // §J.3.e.X Final.3b — native RIFE Vulkan executor
#include "vulkanvideo.h"  // §J.3.b.1 probe
#include "path.h"
#include "modelfetcher.h"  // §SLIM 2026-05-21 — lazy-fetch flownet.bin

#include <SDL.h>
#include <QDir>
#include <QFile>        // §SLIM 2026-05-21 — ensureRifeModelDir cache copies
#include <QFileInfo>    // §SLIM 2026-05-21 — model dir resolution

#include <dxgi1_2.h>
#include <d3d11_4.h>     // §J.1: ID3D11Device5, ID3D11Fence, ID3D11DeviceContext4
#include <wrl/client.h>

// vulkan_win32.h pulls in the Win32-specific structs (VkImportMemoryWin32HandleInfoKHR,
// VkMemoryWin32HandlePropertiesKHR) and PFN typedefs that vulkan_core.h alone doesn't.
// Define VK_USE_PLATFORM_WIN32_KHR so vulkan.h opts those into its include chain.
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR 1
#endif
#include <vulkan/vulkan_win32.h>

#include <ncnn/net.h>
#include <ncnn/gpu.h>
#include <ncnn/mat.h>
#include <ncnn/pipeline.h>
#include <ncnn/option.h>
#include <ncnn/command.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace {

// §SLIM 2026-05-23 — ensureRifeModelDir() moved to modelfetcher.cpp so
// VkFrucRenderer's Vulkan Native-RIFE path can share the same lazy-fetch
// resolver.  Existing call sites in this file (line 1063 / 2714) keep
// working unchanged because the free function is now declared in
// modelfetcher.h (already #included on line 10).  Log prefix changed
// [VIPLE-FRUC-NCNN] → [VIPLE-FRUC-MODEL] inside the helper now that both
// backends share it.

// Median of a small float vector (no need for nth_element optimisation).
double median(std::vector<double> xs)
{
    if (xs.empty()) return 0.0;
    std::sort(xs.begin(), xs.end());
    return xs[xs.size() / 2];
}

// v1.3.44 — process-lifetime singleton instead of refcounted lifecycle.
//
// The previous refcount design (v1.3.19+) was:
//   acquire: refcount 0→1 → ncnn::create_gpu_instance()
//   release: refcount 1→0 → ncnn::destroy_gpu_instance()
//
// User-reported crash on v1.3.43 (1080p / 180 fps stream, AV1 codec
// re-init triggered second cascade): m_Net->set_vulkan_device(0) inside
// loadModel step 2/6 unhandled exception on the SECOND NcnnFRUC instance.
// Even with VIPLE_FRUC_NCNN_SHARED unset (B.4 init code skipped entirely),
// the crash still hit — proving the bug is in ncnn's destroy→re-create
// cycle, not in our code.
//
// ncnn's destroy_gpu_instance() calls glslang::FinalizeProcess() and
// vkDestroyInstance(); create_gpu_instance() calls glslang::InitializeProcess()
// and vkCreateInstance().  In theory these are paired and idempotent.  In
// practice on RTX 3060 Laptop + NV 596.84 the second VulkanDevice ctor
// hits a fault inside glslang state initialization (possibly NCNN built
// with glslang version that doesn't fully reset Finalize→Initialize state).
//
// Fix: never call destroy_gpu_instance.  Acquire once on first NcnnFRUC,
// stay alive for process lifetime.  Memory cost: one VkInstance + one
// VulkanDevice + glslang state ≈ ~10-20 MB.  Acceptable trade for
// robustness — there's no scenario where the user benefits from
// teardown of these singletons (we're a single-process desktop app).
std::atomic<bool> g_NcnnGpuInitialized { false };
std::mutex g_NcnnGpuMutex;

bool acquireNcnnGpu()
{
    // §REVIEW-1215 R061：用 mutex 序列化整個初始化流程；原本先 CAS 設 true 會讓第二條執行緒把「初始化中」當成已完成，失敗時也無法安全重試。
    std::lock_guard<std::mutex> guard(g_NcnnGpuMutex);
    if (g_NcnnGpuInitialized.load(std::memory_order_acquire)) {
        return true;
    }
    if (ncnn::create_gpu_instance() != 0) {
        return false;
    }
    g_NcnnGpuInitialized.store(true, std::memory_order_release);
    return true;
}

void releaseNcnnGpu()
{
    // No-op — process-lifetime singleton.  See comment above acquireNcnnGpu.
}

HMODULE loadVulkanRuntime()
{
    // §REVIEW-1215 R061：與 NvOFRUC 相同，不用相對名稱讓 Windows 從目前工作目錄搜尋 DLL。
    return ::LoadLibraryExW(L"vulkan-1.dll", nullptr,
                            LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

} // namespace

// VipleStream §J.3.e.1.c — throwaway probe of ncnn::create_gpu_instance_external.
// Gated on VIPLE_NCNN_EXTERNAL_PROBE=1.  Creates a minimal VkInstance +
// VkDevice locally, hands them to ncnn via the new external API, sanity-checks
// that ncnn::get_gpu_device(0)->vkdevice() returns the SAME VkDevice we passed
// in, then tears everything down.
//
// Side-effect: claims the ncnn process-singleton in external mode.  After the
// probe, destroy_gpu_instance() releases the singleton (g_external_mode reset
// at end of destroy).  Subsequent NcnnFRUC initialization will fail because
// process-lifetime singleton expects monotonic acquire — caller must abort
// init when this probe is enabled.  This is fine: probe is dev-only; production
// users never set the env var.
//
// Idempotent — only the first call runs the probe; later calls log + no-op.
// Returns true if the API contract held end-to-end; false on any failure.
namespace ncnnfruc {
bool runExternalApiProbe()
{
    static std::atomic<bool> s_AlreadyRan { false };
    bool expected = false;
    if (!s_AlreadyRan.compare_exchange_strong(expected, true)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c external probe: already ran this session, skipping");
        return false;
    }

    // §REVIEW-1215 R061：探測結束會 destroy_gpu_instance()，若行程已有其他 ncnn 使用者就必須跳過，
    // 否則會拆掉 process-lifetime 單例，讓既有的 m_Net／VkMat／fence semaphore 變成懸空。
    std::lock_guard<std::mutex> gpuGuard(g_NcnnGpuMutex);
    if (g_NcnnGpuInitialized.load(std::memory_order_acquire)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c external probe: ncnn gpu instance already initialized, skipping");
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] §J.3.e.1.c external probe: starting");

    // Dynamically load vulkan-1.dll — moonlight-qt does not link
    // vulkan-1.lib directly (NCNN handles all Vulkan internally).
    HMODULE vkLib = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vkLib) vkLib = loadVulkanRuntime();
    if (!vkLib) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: vulkan-1.dll not loadable");
        return false;
    }

    auto pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        ::GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
    auto pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        ::GetProcAddress(vkLib, "vkCreateInstance"));
    if (!pfnGetInstanceProcAddr || !pfnCreateInstance) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: vulkan-1.dll missing entry points");
        return false;
    }

    VkInstance vkInstance = VK_NULL_HANDLE;
    VkDevice   vkDevice   = VK_NULL_HANDLE;
    VkPhysicalDevice vkPhys = VK_NULL_HANDLE;

    PFN_vkDestroyInstance pfnDestroyInstance = nullptr;
    PFN_vkDestroyDevice   pfnDestroyDevice   = nullptr;

    auto teardown = [&]() {
        if (vkDevice != VK_NULL_HANDLE && pfnDestroyDevice) {
            pfnDestroyDevice(vkDevice, nullptr);
            vkDevice = VK_NULL_HANDLE;
        }
        if (vkInstance != VK_NULL_HANDLE && pfnDestroyInstance) {
            pfnDestroyInstance(vkInstance, nullptr);
            vkInstance = VK_NULL_HANDLE;
        }
    };

    // ---- Create local VkInstance (probe-owned) -----------------------
    {
        VkApplicationInfo appInfo = {};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "VipleStream-NcnnExternalProbe";
        appInfo.apiVersion = VK_API_VERSION_1_2;

        const char* enabledExt[] = {
            "VK_KHR_get_physical_device_properties2",
        };

        VkInstanceCreateInfo ici = {};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &appInfo;
        ici.enabledExtensionCount = (uint32_t)(sizeof(enabledExt) / sizeof(enabledExt[0]));
        ici.ppEnabledExtensionNames = enabledExt;

        VkResult r = pfnCreateInstance(&ici, nullptr, &vkInstance);
        if (r != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: vkCreateInstance failed %d", (int)r);
            return false;
        }
    }

    // Now load instance-level entries.
    pfnDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(
        pfnGetInstanceProcAddr(vkInstance, "vkDestroyInstance"));
    auto pfnEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        pfnGetInstanceProcAddr(vkInstance, "vkEnumeratePhysicalDevices"));
    auto pfnGetPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        pfnGetInstanceProcAddr(vkInstance, "vkGetPhysicalDeviceProperties"));
    auto pfnGetQFProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        pfnGetInstanceProcAddr(vkInstance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto pfnCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(
        pfnGetInstanceProcAddr(vkInstance, "vkCreateDevice"));
    if (!pfnEnumPhys || !pfnGetPhysProps || !pfnGetQFProps || !pfnCreateDevice || !pfnDestroyInstance) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: failed to load instance entries");
        teardown();
        return false;
    }

    // ---- Pick the first physical device ------------------------------
    uint32_t physCount = 0;
    if (pfnEnumPhys(vkInstance, &physCount, nullptr) != VK_SUCCESS || physCount == 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: no physical devices");
        teardown();
        return false;
    }
    std::vector<VkPhysicalDevice> phys(physCount);
    pfnEnumPhys(vkInstance, &physCount, phys.data());
    vkPhys = phys[0];

    VkPhysicalDeviceProperties physProps;
    pfnGetPhysProps(vkPhys, &physProps);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: picked physical device '%s' (api=%u.%u)",
                physProps.deviceName,
                VK_VERSION_MAJOR(physProps.apiVersion),
                VK_VERSION_MINOR(physProps.apiVersion));

    // ---- Find a compute queue family ---------------------------------
    uint32_t qfCount = 0;
    pfnGetQFProps(vkPhys, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfProps(qfCount);
    pfnGetQFProps(vkPhys, &qfCount, qfProps.data());

    uint32_t computeQF = UINT32_MAX;
    for (uint32_t i = 0; i < qfCount; i++) {
        if (qfProps[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { computeQF = i; break; }
    }
    if (computeQF == UINT32_MAX) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: no compute queue family");
        teardown();
        return false;
    }

    // ---- Create VkDevice with one compute queue ----------------------
    {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci = {};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = computeQF;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        VkDeviceCreateInfo dci = {};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;

        VkResult r = pfnCreateDevice(vkPhys, &dci, nullptr, &vkDevice);
        if (r != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: vkCreateDevice failed %d", (int)r);
            teardown();
            return false;
        }
        pfnDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(
            pfnGetInstanceProcAddr(vkInstance, "vkDestroyDevice"));
    }

    // ---- Hand to ncnn via the new external API -----------------------
    int rc = ncnn::create_gpu_instance_external(
        vkInstance, vkPhys, vkDevice,
        /*compute*/  computeQF, 1,
        /*graphics*/ computeQF, 1,
        /*transfer*/ computeQF, 1);
    if (rc != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: ncnn::create_gpu_instance_external failed rc=%d", rc);
        teardown();
        return false;
    }

    bool ok = true;

    // ---- Verify ncnn picked up our handles ---------------------------
    {
        const int gpuCount = ncnn::get_gpu_count();
        if (gpuCount < 1) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: ncnn::get_gpu_count() returned %d", gpuCount);
            ok = false;
        } else {
            const ncnn::GpuInfo& gi = ncnn::get_gpu_info(0);
            ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(0);
            if (!vkdev) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: ncnn::get_gpu_device(0) returned nullptr");
                ok = false;
            } else {
                VkDevice ncnnDevice = vkdev->vkdevice();
                if (ncnnDevice != vkDevice) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: VkDevice mismatch — ncnn d->device=%p, expected=%p",
                                (void*)ncnnDevice, (void*)vkDevice);
                    ok = false;
                } else {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: VkDevice handed off to ncnn — d->device=%p (matches caller); "
                                "GpuInfo.device_name='%s' subgroup=%u fp16-arith=%d compute_qfi=%u",
                                (void*)ncnnDevice, gi.device_name(),
                                gi.subgroup_size(),
                                gi.support_fp16_arithmetic() ? 1 : 0,
                                gi.compute_queue_family_index());
                }
            }
        }
    }

    // ---- Teardown ----------------------------------------------------
    ncnn::destroy_gpu_instance();
    teardown();

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] §J.3.e.1.c probe: %s", ok ? "PASS" : "FAIL");
    return ok;
}
} // namespace ncnnfruc

// §J.3.e.X Final.3b 2026-05-08 — native RIFE Vulkan executor lazy-init bridge.
//
// Owns a dedicated VkInstance / VkDevice (independent of ncnn singleton) so
// adding/removing this path doesn't affect ncnn lifecycle.  Per-frame I/O is
// CPU-side via float* arrays; matches the ncnn::Mat layout already used at
// the production submitFrame call.
//
// Lives in anonymous namespace, stored on NcnnFRUC as void* — header doesn't
// drag in rife_native_vk.h.
namespace {
struct RifeNativeBridge {
    // Owned Vulkan handles.
    void*  vkLib              = nullptr;  // HMODULE (Win) / void* (Linux dlopen)
    void*  pfnGetInstanceProcAddr = nullptr;  // PFN_vkGetInstanceProcAddr
    VkInstance       vkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice vkPhys     = VK_NULL_HANDLE;
    VkDevice         vkDevice   = VK_NULL_HANDLE;
    VkQueue          vkQueue    = VK_NULL_HANDLE;
    uint32_t         queueFamily = UINT32_MAX;
    PFN_vkDestroyInstance pfnDestroyInstance = nullptr;
    PFN_vkDestroyDevice   pfnDestroyDevice   = nullptr;

    // The executor + reusable I/O staging buffers.
    viple::rife_native_vk::RifeNativeExecutor executor;
    std::vector<float> in0;   // CHW packed prev RGB
    std::vector<float> in1;   // CHW packed curr RGB
    std::vector<float> out;   // CHW packed interp RGB
    int width  = 0;
    int height = 0;
};

// Build a fresh VkInstance / VkDevice for native RIFE.  Mirrors
// runConv2DGpuTestStandalone in rife_native_vk.cpp but without teardown
// at end (caller owns lifetime).
bool createDedicatedVulkanCtxForNativeRife(RifeNativeBridge& impl)
{
#ifdef _WIN32
    HMODULE vkLib = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vkLib) vkLib = loadVulkanRuntime();
    if (!vkLib) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC-NCNN] Final.3b: vulkan-1.dll not loadable");
        return false;
    }
    impl.vkLib = (void*)vkLib;
    auto pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        ::GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
#else
    void* vkLib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!vkLib) vkLib = dlopen("libvulkan.so", RTLD_NOW);
    if (!vkLib) return false;
    impl.vkLib = vkLib;
    auto pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(vkLib, "vkGetInstanceProcAddr"));
#endif
    if (!pfnGetInstanceProcAddr) return false;
    impl.pfnGetInstanceProcAddr = (void*)pfnGetInstanceProcAddr;

    // VkInstance.
    auto pfnCreateInstance = (PFN_vkCreateInstance)pfnGetInstanceProcAddr(nullptr, "vkCreateInstance");
    if (!pfnCreateInstance) return false;
    VkApplicationInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "VipleStream-RifeNativeProd";
    ai.apiVersion = VK_API_VERSION_1_2;
    const char* exts[] = { "VK_KHR_get_physical_device_properties2" };
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = exts;
    if (pfnCreateInstance(&ici, nullptr, &impl.vkInstance) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC-NCNN] Final.3b: vkCreateInstance failed");
        return false;
    }
    impl.pfnDestroyInstance = (PFN_vkDestroyInstance)pfnGetInstanceProcAddr(
        impl.vkInstance, "vkDestroyInstance");

    // Pick first discrete GPU; fall back to first available.
    auto pfnEnumPhys = (PFN_vkEnumeratePhysicalDevices)pfnGetInstanceProcAddr(
        impl.vkInstance, "vkEnumeratePhysicalDevices");
    auto pfnGetPhysProps = (PFN_vkGetPhysicalDeviceProperties)pfnGetInstanceProcAddr(
        impl.vkInstance, "vkGetPhysicalDeviceProperties");
    auto pfnGetQFProps = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)pfnGetInstanceProcAddr(
        impl.vkInstance, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto pfnCreateDevice = (PFN_vkCreateDevice)pfnGetInstanceProcAddr(
        impl.vkInstance, "vkCreateDevice");
    if (!pfnEnumPhys || !pfnGetPhysProps || !pfnGetQFProps || !pfnCreateDevice) {
        return false;
    }
    uint32_t physCount = 0;
    pfnEnumPhys(impl.vkInstance, &physCount, nullptr);
    if (physCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC-NCNN] Final.3b: no Vulkan physical device");
        return false;
    }
    std::vector<VkPhysicalDevice> phys(physCount);
    pfnEnumPhys(impl.vkInstance, &physCount, phys.data());
    for (auto p : phys) {
        VkPhysicalDeviceProperties props = {};
        pfnGetPhysProps(p, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            impl.vkPhys = p;
            break;
        }
    }
    if (impl.vkPhys == VK_NULL_HANDLE) impl.vkPhys = phys[0];

    // Find compute-capable queue family.
    uint32_t qfCount = 0;
    pfnGetQFProps(impl.vkPhys, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfProps(qfCount);
    pfnGetQFProps(impl.vkPhys, &qfCount, qfProps.data());
    for (uint32_t i = 0; i < qfCount; i++) {
        if (qfProps[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            impl.queueFamily = i;
            break;
        }
    }
    if (impl.queueFamily == UINT32_MAX) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC-NCNN] Final.3b: no compute queue family");
        return false;
    }

    // VkDevice with one compute queue.  Try minimal first (no features pNext);
    // some NV drivers report VK_ERROR_INITIALIZATION_FAILED on second VkDevice
    // creation when the feature pNext chain has any check.  If minimal works,
    // RifeNativeExecutor's shaders will use whatever core features are
    // available on the physical device anyway.
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = impl.queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkResult dcRes = pfnCreateDevice(impl.vkPhys, &dci, nullptr, &impl.vkDevice);
    if (dcRes != VK_SUCCESS) {
        // Try with storageBuffer16BitAccess feature (4Y.5a needs it).
        VkPhysicalDevice16BitStorageFeatures features16 = {};
        features16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
        features16.storageBuffer16BitAccess = VK_TRUE;
        dci.pNext = &features16;
        dcRes = pfnCreateDevice(impl.vkPhys, &dci, nullptr, &impl.vkDevice);
        if (dcRes != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-FRUC-NCNN] Final.3b: vkCreateDevice failed VkResult=%d "
                         "(QF=%u, both minimal and features16 attempts failed — "
                         "NV driver may not allow 2nd VkDevice while ncnn holds one)",
                         (int)dcRes, impl.queueFamily);
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] Final.3b: vkCreateDevice succeeded with features16 fallback");
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] Final.3b: vkCreateDevice succeeded (minimal, no features pNext)");
    }
    impl.pfnDestroyDevice = (PFN_vkDestroyDevice)pfnGetInstanceProcAddr(
        impl.vkInstance, "vkDestroyDevice");
    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstanceProcAddr(
        impl.vkInstance, "vkGetDeviceProcAddr");
    auto pfnGetDeviceQueue = (PFN_vkGetDeviceQueue)pfnGetDevPa(
        impl.vkDevice, "vkGetDeviceQueue");
    pfnGetDeviceQueue(impl.vkDevice, impl.queueFamily, 0, &impl.vkQueue);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] Final.3b: dedicated Vulkan ctx built "
                "(VkInstance=%p VkPhys=%p VkDevice=%p VkQueue=%p QF=%u)",
                (void*)impl.vkInstance, (void*)impl.vkPhys,
                (void*)impl.vkDevice, (void*)impl.vkQueue, impl.queueFamily);
    return true;
}
} // namespace (anonymous)

NcnnFRUC::NcnnFRUC() = default;

NcnnFRUC::~NcnnFRUC()
{
    destroy();
}

bool NcnnFRUC::initialize(ID3D11Device* device, uint32_t width, uint32_t height)
{
    if (!device || width == 0 || height == 0) return false;

    // §J.3.e.1.c — opt-in throwaway probe of ncnn::create_gpu_instance_external.
    // Runs once per process, claims and releases the ncnn singleton.  When set,
    // this NcnnFRUC instance refuses to init so the cascade falls through to
    // DirectMLFRUC / GenericFRUC.  Dev-only flag.
    if (const char* probeEnv = SDL_getenv("VIPLE_NCNN_EXTERNAL_PROBE")) {
        if (SDL_atoi(probeEnv) != 0) {
            (void)ncnnfruc::runExternalApiProbe();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] §J.3.e.1.c VIPLE_NCNN_EXTERNAL_PROBE set — declining "
                        "NcnnFRUC initialization so cascade falls through");
            return false;
        }
    }

    m_Device = device;
    m_Width  = width;
    m_Height = height;

    // Acquire the global ncnn Vulkan instance.  Failure here means no
    // Vulkan loader / no compatible GPU — caller will fall through to
    // DirectMLFRUC / GenericFRUC.
    if (!acquireNcnnGpu()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] ncnn::create_gpu_instance() failed — "
                    "Vulkan loader missing or no compatible GPU");
        return false;
    }

    const int gpuCount = ncnn::get_gpu_count();
    if (gpuCount <= 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] no Vulkan-capable GPU enumerated by ncnn");
        releaseNcnnGpu();
        return false;
    }

    // Pick GPU 0 by default.  Future iteration: pick the same GPU
    // that's running the D3D11 renderer (LUID match) so the eventual
    // shared-texture bridge doesn't have to cross GPUs.
    m_GpuIndex = 0;
    const ncnn::GpuInfo& gi = ncnn::get_gpu_info(m_GpuIndex);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] picked GPU %d: %s "
                "(api=%u.%u driver=%u.%u, fp16-pack=%d/storage=%d/arith=%d, "
                "subgroup=%u, queueC=%u/T=%u)",
                m_GpuIndex, gi.device_name(),
                VK_VERSION_MAJOR(gi.api_version()),
                VK_VERSION_MINOR(gi.api_version()),
                VK_VERSION_MAJOR(gi.driver_version()),
                VK_VERSION_MINOR(gi.driver_version()),
                gi.support_fp16_packed() ? 1 : 0,
                gi.support_fp16_storage() ? 1 : 0,
                gi.support_fp16_arithmetic() ? 1 : 0,
                gi.subgroup_size(),
                gi.compute_queue_count(),
                gi.transfer_queue_count());

    if (!loadModel()) {
        releaseNcnnGpu();
        return false;
    }

    // §I.F Phase A.5 (v1.3.21) — full D3D11 texture set for CPU-staged
    // bridge between D3D11 (caller) and ncnn::Mat (NCNN Vulkan).
    //
    // Render → caller writes decoded RGBA8 frame here (RTV).
    // Staging-curr → CopyResource() target, CPU-readable, used to lift
    //                pixels into m_PrevMat for the next inference.
    // Output → Vulkan-side interp result lands here (after staging-out
    //          → CopyResource), caller blits to swapchain via SRV.
    // Staging-out → CPU-writable, holds ncnn output until CopyResource.
    // Phase B.2: SHARED_NTHANDLE on render + output textures so we
    // can export DXGI handles for Vulkan import (B.3).  The flag set
    // is identical to DirectMLFRUC's createD3D11Textures (which uses
    // the same handles for D3D12 / DML EP wrap).
    D3D11_TEXTURE2D_DESC renderDesc = {};
    renderDesc.Width = m_Width;
    renderDesc.Height = m_Height;
    renderDesc.MipLevels = 1;
    renderDesc.ArraySize = 1;
    renderDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    renderDesc.SampleDesc.Count = 1;
    renderDesc.Usage = D3D11_USAGE_DEFAULT;
    renderDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    renderDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    if (FAILED(m_Device->CreateTexture2D(&renderDesc, nullptr, m_RenderTex.GetAddressOf())) ||
        FAILED(m_Device->CreateRenderTargetView(m_RenderTex.Get(), nullptr, m_RenderRTV.GetAddressOf())) ||
        FAILED(m_Device->CreateShaderResourceView(m_RenderTex.Get(), nullptr, m_LastSRV.GetAddressOf()))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] render-tex creation failed");
        destroy();
        return false;
    }

    // §B-DUMP-NCNN-FIX 2026-05-07 — when phase-B.4 shared path is OFF
    // (default), m_OutputTex is only ever written via CopyResource from
    // m_StagingOutTex on the SAME D3D11 device.  Empirically the
    // SHARED_NTHANDLE | SHARED MiscFlags caused that CopyResource to
    // silently produce zeros on the destination on this NV driver
    // (interp BMPs all-black despite RIFE inference completing).
    // Removing the share flags fixes the CPU-staging output path.
    // Phase B.4 (VIPLE_FRUC_NCNN_SHARED=1) keeps the original flags so
    // Vulkan import still works for that experimental path.
    const bool wantShared =
        qEnvironmentVariableIntValue("VIPLE_FRUC_NCNN_SHARED") != 0;
    D3D11_TEXTURE2D_DESC outDesc = renderDesc;
    if (wantShared) {
        // Phase B.4: Vulkan compute writes via shared NT handle → needs UAV
        outDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    } else {
        // CPU staging path: only ever sample via SRV, so drop UAV +
        // SHARED.  Some D3D11 driver paths handle CopyResource differently
        // for UAV-bound textures; simpler bind = more predictable.
        outDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        outDesc.MiscFlags = 0;
    }
    if (FAILED(m_Device->CreateTexture2D(&outDesc, nullptr, m_OutputTex.GetAddressOf())) ||
        FAILED(m_Device->CreateShaderResourceView(m_OutputTex.Get(), nullptr, m_OutputSRV.GetAddressOf()))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] output-tex creation failed");
        destroy();
        return false;
    }

    if (!wantShared) {
        // §REVIEW-1215 R061：非共享模式沒有 SHARED_NTHANDLE，不要嘗試匯出 handle 或 import，
        // 否則必定失敗並白留 handle；B.3 路徑只在實驗模式開啟。
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4 disabled (default). "
                    "Set VIPLE_FRUC_NCNN_SHARED=1 to opt into the experimental GPU compute path");
    } else {
        // Export DXGI NT handles — to be opened by Vulkan in B.3.
        // CreateSharedHandle on a DXGIResource1 with name=nullptr,
        // access=GENERIC_ALL gives an unnamed NT handle ownable by us.
        auto exportHandle = [&](ID3D11Texture2D* tex, HANDLE* outHandle, const char* label) -> bool {
            Microsoft::WRL::ComPtr<IDXGIResource1> dxgi;
            if (FAILED(tex->QueryInterface(IID_PPV_ARGS(&dxgi)))) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] QueryInterface(IDXGIResource1) failed for %s", label);
                return false;
            }
            HRESULT hr = dxgi->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, outHandle);
            if (FAILED(hr)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] CreateSharedHandle(%s) failed 0x%08lx",
                            label, hr);
                return false;
            }
            return true;
        };
        if (!exportHandle(m_RenderTex.Get(), &m_SharedRenderHandle, "render") ||
            !exportHandle(m_OutputTex.Get(), &m_SharedOutputHandle, "output")) {
            // Phase A.5 CPU-staging path still works without these handles,
            // so don't fail init — just log + continue.  Close any handle
            // that was already created instead of holding it until destroy().
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] DXGI handle export failed — staying on CPU staging path");
            // §REVIEW-1215 R061：部分匯出成功時把已建立的 handle 關掉並清空，避免整場保留。
            if (m_SharedRenderHandle) {
                ::CloseHandle(m_SharedRenderHandle);
                m_SharedRenderHandle = nullptr;
            }
            if (m_SharedOutputHandle) {
                ::CloseHandle(m_SharedOutputHandle);
                m_SharedOutputHandle = nullptr;
            }
        } else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] DXGI shared handles exported "
                        "(render=%p, output=%p) — ready for Vulkan import",
                        m_SharedRenderHandle, m_SharedOutputHandle);
            // Phase B.3: try to wire the Vulkan side now.  If it works
            // m_SharedPathReady is set and Phase B.4 (preprocess shader)
            // can take over from CPU staging.
            //
            // v1.3.38 — gate ALL of B.4a/B.4b/B.4c behind VIPLE_FRUC_NCNN_SHARED
            // env var.  v1.3.37 ran the new init code paths unconditionally
            // (only m_SharedPathReady flip was gated).  Default users on
            // v1.3.37 reported crashes during a SECOND NcnnFRUC init (codec
            // re-init triggered by AV1 format change).  Until the root cause
            // of those crashes is found, default behavior must match v1.3.34
            // exactly: only B.1+B.2+B.3 code touches Vulkan, CPU staging
            // path runs from submitFrame.  Set the env var to opt back into
            // experimental B.4 territory.
            if (importSharedTexturesIntoVulkan()) {
                if (compileSharedPathPipelines() && initSharedPathResources() && selftestSharedPath()) {
                    // §J.1 — additionally try fence sync.  v1.3.41-43
                    // confirmed NV driver rejects raw Vulkan ops on
                    // imported D3D11 VkImages (DEVICE_LOST) without
                    // explicit cross-API fence.  createFenceSync()
                    // creates ID3D11Fence + Vulkan timeline VkSemaphore.
                    // Failure here is non-fatal — m_SharedPathReady
                    // still becomes true (then submitFrameShared 3-fail
                    // counter trips on the first device lost and
                    // permanently disables the path).  Success means
                    // each frame can wait/signal across APIs.
                    bool fenceSyncReady = createFenceSync();
                    m_SharedPathReady = true;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] phase-B.4c: shared path ENABLED via VIPLE_FRUC_NCNN_SHARED=1 "
                                "(experimental; fence-sync=%s, probe staging cost drops to ~2ms)",
                                fenceSyncReady ? "READY (§J.1)" : "MISSING — expect device lost");
                } else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] phase-B.4c: shared path opt-in failed (compile/alloc/selftest);"
                                " falling back to CPU staging path");
                }
            }
        }
    }

    // STAGING textures must NOT have SHARED_NTHANDLE — D3D11 rejects
    // the combination.  Copy from renderDesc but clear MiscFlags.
    D3D11_TEXTURE2D_DESC stagingCurrDesc = renderDesc;
    stagingCurrDesc.Usage = D3D11_USAGE_STAGING;
    stagingCurrDesc.BindFlags = 0;
    stagingCurrDesc.MiscFlags = 0;
    stagingCurrDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(m_Device->CreateTexture2D(&stagingCurrDesc, nullptr, m_StagingCurrTex.GetAddressOf()))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] staging-curr-tex creation failed");
        destroy();
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingOutDesc = renderDesc;
    stagingOutDesc.Usage = D3D11_USAGE_STAGING;
    stagingOutDesc.BindFlags = 0;
    stagingOutDesc.MiscFlags = 0;
    stagingOutDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_Device->CreateTexture2D(&stagingOutDesc, nullptr, m_StagingOutTex.GetAddressOf()))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] staging-out-tex creation failed");
        destroy();
        return false;
    }

    // Pre-build the constant-fill timestep input (1×1×H×W = 0.5 for
    // midpoint interpolation between prev and curr frames).  RIFE
    // 4.25-lite reads it as in2.
    m_TimestepMat = ncnn::Mat(static_cast<int>(m_Width), static_cast<int>(m_Height), 1);
    m_TimestepMat.fill(0.5f);
    m_FrameCount = 0;
    m_SharedHasPrev = false;

    // Phase B.1 capability probe — log whether the Vulkan device that
    // ncnn picked supports the bits we need to bypass CPU staging in
    // a future phase B.2-5: external memory win32 import (so a D3D11
    // SHARED_NTHANDLE texture can be opened as a VkImage on the same
    // physical adapter).  We can't link vulkan-1.lib (would need the
    // Vulkan SDK installed), so dynamically load via vulkan-1.dll
    // (always present on Win10 1903+ since ncnn's already running).
    {
        HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
        if (!vk) vk = loadVulkanRuntime();
        if (vk) {
            auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
            auto pfnEnumDeviceExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
                ::GetProcAddress(vk, "vkEnumerateDeviceExtensionProperties"));

            const VkPhysicalDevice phys = gi.physical_device();
            const VkDevice         dev  = ncnn::get_gpu_device(m_GpuIndex)->vkdevice();

            bool extMemWin32 = false, extMem = false;
            bool memReq2 = false, dedicatedAlloc = false;
            if (pfnEnumDeviceExt) {
                uint32_t extCount = 0;
                pfnEnumDeviceExt(phys, nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                pfnEnumDeviceExt(phys, nullptr, &extCount, exts.data());
                auto hasExt = [&](const char* name) {
                    for (const auto& e : exts) {
                        if (strcmp(e.extensionName, name) == 0) return true;
                    }
                    return false;
                };
                extMemWin32    = hasExt("VK_KHR_external_memory_win32");
                extMem         = hasExt("VK_KHR_external_memory");
                memReq2        = hasExt("VK_KHR_get_memory_requirements2");
                dedicatedAlloc = hasExt("VK_KHR_dedicated_allocation");

                // §J.3.a — Vulkan video decode capability probe.  Long-term
                // path B: VK_KHR_video_decode_av1 / _h265 / _h264 turns the
                // entire decoder into Vulkan-native, eliminating the
                // D3D11→Vulkan bridge that §J.1 hit a wall on.  Just
                // informational here — actual decoder wiring is in §J.3.b+.
                bool vidQ        = hasExt("VK_KHR_video_queue");
                bool vidDecode   = hasExt("VK_KHR_video_decode_queue");
                bool vidH264     = hasExt("VK_KHR_video_decode_h264");
                bool vidH265     = hasExt("VK_KHR_video_decode_h265");
                bool vidAv1      = hasExt("VK_KHR_video_decode_av1");
                bool vidMaint1   = hasExt("VK_KHR_video_maintenance1");
                bool synch2      = hasExt("VK_KHR_synchronization2");
                bool fmtMod      = hasExt("VK_EXT_image_drm_format_modifier");
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] §J.3.a video decode probe: "
                            "video_queue=%d decode_queue=%d h264=%d h265=%d av1=%d "
                            "maint1=%d sync2=%d drm_fmt_mod=%d",
                            vidQ, vidDecode, vidH264, vidH265, vidAv1,
                            vidMaint1, synch2, fmtMod);
                if (vidQ && vidDecode && synch2 && (vidH264 || vidH265 || vidAv1)) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] §J.3.a feasible — Vulkan-native decoder pipeline can be wired "
                                "(codecs: %s%s%s)",
                                vidH264 ? "H264 " : "",
                                vidH265 ? "H265 " : "",
                                vidAv1  ? "AV1"   : "");

                    // §J.3.b.0 — queue family probe.  Plain
                    // vkGetPhysicalDeviceQueueFamilyProperties is 1.0 core,
                    // exported by vulkan-1.dll directly (no need for
                    // VkInstance).  VK_QUEUE_VIDEO_DECODE_BIT_KHR is a queue
                    // flag bit added by VK_KHR_video_queue, comes through
                    // 1.0 properties just fine.  Per-family codec_ops query
                    // would need Properties2 + VkInstance-level proc lookup
                    // — defer to §J.3.b.1 when we create our own VkInstance
                    // for the actual decoder.
                    auto pfnEnumQueueFams = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
                        ::GetProcAddress(vk, "vkGetPhysicalDeviceQueueFamilyProperties");
                    if (pfnEnumQueueFams) {
                        uint32_t qfCount = 0;
                        pfnEnumQueueFams(phys, &qfCount, nullptr);
                        std::vector<VkQueueFamilyProperties> qfProps(qfCount);
                        pfnEnumQueueFams(phys, &qfCount, qfProps.data());

                        int decodeFamilyIdx = -1;
                        for (uint32_t i = 0; i < qfCount; ++i) {
                            const auto& q = qfProps[i];
                            if (q.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) {
                                if (decodeFamilyIdx < 0) decodeFamilyIdx = (int)i;
                                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                            "[VIPLE-FRUC-NCNN] §J.3.b.0 queue family[%u]: "
                                            "count=%u flags=0x%x VIDEO_DECODE",
                                            i, q.queueCount, (unsigned)q.queueFlags);
                            }
                        }
                        if (decodeFamilyIdx >= 0) {
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                        "[VIPLE-FRUC-NCNN] §J.3.b.0 OK — decode queue family found at idx=%d "
                                        "(per-codec ops query needs §J.3.b.1 VkInstance)",
                                        decodeFamilyIdx);

                            // §J.3.b.1 — exercise VulkanVideoRenderer skeleton.
                            // Throwaway instance; validates av_hwdevice_ctx_create
                            // (VULKAN) works on this system.  Full hw_frames_ctx
                            // init requires going through avcodec_open2's
                            // get_format callback flow — defer that to §J.3.c
                            // when cascade integration provides the right context
                            // (a v1.3.56 standalone probe attempt at calling
                            // prepareDecoderContextInGetFormat directly hit a
                            // null-deref inside avcodec_get_hw_frames_parameters
                            // because the codec wasn't fully open yet).
                            DECODER_PARAMETERS dummyParams = {};
                            dummyParams.width  = (int)m_Width;
                            dummyParams.height = (int)m_Height;
                            dummyParams.frameRate = 60;
                            dummyParams.videoFormat = 0;
                            VulkanVideoRenderer probeRenderer;
                            if (probeRenderer.initialize(&dummyParams)) {
                                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                            "[VIPLE-FRUC-NCNN] §J.3.b.1 skeleton probe SUCCESS — "
                                            "AVHWDeviceContext (Vulkan) creation works");

                                // §J.3.c.0 — hwaccel registration probe.
                                // ffmpeg cascade iterates avcodec_get_hw_config(decoder, i).
                                // For Vulkan path to ever be tried, the decoder must
                                // advertise AV_HWDEVICE_TYPE_VULKAN in its hw_config list.
                                // User log v1.3.x earlier shows only D3D11VA/DXVA2 listed —
                                // suspect ffmpeg build doesn't register Vulkan hwaccel.
                                // This probe enumerates hw_configs for HEVC/AV1/H264
                                // and logs every device_type to confirm.
                                auto probeHwConfigsCommon = [&](const AVCodec* dec, const char* label) {
                                    if (!dec) {
                                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                                    "[VIPLE-FRUC-NCNN] §J.3.c.0 (%s) decoder NOT FOUND",
                                                    label);
                                        return;
                                    }
                                    bool foundVulkan = false;
                                    char buf[256] = {};
                                    int off = 0;
                                    for (int i = 0; ; ++i) {
                                        const AVCodecHWConfig* cfg = avcodec_get_hw_config(dec, i);
                                        if (!cfg) break;
                                        off += snprintf(buf + off, sizeof(buf) - off,
                                                        " [%d](type=%d pix=%d methods=0x%x)",
                                                        i, (int)cfg->device_type,
                                                        (int)cfg->pix_fmt, cfg->methods);
                                        if (cfg->device_type == AV_HWDEVICE_TYPE_VULKAN) {
                                            foundVulkan = true;
                                        }
                                    }
                                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                                "[VIPLE-FRUC-NCNN] §J.3.c.0 %s decoder=%s hw_configs:%s — Vulkan=%s",
                                                label, dec->name, buf[0] ? buf : " (none)",
                                                foundVulkan ? "YES" : "NO");
                                };
                                auto probeById = [&](AVCodecID id, const char* label) {
                                    probeHwConfigsCommon(avcodec_find_decoder(id), label);
                                };
                                auto probeByName = [&](const char* dname, const char* label) {
                                    probeHwConfigsCommon(avcodec_find_decoder_by_name(dname), label);
                                };
                                probeById  (AV_CODEC_ID_AV1,  "AV1 (default)");
                                probeById  (AV_CODEC_ID_HEVC, "HEVC (default)");
                                probeById  (AV_CODEC_ID_H264, "H264 (default)");

                                // §J.3.f probe — find out which AV1 decoders are actually
                                // registered.  ffmpeg ships native `av1` decoder (with
                                // hwaccels) AND `libdav1d` wrapper (no hwaccels).
                                // avcodec_find_decoder(AV_CODEC_ID_AV1) picks one based
                                // on internal priority.  If both exist, force native
                                // `av1` to get Vulkan hwaccel.  If only libdav1d, we
                                // need to rebuild ffmpeg.
                                probeByName("av1",      "AV1 (native by-name)");
                                probeByName("libdav1d", "AV1 (libdav1d by-name)");
                                probeByName("av1_cuvid","AV1 (cuvid by-name)");
                            } else {
                                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                            "[VIPLE-FRUC-NCNN] §J.3.b.1 skeleton probe FAILED — "
                                            "av_hwdevice_ctx_create(VULKAN) returns error on this system");
                            }
                        } else {
                            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                        "[VIPLE-FRUC-NCNN] §J.3.b.0 no queue family advertises VIDEO_DECODE_BIT — "
                                        "extensions exist but no decode queue?!");
                        }
                    } else {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-FRUC-NCNN] §J.3.b.0 vkGetPhysicalDeviceQueueFamilyProperties not loadable");
                    }
                } else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] §J.3.a BLOCKED — driver missing core video extensions; "
                                "VK_KHR_video_decode path not viable on this device");
                }
            }

            void* fpImport = nullptr;
            void* fpProps  = nullptr;
            if (pfnGetDeviceProcAddr && dev) {
                fpImport = (void*)pfnGetDeviceProcAddr(dev, "vkGetMemoryWin32HandleKHR");
                fpProps  = (void*)pfnGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR");
            }

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B capability probe: "
                        "ext_mem_win32=%d ext_mem=%d mem_req2=%d ded_alloc=%d "
                        "fp_get_handle=%d fp_get_handle_props=%d",
                        extMemWin32, extMem, memReq2, dedicatedAlloc,
                        fpImport != nullptr, fpProps != nullptr);

            if (extMemWin32 && fpImport && fpProps && extMem) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] phase-B feasible — D3D11→VkImage shared-texture path can be wired");
            } else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] phase-B BLOCKED — fall back to CPU staging permanently on this device");
            }
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B probe skipped: vulkan-1.dll not loadable");
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] initialized: %ux%u, model=%s "
                "(phase 1: probe-only, submitFrame is a no-op until shared-texture lands)",
                m_Width, m_Height, m_ModelDir.c_str());

    m_Initialized.store(true, std::memory_order_release);
    return true;
}

bool NcnnFRUC::loadModel()
{
    // §SLIM 2026-05-21 — flownet.bin is no longer in the release zip; the
    // helper resolves the data-dir bundle when present (dev tree / legacy
    // install) and otherwise materialises a cache-dir copy with the .bin
    // lazy-fetched via ModelFetcher.  Returns "" only on hard failure (no
    // data dir, no network) — in that case the cascade picks the next
    // backend (Generic / NvOFFRUC / DML).
    QString modelDir = ensureRifeModelDir(m_ModelDir);
    if (modelDir.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] RIFE model unavailable (data + cache + "
                    "lazy fetch all failed) for %s",
                    m_ModelDir.c_str());
        return false;
    }
    QString paramPath = QDir(modelDir).absoluteFilePath("flownet.param");
    QString binPath   = QDir(modelDir).absoluteFilePath("flownet.bin");

    if (paramPath.isEmpty() || binPath.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] RIFE model paths empty after ensure: %s",
                    m_ModelDir.c_str());
        return false;
    }

    // v1.3.39: per-step trace so future crash logs pinpoint location.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-NCNN] loadModel: step 1/6 new ncnn::Net");
    m_Net = std::make_unique<ncnn::Net>();
    m_Net->opt.use_vulkan_compute  = true;
    // §B-DUMP-NCNN-FIX 2026-05-07 — fp16 path was returning all-zero
    // output mat from RIFE on RTX 3060 Laptop (NV 596.144 driver) with
    // ncnn 20220729.  Diagnostic confirms matToStaging+CopyResource
    // pipeline works; RIFE itself outputs zeros.  Fall back to fp32 by
    // default (~2× slower but correct).  Override with VIPLE_FRUC_NCNN_FP16=1
    // if a future driver/ncnn fixes this and you want max speed.
    const bool wantFp16 =
        qEnvironmentVariableIntValue("VIPLE_FRUC_NCNN_FP16") != 0;
    m_Net->opt.use_fp16_packed     = wantFp16;
    m_Net->opt.use_fp16_storage    = wantFp16;
    m_Net->opt.use_fp16_arithmetic = wantFp16;
    m_Net->opt.use_int8_storage    = false;
    m_Net->opt.use_int8_arithmetic = false;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-NCNN] loadModel: step 2/6 set_vulkan_device(%d)", m_GpuIndex);
    m_Net->set_vulkan_device(m_GpuIndex);

    // Register the custom rife.Warp layer extracted from
    // rife-ncnn-vulkan source.  Stock ncnn doesn't ship this layer,
    // so without registration load_param() fails with rc=-1 the
    // moment the parser hits "rife.Warp" in the network.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-NCNN] loadModel: step 3/6 register_custom_layer(rife.Warp)");
    if (m_Net->register_custom_layer("rife.Warp",
                                     viple::createRifeWarp,
                                     viple::destroyRifeWarp,
                                     nullptr) != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] register_custom_layer(rife.Warp) failed");
        m_Net.reset();
        return false;
    }

    // Open files ourselves via _wfopen and pass FILE* into ncnn —
    // bypasses ncnn's internal path handling, which on this build of
    // ncnn 20260113 returns rc=-1 even for paths that exist + are
    // readable.  We need to convert paths to native Windows
    // backslash separators because Qt-style forward slashes confuse
    // some old fopen() variants on certain code pages.
    std::wstring paramWide = QDir::toNativeSeparators(paramPath).toStdWString();
    std::wstring binWide   = QDir::toNativeSeparators(binPath).toStdWString();

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-NCNN] loadModel: step 4/6 load_param");
    FILE* paramFp = _wfopen(paramWide.c_str(), L"rb");
    if (!paramFp) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] _wfopen(param) failed errno=%d path=%s",
                    errno, paramPath.toUtf8().constData());
        m_Net.reset();
        return false;
    }
    int paramRc = m_Net->load_param(paramFp);
    fclose(paramFp);
    if (paramRc != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] load_param rc=%d (parser rejected file)",
                    paramRc);
        m_Net.reset();
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-NCNN] loadModel: step 5/6 load_model");
    FILE* binFp = _wfopen(binWide.c_str(), L"rb");
    if (!binFp) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] _wfopen(bin) failed errno=%d path=%s",
                    errno, binPath.toUtf8().constData());
        m_Net.reset();
        return false;
    }
    int modelRc = m_Net->load_model(binFp);
    fclose(binFp);
    if (modelRc != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] load_model rc=%d", modelRc);
        m_Net.reset();
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-NCNN] loadModel: step 6/6 done");
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] loaded RIFE model from %s",
                m_ModelDir.c_str());
    return true;
}

double NcnnFRUC::probeInferenceCost(int warmup, int iterations)
{
    if (!m_Net) return -1.0;

    // Build dummy NCHW inputs.  RIFE 4.25-lite expects:
    //   in0: [1, 3, H, W] prev RGB (fp32, 0..1)
    //   in1: [1, 3, H, W] curr RGB (fp32, 0..1)
    //   in2: [1, 1, H, W] timestep plane (fp32, all 0.5 for midpoint)
    ncnn::Mat in0(static_cast<int>(m_Width), static_cast<int>(m_Height), 3);
    ncnn::Mat in1(static_cast<int>(m_Width), static_cast<int>(m_Height), 3);
    ncnn::Mat in2(static_cast<int>(m_Width), static_cast<int>(m_Height), 1);
    in0.fill(0.25f);
    in1.fill(0.50f);
    in2.fill(0.50f);

    // §B-DUMP-NCNN-CORRECTNESS 2026-05-07 — track whether RIFE actually
    // produced non-zero output during probe.  Without this, ncnn-vulkan
    // RIFE forward pass that returns all-zero (known issue on RTX 3060
    // Laptop + NV 596.144 + ncnn 20220729) still passes the timing probe
    // and gets selected by cascade → user sees black interp frames.
    // Caller checks `outputAllZero` and rejects backend if true.
    bool outputAllZero = true;
    auto runOne = [&]() -> bool {
        ncnn::Extractor ex = m_Net->create_extractor();
        ex.input("in0", in0);
        ex.input("in1", in1);
        ex.input("in2", in2);
        ncnn::Mat out;
        if (ex.extract("out0", out) != 0) return false;
        // Sample 4 representative pixels to confirm non-zero output.
        // For probe inputs (in0=0.25, in1=0.50), midpoint output should
        // be in 0.25..0.50 range — never exactly zero.
        if (!out.empty() && out.c >= 3 && out.elemsize == 4) {
            const int planeSize = out.w * out.h;
            const float* r = (const float*)out.channel(0);
            const float* g = (const float*)out.channel(1);
            const float* b = (const float*)out.channel(2);
            const int probes[4] = { 0, planeSize / 2, planeSize - 1, planeSize / 4 };
            for (int p = 0; p < 4; ++p) {
                if (r[probes[p]] > 0.001f || g[probes[p]] > 0.001f || b[probes[p]] > 0.001f) {
                    outputAllZero = false;
                    break;
                }
            }
        }
        return true;
    };

    // Warmup: ncnn lazily compiles SPIR-V on first dispatch, so the
    // first iteration is dominated by shader compile rather than
    // inference time.  Discard.
    for (int i = 0; i < warmup; ++i) {
        if (!runOne()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] probe warmup #%d failed", i);
            return -1.0;
        }
    }

    std::vector<double> samples;
    samples.reserve(iterations);
    for (int i = 0; i < iterations; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        if (!runOne()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] probe iteration #%d failed", i);
            return -1.0;
        }
        auto t1 = std::chrono::steady_clock::now();
        samples.push_back(
            std::chrono::duration<double, std::milli>(t1 - t0).count());
    }

    const double med = median(samples);
    const auto [mn, mx] = std::minmax_element(samples.begin(), samples.end());

    // Phase B perf-honesty correction: until B.4 lands the shared-
    // texture preprocess shader, every submitFrame eats ~30 ms of
    // CPU staging on top of pure inference (RGBA8↔fp32 conversion +
    // GPU↔CPU memcpy at 1080p).  Probe alone reports ~17 ms; if we
    // hand that to the cascade, it picks NCNN over Generic and the
    // real-world frame budget overflows → user-visible flicker.  Add
    // a staging estimate now so the cascade picks NCNN only when
    // there's headroom for both inference and staging.  Once
    // m_SharedPathReady flips true (B.5), the estimate drops to a
    // small fixed GPU-compute cost.
    const double stagingMs = m_SharedPathReady ? 2.0 : 30.0;
    const double effective = med + stagingMs;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] probe @ %ux%u: median=%.2fms (min=%.2f max=%.2f n=%d, warmup=%d) "
                "+ staging ~%.0f ms = effective %.2f ms %s",
                m_Width, m_Height, med, *mn, *mx, iterations, warmup,
                stagingMs, effective,
                m_SharedPathReady ? "[shared path]" : "[CPU staging]");

    // §B-DUMP-NCNN-CORRECTNESS — if all probe iterations returned zero
    // pixels at sample positions, RIFE Vulkan forward pass is broken on
    // this driver/GPU (see todo.md §B-DUMP NCNN known issue).  Return
    // sentinel -2.0 so caller can distinguish from perf-budget rejection.
    // Override with VIPLE_FRUC_NCNN_FORCE=1 if user wants the broken
    // backend anyway (e.g. for diagnostic dump comparison).
    //
    // §J.3.e.X Final.3b 2026-05-08 — VIPLE_RIFE_NATIVE_VK_PROD=1 also
    // bypasses this rejection: ncnn probe failing is irrelevant when
    // production submitFrame swaps to native RifeNativeExecutor (which
    // doesn't share ncnn's vulkan compute path that hits this bug).
    const bool nativeProdActive =
        qEnvironmentVariableIntValue("VIPLE_RIFE_NATIVE_VK_PROD") != 0;
    if (outputAllZero
        && qEnvironmentVariableIntValue("VIPLE_FRUC_NCNN_FORCE") == 0
        && !nativeProdActive) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-FRUC-NCNN] probe REJECTED — RIFE output all-zero at "
            "%dx%d on this GPU/driver/ncnn build (known issue, see "
            "docs/todo.md §B-DUMP NCNN).  Cascade will fall back to "
            "Generic compute.  Override with VIPLE_FRUC_NCNN_FORCE=1 if "
            "you want black interp frames anyway.",
            (int)m_Width, (int)m_Height);
        m_LastInferenceMs = med;
        return -2.0;  // sentinel for "init OK but output broken"
    }
    if (outputAllZero && nativeProdActive) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-FRUC-NCNN] probe all-zero detected but VIPLE_RIFE_NATIVE_VK_PROD=1 "
            "→ probe rejection bypassed; production submitFrame will use native "
            "RifeNativeExecutor (Final.3b)");
    }

    m_LastInferenceMs = med;
    return effective;
}

// ---- Phase B.3: D3D11 NT handle → Vulkan VkImage import ----

bool NcnnFRUC::importSharedTexturesIntoVulkan()
{
    if (!m_SharedRenderHandle || !m_SharedOutputHandle) return false;
    if (!m_Net) return false;

    HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vk) vk = loadVulkanRuntime();
    if (!vk) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.3: vulkan-1.dll missing");
        return false;
    }

    auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
    if (!pfnGDPA) return false;

    const VkDevice dev = ncnn::get_gpu_device(m_GpuIndex)->vkdevice();

    // Resolve every entry point we need.  Bail loudly if any miss —
    // the device must have been created with the right extensions
    // (we patched ncnn for that in v1.3.30).
    auto pfnCreateImage   = (PFN_vkCreateImage)    pfnGDPA(dev, "vkCreateImage");
    auto pfnDestroyImage  = (PFN_vkDestroyImage)   pfnGDPA(dev, "vkDestroyImage");
    auto pfnGetReqs       = (PFN_vkGetImageMemoryRequirements) pfnGDPA(dev, "vkGetImageMemoryRequirements");
    auto pfnAllocate      = (PFN_vkAllocateMemory) pfnGDPA(dev, "vkAllocateMemory");
    auto pfnFreeMemory    = (PFN_vkFreeMemory)     pfnGDPA(dev, "vkFreeMemory");
    auto pfnBindImage     = (PFN_vkBindImageMemory) pfnGDPA(dev, "vkBindImageMemory");
    auto pfnGetHandleProps = (PFN_vkGetMemoryWin32HandlePropertiesKHR)
        pfnGDPA(dev, "vkGetMemoryWin32HandlePropertiesKHR");
    if (!pfnCreateImage || !pfnDestroyImage || !pfnGetReqs ||
        !pfnAllocate || !pfnFreeMemory || !pfnBindImage || !pfnGetHandleProps) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.3: required Vulkan entry points missing");
        return false;
    }

    // §J.1.g — switch handle type from D3D11_TEXTURE_BIT to D3D12_RESOURCE_BIT.
    // The same DXGI shared NT handle works for both — Vulkan spec says
    // both types accept the kernel handle from CreateSharedHandle on
    // either D3D11 (NT-handle variant) or D3D12 resource.  v1.3.45
    // proved on RTX 3060 Laptop + NV 596.84 that D3D11_TEXTURE_BIT
    // imports get device lost on ANY raw Vulkan command, even with
    // proper fence sync (§J.1.a-e all worked but image ops still fail).
    // D3D12_RESOURCE_BIT is the spec-blessed cross-API path that NV
    // documents and tests against; if it works here, §J.1 is unblocked.
    auto importOne = [&](HANDLE shared, VkImage* outImage, VkDeviceMemory* outMem,
                         const char* label, bool wantStorageBit) -> bool {
        // Step 1: VkImage with external-memory create info.
        VkExternalMemoryImageCreateInfo extInfo = {};
        extInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;

        VkImageCreateInfo ici = {};
        ici.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.pNext         = &extInfo;
        ici.imageType     = VK_IMAGE_TYPE_2D;
        ici.format        = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent        = { m_Width, m_Height, 1 };
        ici.mipLevels     = 1;
        ici.arrayLayers   = 1;
        ici.samples       = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling        = VK_IMAGE_TILING_OPTIMAL;
        ici.usage         = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                          | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (wantStorageBit) {
            ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
        ici.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkResult r = pfnCreateImage(dev, &ici, nullptr, outImage);
        if (r != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.3 vkCreateImage(%s) failed rc=%d",
                        label, (int)r);
            return false;
        }

        // Step 2: query image memory requirements (size, alignment,
        // memoryTypeBits) so the imported memory has matching size.
        VkMemoryRequirements memReq = {};
        pfnGetReqs(dev, *outImage, &memReq);

        // Step 3: query memoryTypeBits constraints from the imported
        // handle so we can intersect with the image's requirements
        // and pick a memory type that is valid for both.
        VkMemoryWin32HandlePropertiesKHR hp = {};
        hp.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
        r = pfnGetHandleProps(dev,
                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
                              shared, &hp);
        if (r != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.3 GetHandleProps(%s) failed rc=%d",
                        label, (int)r);
            pfnDestroyImage(dev, *outImage, nullptr);
            *outImage = VK_NULL_HANDLE;
            return false;
        }

        const uint32_t memTypeBits = memReq.memoryTypeBits & hp.memoryTypeBits;
        if (memTypeBits == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.3 (%s) memoryTypeBits intersection empty: img=0x%x handle=0x%x",
                        label, memReq.memoryTypeBits, hp.memoryTypeBits);
            pfnDestroyImage(dev, *outImage, nullptr);
            *outImage = VK_NULL_HANDLE;
            return false;
        }
        // Pick the lowest set bit from the intersection — typical
        // host-coherent / device-local mem on the intersection map.
        uint32_t memTypeIndex = 0;
        for (uint32_t i = 0; i < 32; ++i) {
            if (memTypeBits & (1u << i)) { memTypeIndex = i; break; }
        }

        // Step 4: VkAllocateMemory with VkImportMemoryWin32HandleInfoKHR.
        // Per spec, memory must be DEDICATED to the image when the
        // handle came from D3D11.
        VkMemoryDedicatedAllocateInfo ded = {};
        ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded.image = *outImage;

        VkImportMemoryWin32HandleInfoKHR imp = {};
        imp.sType      = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
        imp.pNext      = &ded;
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        imp.handle     = shared;

        VkMemoryAllocateInfo mai = {};
        mai.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.pNext           = &imp;
        mai.allocationSize  = memReq.size;
        mai.memoryTypeIndex = memTypeIndex;

        r = pfnAllocate(dev, &mai, nullptr, outMem);
        if (r != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.3 vkAllocateMemory(%s) failed rc=%d "
                        "(memSize=%llu memType=%u)",
                        label, (int)r,
                        (unsigned long long)memReq.size, memTypeIndex);
            pfnDestroyImage(dev, *outImage, nullptr);
            *outImage = VK_NULL_HANDLE;
            return false;
        }

        // Step 5: bind image to the imported memory at offset 0.
        r = pfnBindImage(dev, *outImage, *outMem, 0);
        if (r != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.3 vkBindImageMemory(%s) failed rc=%d",
                        label, (int)r);
            pfnFreeMemory(dev, *outMem, nullptr);
            *outMem = VK_NULL_HANDLE;
            pfnDestroyImage(dev, *outImage, nullptr);
            *outImage = VK_NULL_HANDLE;
            return false;
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.3 imported %s: VkImage=%p VkMemory=%p (size=%llu memType=%u)",
                    label, (void*)*outImage, (void*)*outMem,
                    (unsigned long long)memReq.size, memTypeIndex);
        return true;
    };

    VkImage renderImg = VK_NULL_HANDLE, outputImg = VK_NULL_HANDLE;
    VkDeviceMemory renderMem = VK_NULL_HANDLE, outputMem = VK_NULL_HANDLE;

    if (!importOne(m_SharedRenderHandle, &renderImg, &renderMem, "render", false) ||
        !importOne(m_SharedOutputHandle, &outputImg, &outputMem, "output", true)) {
        // Cleanup partial state — destroy whatever did succeed.
        if (renderImg) pfnDestroyImage(dev, renderImg, nullptr);
        if (renderMem) pfnFreeMemory(dev, renderMem, nullptr);
        if (outputImg) pfnDestroyImage(dev, outputImg, nullptr);
        if (outputMem) pfnFreeMemory(dev, outputMem, nullptr);
        return false;
    }

    m_VkRenderImage = (void*)renderImg;
    m_VkOutputImage = (void*)outputImg;
    m_VkRenderMem   = (void*)renderMem;
    m_VkOutputMem   = (void*)outputMem;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] phase-B.3 SUCCESS — D3D11 textures opened as Vulkan VkImage. "
                "Phase B.4 (preprocess compute shader) is the next missing piece.");
    return true;
}

// ---- Phase B.4a: GLSL → SPIR-V → ncnn::Pipeline ----
//
// Two compute shaders translate between the two pixel layouts that
// straddle the D3D11 / RIFE boundary:
//
//   pre  : packed RGBA8 buffer  →  planar fp32 buffer (3 channels, 0..1)
//   post : planar fp32 buffer    →  packed RGBA8 buffer (clamped 0..255)
//
// ncnn::Pipeline auto-reflects bindings + push constants via
// SPIRV-Reflect, so the GLSL just declares storage buffers + a tiny
// push-constant block (w, h) and ncnn handles the layout setup.
// Workgroup is 8×8×1 — empirically the sweet spot for memcpy-bound
// shaders on most GPUs (256 invocations / wave amortises descriptor
// fetch overhead without flooding the LLC).
//
// The bindings + dispatcher set on record_pipeline don't have to be
// the same VkMat — we pass a "shape mat" (W×H×1) so ncnn divides by
// local_size to get the right groupCount.

namespace {

const char* kPreShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) readonly buffer PackedRGBA8 { uint data[]; } src;
layout(binding = 1) writeonly buffer PlanarFp32 { float data[]; } dst;
layout(push_constant) uniform Params { int w; int h; } p;

void main() {
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= p.w || y >= p.h) return;
    uint pix = src.data[y * p.w + x];
    float r = float((pix >>  0) & 0xFFu) * (1.0 / 255.0);
    float g = float((pix >>  8) & 0xFFu) * (1.0 / 255.0);
    float b = float((pix >> 16) & 0xFFu) * (1.0 / 255.0);
    int idx = y * p.w + x;
    int plane = p.w * p.h;
    dst.data[idx + 0 * plane] = r;
    dst.data[idx + 1 * plane] = g;
    dst.data[idx + 2 * plane] = b;
}
)GLSL";

const char* kPostShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) readonly buffer PlanarFp32 { float data[]; } src;
layout(binding = 1) writeonly buffer PackedRGBA8 { uint data[]; } dst;
layout(push_constant) uniform Params { int w; int h; } p;

void main() {
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= p.w || y >= p.h) return;
    int idx = y * p.w + x;
    int plane = p.w * p.h;
    float r = clamp(src.data[idx + 0 * plane], 0.0, 1.0);
    float g = clamp(src.data[idx + 1 * plane], 0.0, 1.0);
    float b = clamp(src.data[idx + 2 * plane], 0.0, 1.0);
    uint pix = uint(r * 255.0)
             | (uint(g * 255.0) <<  8)
             | (uint(b * 255.0) << 16)
             | (uint(255)       << 24);
    dst.data[idx] = pix;
}
)GLSL";

} // namespace

bool NcnnFRUC::compileSharedPathPipelines()
{
    if (!m_Net) return false;

    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
    if (!vkdev) return false;

    // v1.3.39: explicit raw Option — ncnn::compile_spirv_module
    // injects #define NCNN_fp16_packed / NCNN_fp16_storage / etc. into
    // the GLSL preprocessor based on opt flags, and rewrites
    // afp/sfp/buffer_ld* macros accordingly.  Our shaders use plain
    // float/uint with no afp pretense, so we want every ncnn knob OFF
    // to get a verbatim compile of the source we wrote.
    ncnn::Option opt;
    opt.use_vulkan_compute    = true;
    opt.use_fp16_packed       = false;
    opt.use_fp16_storage      = false;
    opt.use_fp16_arithmetic   = false;
    opt.use_int8_storage      = false;
    opt.use_int8_arithmetic   = false;
    opt.use_packing_layout    = false;
    opt.use_shader_pack8      = false;

    auto buildPipeline = [&](const char* glsl, const char* label,
                             ncnn::Pipeline*& outPipeline) -> bool {
        std::vector<uint32_t> spirv;
        int rc = ncnn::compile_spirv_module(glsl, opt, spirv);
        if (rc != 0 || spirv.empty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.4a compile_spirv_module(%s) failed rc=%d (size=%zu)",
                        label, rc, spirv.size());
            return false;
        }

        auto* pipe = new ncnn::Pipeline(vkdev);
        // GLSL declares local_size 8×8×1 already; tell ncnn the same so
        // its dispatcher math matches.  set_local_size_xyz overrides
        // shader's declared layout.
        pipe->set_local_size_xyz(8, 8, 1);

        // No specialization constants — the shader is parameterised
        // entirely via push constants (w, h).
        std::vector<ncnn::vk_specialization_type> specs;
        rc = pipe->create(spirv.data(), spirv.size() * sizeof(uint32_t), specs);
        if (rc != 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.4a Pipeline::create(%s) failed rc=%d",
                        label, rc);
            delete pipe;
            return false;
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4a compiled %s pipeline "
                    "(spv=%zu bytes, local=8x8x1)",
                    label, spirv.size() * sizeof(uint32_t));
        outPipeline = pipe;
        return true;
    };

    if (!buildPipeline(kPreShaderGlsl, "pre", m_PipelinePre)) return false;
    if (!buildPipeline(kPostShaderGlsl, "post", m_PipelinePost)) {
        delete m_PipelinePre;
        m_PipelinePre = nullptr;
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] phase-B.4a SUCCESS — both conversion pipelines "
                "compiled and ready (B.4b will wire dispatch into submitFrame)");
    return true;
}

// ---- Phase B.4b: command pool, staging VkMats, D3D11 sync query ----
//
// Persistent resources owned by us across the whole streaming session.
// VkCommandPool + 2× VkCommandBuffer are needed because we record the
// imported-image ↔ packed-buffer copies via raw Vulkan (ncnn doesn't
// expose its own VkCommandBuffer).  ncnn::VkMat instances for the
// staging buffers are allocated through the device's blob allocator
// so they integrate with the rest of ncnn's pipeline machinery.

bool NcnnFRUC::initSharedPathResources()
{
    if (!m_Net) return false;

    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
    if (!vkdev) return false;

    // ---- D3D11 sync query ----
    // D3D11_QUERY_EVENT End()/GetData() pair gives us a CPU-side
    // fence: GetData returns S_OK only after every D3D11 command
    // submitted before End() has reached the GPU.  We poll-spin in
    // submitFrameShared until that point so Vulkan never reads the
    // imported texture mid-D3D11-write.  Adds ~0.2-1 ms CPU per
    // frame; future B.5 optimisation: switch to ID3D11Fence +
    // VkSemaphore via VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT.
    D3D11_QUERY_DESC qDesc = {};
    qDesc.Query = D3D11_QUERY_EVENT;
    Microsoft::WRL::ComPtr<ID3D11Query> query;
    if (FAILED(m_Device->CreateQuery(&qDesc, query.GetAddressOf()))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: D3D11 CreateQuery(EVENT) failed");
        return false;
    }
    m_D3D11SyncQuery = query.Detach();

    // ---- Vulkan resources ----
    HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vk) vk = loadVulkanRuntime();
    if (!vk) return false;

    auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
    if (!pfnGDPA) return false;

    const VkDevice dev = vkdev->vkdevice();
    auto pfnGetQueue       = (PFN_vkGetDeviceQueue)        pfnGDPA(dev, "vkGetDeviceQueue");
    auto pfnCreatePool     = (PFN_vkCreateCommandPool)     pfnGDPA(dev, "vkCreateCommandPool");
    auto pfnAllocCmdBufs   = (PFN_vkAllocateCommandBuffers)pfnGDPA(dev, "vkAllocateCommandBuffers");
    if (!pfnGetQueue || !pfnCreatePool || !pfnAllocCmdBufs) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: required Vulkan entry points missing");
        return false;
    }

    // ncnn's compute queue family — same one its layers run on.  The
    // imported VkImages are owned by the same VulkanDevice so any
    // queue from this family can access them without ownership transfer.
    //
    // v1.3.41: switch from raw vkGetDeviceQueue to ncnn::VulkanDevice::
    // acquire_queue.  ncnn pre-acquires N queues (queueC=8 on RTX 3060
    // Laptop) at create_gpu_instance time and hands them out via a
    // mutex-protected pool — direct vkGetDeviceQueue returns a VkQueue
    // that ncnn's VkCompute is also using concurrently, and Vulkan
    // requires external sync on the queue parameter of vkQueueSubmit.
    // The "layout transition vkQueueSubmit failed" 785× spam in v1.3.40
    // testing was almost certainly this race.  acquire_queue gives us
    // a queue that's reserved for our use; reclaim_queue in destroy()
    // returns it to the pool.
    m_VkComputeQueueFamily = vkdev->info.compute_queue_family_index();
    VkQueue queue = vkdev->acquire_queue(m_VkComputeQueueFamily);
    if (!queue) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: acquire_queue(family=%u) returned NULL",
                    m_VkComputeQueueFamily);
        return false;
    }
    m_VkComputeQueue = (void*)queue;

    // Command pool with TRANSIENT bit (we re-record every frame, so
    // RESET_COMMAND_BUFFER_BIT is needed too).
    VkCommandPoolCreateInfo cpci = {};
    cpci.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT
                          | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = m_VkComputeQueueFamily;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (pfnCreatePool(dev, &cpci, nullptr, &pool) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: vkCreateCommandPool failed");
        return false;
    }
    m_VkCmdPool = (void*)pool;

    // Two primary command buffers, one for each direction.  Keeping
    // them separate simplifies recording — we don't need to track
    // intermediate fence states.
    VkCommandBufferAllocateInfo cbai = {};
    cbai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool        = pool;
    cbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;

    VkCommandBuffer cbIn = VK_NULL_HANDLE, cbOut = VK_NULL_HANDLE;
    if (pfnAllocCmdBufs(dev, &cbai, &cbIn) != VK_SUCCESS ||
        pfnAllocCmdBufs(dev, &cbai, &cbOut) != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: vkAllocateCommandBuffers failed");
        return false;
    }
    m_VkCmdBufImgIn  = (void*)cbIn;
    m_VkCmdBufImgOut = (void*)cbOut;

    // ---- ncnn-allocated staging VkMats ----
    // Packed RGBA8 buffers: shape (W*H, 1) elemsize=4 = W*H*4 bytes.
    // Planar fp32 prev/timestep: shape (W, H, 3) and (W, H, 1) elemsize=4.
    // v1.3.39: stash allocator in m_BlobAllocator for reclaim in destroy().
    m_BlobAllocator = vkdev->acquire_blob_allocator();
    const int W = static_cast<int>(m_Width);
    const int H = static_cast<int>(m_Height);

    m_PackedInVkMat.create(W * H, (size_t)4, m_BlobAllocator);
    m_PackedOutVkMat.create(W * H, (size_t)4, m_BlobAllocator);
    m_PrevVkMat.create(W, H, 3, (size_t)4, m_BlobAllocator);
    m_TimestepVkMat.create(W, H, 1, (size_t)4, m_BlobAllocator);
    if (m_PackedInVkMat.empty() || m_PackedOutVkMat.empty() ||
        m_PrevVkMat.empty() || m_TimestepVkMat.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: VkMat allocation failed via blob allocator");
        return false;
    }

    // Upload constant 0.5 timestep into m_TimestepVkMat.  This is the
    // RIFE midpoint indicator; it never changes after init.  We use a
    // VkTransfer (one-shot CPU→GPU upload) since it's a single tensor.
    //
    // v1.3.39: explicit raw Option — default ncnn::Option carries
    // use_fp16_packed/storage/arithmetic + use_packing_layout = true,
    // which makes record_upload reformat the bytes (fp32→fp16 +
    // elempack alignment).  RIFE's in2 input expects raw fp32 (3, H, W)
    // so we want a verbatim byte copy.
    {
        ncnn::Mat cpu_timestep(W, H, 1);
        cpu_timestep.fill(0.5f);
        ncnn::Option opt;
        opt.use_vulkan_compute    = true;
        opt.use_fp16_packed       = false;
        opt.use_fp16_storage      = false;
        opt.use_fp16_arithmetic   = false;
        opt.use_int8_storage      = false;
        opt.use_int8_arithmetic   = false;
        opt.use_packing_layout    = false;
        opt.use_shader_pack8      = false;
        opt.blob_vkallocator      = m_BlobAllocator;
        opt.staging_vkallocator   = vkdev->acquire_staging_allocator();
        ncnn::VkTransfer xfer(vkdev);
        xfer.record_upload(cpu_timestep, m_TimestepVkMat, opt);
        xfer.submit_and_wait();
        vkdev->reclaim_staging_allocator(opt.staging_vkallocator);
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] phase-B.4b SUCCESS — command pool, command buffers, "
                "packed VkMats (%dx%d), and timestep tensor allocated. "
                "submitFrameShared is wired but gated behind m_SharedPathReady (still false)",
                W, H);
    return true;
}

// ---- §J.1 — D3D11.4 fence ↔ Vulkan timeline VkSemaphore bridge ----
//
// NV 596.84 driver rejects raw Vulkan ops on D3D11_TEXTURE_BIT-imported
// VkImages with VK_ERROR_DEVICE_LOST unless cross-API fence sync is in
// place (v1.3.41-43 testing).  This helper creates an ID3D11Fence and
// imports it on the Vulkan side as a timeline VkSemaphore.  Each frame:
//
//   D3D11 writes m_RenderTex
//   ctx->Signal(m_D3D11Fence, N)            ← marks "D3D11 done with N"
//   vkQueueSubmit waits on semaphore=N      ← Vulkan waits for D3D11
//   Vulkan ops on imported VkImage          ← driver allows now
//   submit signals semaphore=N+1            ← Vulkan done
//   ctx->Wait(m_D3D11Fence, N+1)            ← D3D11 waits for Vulkan
//   D3D11 reads m_OutputTex
//   m_FenceValue += 2

bool NcnnFRUC::createFenceSync()
{
    if (!m_Device || !m_Net) return false;

    // ---- D3D11 side: ID3D11Fence + DXGI shared NT handle ----
    // ID3D11Fence requires ID3D11Device5 (D3D11.4 / Win10 1703+).
    Microsoft::WRL::ComPtr<ID3D11Device5> dev5;
    if (FAILED(m_Device.As(&dev5))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.1: ID3D11Device5 not available (need Win10 1703+)");
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Fence> fence;
    HRESULT hr = dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.1: CreateFence failed 0x%08lx", hr);
        return false;
    }

    HANDLE sharedHandle = nullptr;
    hr = fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    if (FAILED(hr) || !sharedHandle) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.1: fence CreateSharedHandle failed 0x%08lx", hr);
        return false;
    }

    // ---- Vulkan side: open shared handle as timeline VkSemaphore ----
    HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vk) vk = loadVulkanRuntime();
    if (!vk) {
        ::CloseHandle(sharedHandle);
        return false;
    }
    auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
    if (!pfnGDPA) {
        ::CloseHandle(sharedHandle);
        return false;
    }

    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
    if (!vkdev) {
        ::CloseHandle(sharedHandle);
        return false;
    }
    const VkDevice dev = vkdev->vkdevice();

    auto pfnCreateSem    = (PFN_vkCreateSemaphore)            pfnGDPA(dev, "vkCreateSemaphore");
    auto pfnImportSem    = (PFN_vkImportSemaphoreWin32HandleKHR) pfnGDPA(dev, "vkImportSemaphoreWin32HandleKHR");
    if (!pfnCreateSem || !pfnImportSem) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.1: required semaphore entry points missing "
                    "(vkCreateSemaphore=%p, vkImportSemaphoreWin32HandleKHR=%p) — "
                    "ncnn build doesn't have VK_KHR_external_semaphore_win32 patched in",
                    (void*)pfnCreateSem, (void*)pfnImportSem);
        ::CloseHandle(sharedHandle);
        return false;
    }

    // Step 1: vkCreateSemaphore with timeline + external handle types.
    VkSemaphoreTypeCreateInfo semType = {};
    semType.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    semType.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    semType.initialValue  = 0;

    VkExternalSemaphoreHandleTypeFlagBits handleType =
        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    VkExportSemaphoreCreateInfo expInfo = {};
    expInfo.sType       = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
    expInfo.pNext       = &semType;
    expInfo.handleTypes = handleType;

    VkSemaphoreCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    sci.pNext = &expInfo;

    VkSemaphore sem = VK_NULL_HANDLE;
    VkResult vr = pfnCreateSem(dev, &sci, nullptr, &sem);
    if (vr != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.1: vkCreateSemaphore (timeline+external) rc=%d "
                    "(timelineSemaphore feature not enabled in ncnn VulkanDevice?)",
                    (int)vr);
        ::CloseHandle(sharedHandle);
        return false;
    }

    // Step 2: vkImportSemaphoreWin32HandleKHR with the shared handle.
    VkImportSemaphoreWin32HandleInfoKHR imp = {};
    imp.sType      = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
    imp.semaphore  = sem;
    imp.flags      = 0;  // not temporary — permanently bind shared handle
    imp.handleType = handleType;
    imp.handle     = sharedHandle;
    imp.name       = nullptr;

    vr = pfnImportSem(dev, &imp);
    if (vr != VK_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] §J.1: vkImportSemaphoreWin32HandleKHR rc=%d "
                    "(D3D12_FENCE handle type not accepted on this driver/D3D11 fence?)",
                    (int)vr);
        auto pfnDestroySem = (PFN_vkDestroySemaphore)pfnGDPA(dev, "vkDestroySemaphore");
        if (pfnDestroySem) pfnDestroySem(dev, sem, nullptr);
        ::CloseHandle(sharedHandle);
        return false;
    }

    // Per spec for non-temporary import of NT handle: "If handleType is
    // VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT, the application
    // must close the handle returned by ID3D11Fence::CreateSharedHandle
    // when it is no longer needed."  Vulkan keeps its own ref, so it's
    // safe to CloseHandle now (we still keep m_FenceSharedHandle for
    // destroy-time symmetry).
    m_D3D11Fence        = fence.Detach();
    m_FenceSharedHandle = sharedHandle;
    m_VkFenceSemaphore  = (void*)sem;
    m_FenceValue        = 0;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] §J.1 SUCCESS — D3D11.4 fence + Vulkan timeline semaphore "
                "bridged (D3D11Fence=%p, VkSem=%p, sharedHandle=%p)",
                m_D3D11Fence, m_VkFenceSemaphore, m_FenceSharedHandle);
    return true;
}

void NcnnFRUC::destroyFenceSync()
{
    // §REVIEW-1215 R061：semaphore 的清除不能依賴 m_Net 非空；只要 VulkanDevice 還在就該釋放。
    if (m_VkFenceSemaphore) {
        HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
        if (vk) {
            auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
            ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
            if (pfnGDPA && vkdev) {
                const VkDevice dev = vkdev->vkdevice();
                auto pfnDestroySem = (PFN_vkDestroySemaphore)pfnGDPA(dev, "vkDestroySemaphore");
                if (pfnDestroySem) pfnDestroySem(dev, (VkSemaphore)m_VkFenceSemaphore, nullptr);
            }
        }
        m_VkFenceSemaphore = nullptr;
    }
    if (m_FenceSharedHandle) {
        ::CloseHandle(m_FenceSharedHandle);
        m_FenceSharedHandle = nullptr;
    }
    if (m_D3D11Fence) {
        ((ID3D11Fence*)m_D3D11Fence)->Release();
        m_D3D11Fence = nullptr;
    }
    m_FenceValue = 0;
}

// v1.3.43 diagnostic: skip the explicit UNDEFINED→GENERAL barrier on
// imported D3D11 VkImages.  Vulkan spec for
// VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT says "The
// implementation may treat such an image as if it has
// VK_IMAGE_LAYOUT_GENERAL initially and not require any layout
// transitions."  v1.3.41/.42 confirmed on RTX 3060 Laptop + driver
// 596.84 that ANY pipeline barrier with src=EXTERNAL or src=IGNORED
// returns VK_ERROR_DEVICE_LOST (-4).  This impl treats the imports
// as already-GENERAL and lets submitFrameShared dispatch
// vkCmdCopyImageToBuffer / vkCmdCopyBufferToImage directly.  If those
// also DEVICE_LOST, the issue is at the image-access level (not the
// barrier) and we'll need a different bridge approach (e.g. ncnn
// VkImageMat wrapper, or just keep CPU staging).
bool NcnnFRUC::transitionSharedImagesToGeneral()
{
    m_VkImagesInGeneralLayout = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] phase-B.4b: skipping explicit GENERAL barrier "
                "(D3D11_TEXTURE_BIT imports treated as already-GENERAL per Vulkan spec)");
    return true;
}

// Original barrier-based transition kept under ifdef for future reference.
// v1.3.42 attempted EXTERNAL→our_family ownership transfer; still hit
// DEVICE_LOST on NVIDIA 596.84.  See git history (v1.3.40-42) for the
// version that actually submitted the barrier.
#if 0
bool NcnnFRUC::transitionSharedImagesToGeneralWithBarrier_DEPRECATED()
{
    HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vk) return false;
    auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
    if (!pfnGDPA) return false;

    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
    const VkDevice dev = vkdev->vkdevice();
    auto pfnBegin   = (PFN_vkBeginCommandBuffer) pfnGDPA(dev, "vkBeginCommandBuffer");
    auto pfnEnd     = (PFN_vkEndCommandBuffer)   pfnGDPA(dev, "vkEndCommandBuffer");
    auto pfnBarrier = (PFN_vkCmdPipelineBarrier) pfnGDPA(dev, "vkCmdPipelineBarrier");
    auto pfnSubmit  = (PFN_vkQueueSubmit)        pfnGDPA(dev, "vkQueueSubmit");
    auto pfnWait    = (PFN_vkQueueWaitIdle)      pfnGDPA(dev, "vkQueueWaitIdle");
    auto pfnReset   = (PFN_vkResetCommandBuffer) pfnGDPA(dev, "vkResetCommandBuffer");
    if (!pfnBegin || !pfnEnd || !pfnBarrier || !pfnSubmit || !pfnWait || !pfnReset)
        return false;

    auto cb = (VkCommandBuffer)m_VkCmdBufImgIn;
    pfnReset(cb, 0);

    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfnBegin(cb, &bi);

    // v1.3.42: D3D11-imported VkImages start out owned by the EXTERNAL
    // queue family.  v1.3.41 used IGNORED for srcQueueFamilyIndex,
    // which made the GPU return VK_ERROR_DEVICE_LOST (-4) on the very
    // first vkQueueSubmit because we were trying to transition layout
    // on an image we don't own.  The fix is a queue-family-ownership
    // ACQUIRE barrier: src=EXTERNAL, dst=our_family.  After this the
    // image is owned by our compute family for the rest of this
    // NcnnFRUC instance's lifetime; we don't release back to EXTERNAL
    // because (a) D3D11 driver doesn't track Vulkan ownership and
    // (b) D3D11/Vulkan write-write coordination is handled by our
    // ID3D11Query event poll in submitFrameShared, not by Vulkan
    // ownership semantics.
    const uint32_t myFamily = m_VkComputeQueueFamily;
    auto makeBarrier = [myFamily](VkImage img) {
        VkImageMemoryBarrier b = {};
        b.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout        = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout        = VK_IMAGE_LAYOUT_GENERAL;
        b.srcAccessMask    = 0;
        b.dstAccessMask    = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        b.dstQueueFamilyIndex = myFamily;
        b.image            = img;
        b.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.baseMipLevel   = 0;
        b.subresourceRange.levelCount     = 1;
        b.subresourceRange.baseArrayLayer = 0;
        b.subresourceRange.layerCount     = 1;
        return b;
    };

    VkImageMemoryBarrier barriers[2] = {
        makeBarrier((VkImage)m_VkRenderImage),
        makeBarrier((VkImage)m_VkOutputImage),
    };
    pfnBarrier(cb,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, barriers);
    pfnEnd(cb);

    VkSubmitInfo si = {};
    si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers    = &cb;
    VkResult subRc = pfnSubmit((VkQueue)m_VkComputeQueue, 1, &si, VK_NULL_HANDLE);
    if (subRc != VK_SUCCESS) {
        // v1.3.41: log VkResult so we know what went wrong (was just
        // "failed" before — uninformative for diagnosis).
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: layout transition vkQueueSubmit rc=%d "
                    "(queue=%p, family=%u)",
                    (int)subRc, m_VkComputeQueue, m_VkComputeQueueFamily);
        return false;
    }
    pfnWait((VkQueue)m_VkComputeQueue);

    m_VkImagesInGeneralLayout = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-NCNN] phase-B.4b: imported VkImages transitioned to GENERAL layout");
    return true;
}
#endif // 0  end of deprecated barrier transition

int NcnnFRUC::submitFrameShared(ID3D11DeviceContext* ctx)
{
    if (!m_SharedPathReady || !m_PipelinePre || !m_PipelinePost) return SharedSubmitFailed;
    if (!m_VkCmdPool || !m_VkComputeQueue) return SharedSubmitFailed;
    if (!m_VkRenderImage || !m_VkOutputImage) return SharedSubmitFailed;

    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
    if (!vkdev) return SharedSubmitFailed;

    auto bumpFailureAndMaybeDisable = [&](const char* where) {
        if (++m_SharedPathFailCount >= 3) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B shared path failed %d× at %s — "
                        "disabling permanently for this session, falling back to CPU staging",
                        m_SharedPathFailCount, where);
            m_SharedPathReady = false;
        }
    };

    // Lazy first-use: transition imported images to GENERAL layout.
    if (!m_VkImagesInGeneralLayout) {
        if (!transitionSharedImagesToGeneral()) {
            bumpFailureAndMaybeDisable("transitionSharedImagesToGeneral");
            return SharedSubmitFailed;
        }
    }

    HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vk) return SharedSubmitFailed;
    auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
    if (!pfnGDPA) return SharedSubmitFailed;

    const VkDevice dev = vkdev->vkdevice();
    auto pfnBegin    = (PFN_vkBeginCommandBuffer) pfnGDPA(dev, "vkBeginCommandBuffer");
    auto pfnEnd      = (PFN_vkEndCommandBuffer)   pfnGDPA(dev, "vkEndCommandBuffer");
    auto pfnBarrier  = (PFN_vkCmdPipelineBarrier) pfnGDPA(dev, "vkCmdPipelineBarrier");
    auto pfnImg2Buf  = (PFN_vkCmdCopyImageToBuffer) pfnGDPA(dev, "vkCmdCopyImageToBuffer");
    auto pfnBuf2Img  = (PFN_vkCmdCopyBufferToImage) pfnGDPA(dev, "vkCmdCopyBufferToImage");
    auto pfnSubmit   = (PFN_vkQueueSubmit)        pfnGDPA(dev, "vkQueueSubmit");
    auto pfnWait     = (PFN_vkQueueWaitIdle)      pfnGDPA(dev, "vkQueueWaitIdle");
    auto pfnReset    = (PFN_vkResetCommandBuffer) pfnGDPA(dev, "vkResetCommandBuffer");
    // §REVIEW-1215 R061：缺任何 entry point 就停用共享路徑，不能直接空指標呼叫。
    if (!pfnBegin || !pfnEnd || !pfnBarrier || !pfnImg2Buf ||
        !pfnBuf2Img || !pfnSubmit || !pfnWait || !pfnReset) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] submitFrameShared: required Vulkan entry points missing "
                    "(begin=%p end=%p barrier=%p img2buf=%p buf2img=%p submit=%p wait=%p reset=%p)",
                    (void*)pfnBegin, (void*)pfnEnd, (void*)pfnBarrier, (void*)pfnImg2Buf,
                    (void*)pfnBuf2Img, (void*)pfnSubmit, (void*)pfnWait, (void*)pfnReset);
        bumpFailureAndMaybeDisable("missing vulkan entry points");
        return SharedSubmitFailed;
    }

    // Step 1: Unbind RTV (D3D11 silently drops SRV bind otherwise; same dance as GenericFRUC).
    ID3D11RenderTargetView* nullRTV = nullptr;
    ctx->OMSetRenderTargets(1, &nullRTV, nullptr);

    // §J.1 — fence-sync handshake replaces the v1.3.43 ID3D11Query
    // event poll + vkQueueWaitIdle pattern.  Per frame:
    //
    //   D3D11 finishes RTV writes (caller already returned)
    //   ctx->Signal(fence, N)         ← D3D11 done with this frame's writes
    //   vkSubmit waits on sem=N       ← Vulkan waits for D3D11
    //   image→buf copy + compute      ← imported VkImage access OK now
    //   vkSubmit signals sem=N+1      ← Vulkan done with reads / writes
    //   buf→img copy                  ← second submission, same fence pair? No —
    //                                   we use sem=N+1 for both: one wait at start
    //                                   of img→buf, one signal at end of buf→img.
    //                                   The fence pair brackets the entire
    //                                   Vulkan section, not each individual submit.
    //   ctx->Wait(fence, N+1)         ← D3D11 waits before reading m_OutputTex
    //   m_FenceValue += 2 for next frame
    //
    // If fence sync isn't ready (createFenceSync failed), fall back to
    // the legacy ID3D11Query event-poll path and accept that NV driver
    // will return DEVICE_LOST on the first vkCmdCopyImageToBuffer.
    const bool fenceReady = (m_D3D11Fence != nullptr) && (m_VkFenceSemaphore != nullptr);
    const uint64_t waitValue   = m_FenceValue + 1;
    const uint64_t signalValue = m_FenceValue + 2;

    if (fenceReady) {
        // D3D11 → fence: signal that all RTV writes through this point
        // are complete on the GPU.  Need ID3D11DeviceContext4 for Signal.
        Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4;
        if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4)))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] §J.1: ID3D11DeviceContext4 not available");
            bumpFailureAndMaybeDisable("ctx4 QueryInterface");
            return SharedSubmitFailed;
        }
        HRESULT hr = ctx4->Signal((ID3D11Fence*)m_D3D11Fence, waitValue);
        if (FAILED(hr)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] §J.1: ctx4->Signal(%llu) failed 0x%08lx",
                        (unsigned long long)waitValue, hr);
            bumpFailureAndMaybeDisable("d3d11 fence signal");
            return SharedSubmitFailed;
        }
        // Flush so the Signal is actually submitted to the GPU queue
        // (without Flush, deferred command lists could leave Vulkan
        // waiting forever).
        ctx->Flush();
        // §REVIEW-1215 R061：D3D11 Signal 成功就把本幀的 fence 值配對推進兩個，之後任何提早 return
        // （首幀只存參考、extract／submit 失敗）都不會讓下一幀重用已被 D3D11 達到的 waitValue。
        m_FenceValue += 2;
    } else {
        // Legacy path: spin-poll ID3D11Query.
        auto* sync = (ID3D11Query*)m_D3D11SyncQuery;
        ctx->End(sync);
        BOOL d3d11Done = FALSE;
        while (true) {
            HRESULT hr = ctx->GetData(sync, &d3d11Done, sizeof(d3d11Done), 0);
            if (hr == S_OK && d3d11Done) break;
            if (FAILED(hr)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] phase-B.4b: D3D11 sync GetData failed 0x%08lx", hr);
                return SharedSubmitFailed;
            }
        }
    }

    // Step 3: Vulkan submission — vkCmdCopyImageToBuffer (imported render → packed-in buf)
    // §J.1: wait on D3D11 fence semaphore before image access.
    {
        auto cb = (VkCommandBuffer)m_VkCmdBufImgIn;
        pfnReset(cb, 0);
        VkCommandBufferBeginInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        pfnBegin(cb, &bi);

        VkBufferImageCopy region = {};
        region.bufferOffset      = m_PackedInVkMat.buffer_offset();
        region.bufferRowLength   = 0;  // tightly packed
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel       = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount     = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { m_Width, m_Height, 1 };
        pfnImg2Buf(cb, (VkImage)m_VkRenderImage, VK_IMAGE_LAYOUT_GENERAL,
                   m_PackedInVkMat.buffer(), 1, &region);

        // Buffer barrier so the compute shader read sees the copy.
        VkBufferMemoryBarrier bb = {};
        bb.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        bb.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT;
        bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer              = m_PackedInVkMat.buffer();
        bb.offset              = m_PackedInVkMat.buffer_offset();
        bb.size                = VK_WHOLE_SIZE;
        pfnBarrier(cb,
                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   0, 0, nullptr, 1, &bb, 0, nullptr);
        pfnEnd(cb);

        VkSubmitInfo si = {};
        si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers    = &cb;

        // §J.1: chain VkTimelineSemaphoreSubmitInfo via pNext to wait
        // for D3D11 fence value.  Wait stage = TOP_OF_PIPE — for
        // cross-API semaphores, narrower stages (like TRANSFER) might
        // be rejected by some drivers; TOP_OF_PIPE is the most permissive
        // and matches "wait before any work begins".
        VkTimelineSemaphoreSubmitInfo tsInfo = {};
        VkSemaphore                   waitSem  = VK_NULL_HANDLE;
        VkPipelineStageFlags          waitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        if (fenceReady) {
            waitSem = (VkSemaphore)m_VkFenceSemaphore;
            tsInfo.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tsInfo.waitSemaphoreValueCount   = 1;
            tsInfo.pWaitSemaphoreValues      = &waitValue;
            tsInfo.signalSemaphoreValueCount = 0;  // signal happens at the end of buf→img submit
            tsInfo.pSignalSemaphoreValues    = nullptr;
            si.pNext                = &tsInfo;
            si.waitSemaphoreCount   = 1;
            si.pWaitSemaphores      = &waitSem;
            si.pWaitDstStageMask    = &waitStage;
        }

        VkResult rc = pfnSubmit((VkQueue)m_VkComputeQueue, 1, &si, VK_NULL_HANDLE);
        if (rc != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B img→buf vkQueueSubmit rc=%d (fenceReady=%d)",
                        (int)rc, fenceReady ? 1 : 0);
            bumpFailureAndMaybeDisable("img2buf submit");
            return SharedSubmitFailed;
        }
        // §REVIEW-1215 R061：ncnn::VkCompute 從自己的 queue pool 提交，沒有 semaphore 和這條 queue 綁在一起，
        // 若 img→buf 非同步完成，pre-shader 可能在 copy 完成前就讀 m_PackedInVkMat；實驗路徑保持同步等待。
        pfnWait((VkQueue)m_VkComputeQueue);
    }

    // Step 4: ncnn::VkCompute — pre-shader, then RIFE forward, then post-shader.
    auto t0 = std::chrono::steady_clock::now();
    ncnn::VkCompute cmd(vkdev);

    const int W = static_cast<int>(m_Width);
    const int H = static_cast<int>(m_Height);
    // §REVIEW-1215 R061：改用既有 m_BlobAllocator，不再每幀 acquire 一個沒有歸還的 blob allocator。
    ncnn::VkMat curr_vk(W, H, 3, (size_t)4, m_BlobAllocator);

    // Pre-shader push constants: w, h.
    std::vector<ncnn::vk_constant_type> preConsts(2);
    preConsts[0].i = W;
    preConsts[1].i = H;
    // §REVIEW-1215 SV-R061：不修——dispatcher 是 (W,H,3) 的 curr_vk，z 方向多跑 3 份（shader 不看 z，三份寫的內容相同，
    // 結果正確、只是 GPU 工作量 3 倍）。手邊沒有形狀確定是 W×H×1 的 VkMat：m_TimestepVkMat 經 VkTransfer::record_upload
    // （flatten 預設 true）上傳後會變成一維，拿來當 dispatcher 反而只跑得到最上面 8 列；要另建一個只當形狀用的 mat，
    // 得實跑 VIPLE_FRUC_NCNN_SHARED=1 確認，這條實驗路徑目前沒有人在用
    cmd.record_pipeline(m_PipelinePre,
                        std::vector<ncnn::VkMat>{ m_PackedInVkMat, curr_vk },
                        preConsts, curr_vk);

    // First frame: stash and skip — no prev yet.
    // §REVIEW-1215 R061：共享路徑自己記首幀狀態；只存參考幀時回傳 ReferenceOnly，讓 submitFrame 直接 return false，不再落到 CPU 路徑。
    if (!m_SharedHasPrev) {
        cmd.record_clone(curr_vk, m_PrevVkMat, ncnn::Option());
        cmd.submit_and_wait();
        m_SharedHasPrev = true;
        m_FrameCount++;
        return SharedSubmitReferenceOnly;
    }

    // RIFE forward, VkMat in/out.
    ncnn::Extractor ex = m_Net->create_extractor();
    ex.input("in0", m_PrevVkMat);
    ex.input("in1", curr_vk);
    ex.input("in2", m_TimestepVkMat);
    ncnn::VkMat out_vk;
    if (ex.extract("out0", out_vk, cmd) != 0) {
        cmd.submit_and_wait();
        cmd.record_clone(curr_vk, m_PrevVkMat, ncnn::Option());
        // §REVIEW-1215 R061：clone 之後要 submit_and_wait，否則 m_PrevVkMat 會停在舊幀。
        cmd.submit_and_wait();
        m_SharedHasPrev = true;
        m_FrameCount++;
        return SharedSubmitFailed;
    }

    // Post-shader: out_vk (planar fp32) → m_PackedOutVkMat (RGBA8).
    std::vector<ncnn::vk_constant_type> postConsts(2);
    postConsts[0].i = W;
    postConsts[1].i = H;
    // §REVIEW-1215 SV-R061：m_PackedOutVkMat 是一維（w=W*H、h=1），當 dispatcher 時 y 方向只有 1 個 workgroup，
    // 只有最上面 8 列被寫入；改用和 pre shader 相同、形狀確定是 (W,H,3) 的 curr_vk 當形狀（shader 以 x<W、y<H 為界，
    // 不看 z；z 方向 3 份寫的內容相同）
    cmd.record_pipeline(m_PipelinePost,
                        std::vector<ncnn::VkMat>{ out_vk, m_PackedOutVkMat },
                        postConsts, curr_vk);

    // Save curr → prev for next frame.
    cmd.record_clone(curr_vk, m_PrevVkMat, ncnn::Option());

    if (cmd.submit_and_wait() != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4b: VkCompute submit_and_wait failed");
        return SharedSubmitFailed;
    }
    auto t1 = std::chrono::steady_clock::now();
    m_LastInferenceMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // Step 5: vkCmdCopyBufferToImage (m_PackedOutVkMat → imported output VkImage).
    {
        auto cb = (VkCommandBuffer)m_VkCmdBufImgOut;
        pfnReset(cb, 0);
        VkCommandBufferBeginInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        pfnBegin(cb, &bi);

        // Buffer must be readable for transfer.
        VkBufferMemoryBarrier bb = {};
        bb.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb.srcAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
        bb.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer              = m_PackedOutVkMat.buffer();
        bb.offset              = m_PackedOutVkMat.buffer_offset();
        bb.size                = VK_WHOLE_SIZE;
        pfnBarrier(cb,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                   0, 0, nullptr, 1, &bb, 0, nullptr);

        VkBufferImageCopy region = {};
        region.bufferOffset      = m_PackedOutVkMat.buffer_offset();
        region.bufferRowLength   = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel       = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount     = 1;
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { m_Width, m_Height, 1 };
        pfnBuf2Img(cb, m_PackedOutVkMat.buffer(),
                   (VkImage)m_VkOutputImage, VK_IMAGE_LAYOUT_GENERAL,
                   1, &region);
        pfnEnd(cb);

        VkSubmitInfo si = {};
        si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers    = &cb;

        // §J.1: signal the D3D11 fence at the END of buf→img submit
        // (signalValue = waitValue + 1).  D3D11 will wait on this value
        // before reading m_OutputTex.  This brackets the entire Vulkan
        // section under fence sync, even though there are 3 separate
        // submissions (img→buf, ncnn::VkCompute, buf→img) — only the
        // first waits on D3D11→Vulkan, only the last signals Vulkan→D3D11.
        VkTimelineSemaphoreSubmitInfo tsInfoEnd = {};
        VkSemaphore                   sigSem = VK_NULL_HANDLE;
        if (fenceReady) {
            sigSem = (VkSemaphore)m_VkFenceSemaphore;
            tsInfoEnd.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tsInfoEnd.waitSemaphoreValueCount   = 0;
            tsInfoEnd.pWaitSemaphoreValues      = nullptr;
            tsInfoEnd.signalSemaphoreValueCount = 1;
            tsInfoEnd.pSignalSemaphoreValues    = &signalValue;
            si.pNext                = &tsInfoEnd;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores    = &sigSem;
        }

        VkResult rc = pfnSubmit((VkQueue)m_VkComputeQueue, 1, &si, VK_NULL_HANDLE);
        if (rc != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B buf→img vkQueueSubmit rc=%d (fenceReady=%d)",
                        (int)rc, fenceReady ? 1 : 0);
            bumpFailureAndMaybeDisable("buf2img submit");
            return SharedSubmitFailed;
        }
        // §J.1: with fence sync, no need for vkQueueWaitIdle.  D3D11
        // will block on Wait(fence, signalValue) before reading the
        // output texture, which gives the same ordering guarantee at
        // GPU-level (no CPU stall).
        if (!fenceReady) {
            pfnWait((VkQueue)m_VkComputeQueue);
        }
    }

    // §J.1: D3D11 side waits on fence before reading m_OutputTex.
    // ID3D11DeviceContext4::Wait queues a GPU-side wait; this returns
    // immediately on CPU but D3D11's subsequent reads are gated.
    if (fenceReady) {
        Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4;
        if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4)))) {
            ctx4->Wait((ID3D11Fence*)m_D3D11Fence, signalValue);
        }
        // m_FenceValue 已在 D3D11 Signal 成功後推進 2（見上方 §REVIEW-1215 R061），這裡不再重複加。
    }

    // Reset fail counter on success — we want only consecutive failures
    // to disable the path (transient hiccups should self-heal).
    m_SharedPathFailCount = 0;
    m_SharedHasPrev = true;
    m_FrameCount++;
    return SharedSubmitInterpolated;
}

// ---- pixel format conversion helpers ----
// D3D11 Map gives us interleaved RGBA8 with row pitch >= w*4 (driver
// alignment).  ncnn::Mat for RIFE uses planar [C, H, W] fp32 in 0..1.
// We do the conversion CPU-side; per frame this is ~10 ms at 1080p,
// dominating the staging cost. Phase B (D3D11→D3D12→Vulkan shared
// texture) will eliminate this in a future iteration.

namespace {

void rgba8RowToPlanarFp32(const unsigned char* src, int w,
                          float* outR, float* outG, float* outB)
{
    constexpr float kInv255 = 1.0f / 255.0f;
    for (int x = 0; x < w; ++x) {
        outR[x] = src[x * 4 + 0] * kInv255;
        outG[x] = src[x * 4 + 1] * kInv255;
        outB[x] = src[x * 4 + 2] * kInv255;
    }
}

void planarFp32RowToRgba8(const float* inR, const float* inG, const float* inB,
                          unsigned char* dst, int w)
{
    for (int x = 0; x < w; ++x) {
        float r = inR[x] * 255.0f;
        float g = inG[x] * 255.0f;
        float b = inB[x] * 255.0f;
        if (r < 0.0f) r = 0.0f; else if (r > 255.0f) r = 255.0f;
        if (g < 0.0f) g = 0.0f; else if (g > 255.0f) g = 255.0f;
        if (b < 0.0f) b = 0.0f; else if (b > 255.0f) b = 255.0f;
        dst[x * 4 + 0] = static_cast<unsigned char>(r);
        dst[x * 4 + 1] = static_cast<unsigned char>(g);
        dst[x * 4 + 2] = static_cast<unsigned char>(b);
        dst[x * 4 + 3] = 255;
    }
}

} // namespace

// ---- Phase B.4c: shader correctness selftest ----
// 4×4 packed RGBA8 → planar fp32 round-trip via record_upload + pre-shader
// + record_download.  Validates pipeline reflection / dispatch / memory
// barriers without touching the imported VkImages or D3D11 sync, so a
// failure here pinpoints shader / pipeline issues vs interop issues.

bool NcnnFRUC::selftestSharedPath()
{
    if (!m_PipelinePre || !m_BlobAllocator) return false;

    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
    if (!vkdev) return false;

    // v1.3.39: reuse m_BlobAllocator instead of acquiring a fresh one
    // (would leak the allocator since selftest goes out of scope and
    // the local pointer is dropped).  Staging allocator IS local —
    // selftest reclaim is straightforward via RAII.
    ncnn::VkAllocator* blob    = m_BlobAllocator;
    ncnn::VkAllocator* staging = vkdev->acquire_staging_allocator();

    constexpr int W = 4, H = 4;

    // Build CPU input: pixel(x,y).R = (x*16+y*4)&0xFF (deterministic)
    // We pack into a 1D Mat of W*H uint32s.  ncnn doesn't have a "uint"
    // Mat type so we treat it as W*H elements with elemsize=4 — the
    // bytes flow through unchanged.
    ncnn::Mat cpu_packed(W * H, (size_t)4);
    auto* packed_u32 = static_cast<uint32_t*>(cpu_packed.data);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint32_t r = static_cast<uint32_t>(x * 32 + y * 8) & 0xFFu;
            uint32_t g = static_cast<uint32_t>(x * 16 + y * 4) & 0xFFu;
            uint32_t b = static_cast<uint32_t>(x *  8 + y * 2) & 0xFFu;
            packed_u32[y * W + x] = r | (g << 8) | (b << 16) | (255u << 24);
        }
    }

    // v1.3.39: explicit raw Option — same reasoning as the timestep
    // upload (default Option's fp16 flags would cause record_upload to
    // reformat our uint32 packed buffer as fp16).
    ncnn::Option opt;
    opt.use_vulkan_compute    = true;
    opt.use_fp16_packed       = false;
    opt.use_fp16_storage      = false;
    opt.use_fp16_arithmetic   = false;
    opt.use_int8_storage      = false;
    opt.use_int8_arithmetic   = false;
    opt.use_packing_layout    = false;
    opt.use_shader_pack8      = false;
    opt.blob_vkallocator      = blob;
    opt.staging_vkallocator   = staging;

    // Allocate dedicated test mats (don't touch m_PackedInVkMat which is
    // sized for the full frame).
    ncnn::VkMat gpu_packed;
    ncnn::VkMat gpu_planar(W, H, 3, (size_t)4, blob);

    ncnn::VkTransfer xfer(vkdev);
    xfer.record_upload(cpu_packed, gpu_packed, opt);
    xfer.submit_and_wait();

    ncnn::VkCompute cmd(vkdev);
    std::vector<ncnn::vk_constant_type> consts(2);
    consts[0].i = W;
    consts[1].i = H;
    cmd.record_pipeline(m_PipelinePre,
                        std::vector<ncnn::VkMat>{ gpu_packed, gpu_planar },
                        consts, gpu_planar);

    ncnn::Mat result;
    cmd.record_download(gpu_planar, result, opt);
    if (cmd.submit_and_wait() != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4c selftest: VkCompute submit failed");
        vkdev->reclaim_staging_allocator(staging);
        return false;
    }

    // Verify: 4 sample pixels.  fp32 should be roughly src_byte/255.
    // Tolerance 1/255 is enough — shader does exact divide.
    auto check = [&](int x, int y) -> bool {
        const uint32_t pix = packed_u32[y * W + x];
        const float er = float(pix         & 0xFFu) / 255.0f;
        const float eg = float((pix >>  8) & 0xFFu) / 255.0f;
        const float eb = float((pix >> 16) & 0xFFu) / 255.0f;
        const float ar = result.channel(0).row(y)[x];
        const float ag = result.channel(1).row(y)[x];
        const float ab = result.channel(2).row(y)[x];
        const bool ok =
            std::fabs(ar - er) < 0.01f &&
            std::fabs(ag - eg) < 0.01f &&
            std::fabs(ab - eb) < 0.01f;
        if (!ok) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] phase-B.4c selftest pixel(%d,%d): "
                        "got (%.4f, %.4f, %.4f) expected (%.4f, %.4f, %.4f)",
                        x, y, ar, ag, ab, er, eg, eb);
        }
        return ok;
    };
    const bool pass = check(0, 0) && check(3, 0) && check(0, 3) && check(3, 3);

    vkdev->reclaim_staging_allocator(staging);

    if (pass) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] phase-B.4c selftest PASS — pre-shader produces "
                    "correct planar fp32 from packed RGBA8 (4 sample points within 1/255 tolerance)");
    }
    return pass;
}

namespace {

// D3D11 staging-tex Map() → ncnn::Mat (1, 3, H, W) fp32 normalized.
// out_mat must be created as ncnn::Mat(W, H, 3) before the call.
bool stagingToMat(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging,
                  int w, int h, ncnn::Mat& out_mat)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return false;
    const auto* base = static_cast<const unsigned char*>(m.pData);
    float* r = out_mat.channel(0);
    float* g = out_mat.channel(1);
    float* b = out_mat.channel(2);
    for (int y = 0; y < h; ++y) {
        rgba8RowToPlanarFp32(base + y * m.RowPitch, w,
                             r + y * w, g + y * w, b + y * w);
    }
    ctx->Unmap(staging, 0);
    return true;
}

// ncnn::Mat (3, H, W) fp32 → D3D11 staging-tex Map(WRITE).
bool matToStaging(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging,
                  int w, int h, const ncnn::Mat& in_mat)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_WRITE, 0, &m))) return false;
    auto* base = static_cast<unsigned char*>(m.pData);
    const float* r = in_mat.channel(0);
    const float* g = in_mat.channel(1);
    const float* b = in_mat.channel(2);
    for (int y = 0; y < h; ++y) {
        planarFp32RowToRgba8(r + y * w, g + y * w, b + y * w,
                             base + y * m.RowPitch, w);
    }
    ctx->Unmap(staging, 0);
    return true;
}

} // namespace

bool NcnnFRUC::submitFrame(ID3D11DeviceContext* ctx, double timestamp)
{
    if (!ctx || !m_Net) return false;

    // Phase B.4b: when the shared path is ready (B.4c flips this on
    // after empirical selftest), bypass the CPU staging round-trip
    // entirely.  Failure inside submitFrameShared falls through to
    // the CPU path so a transient Vulkan error doesn't black out the
    // stream — the user might see one frame of stale interp but the
    // next frame recovers.
    if (m_SharedPathReady) {
        const int sharedRc = submitFrameShared(ctx);
        if (sharedRc == SharedSubmitInterpolated) {
            // §REVIEW-1215 R061：共享路徑接手時作廢 CPU 路徑的舊參考幀，之後 fallback 才不會拿非相鄰舊幀插值。
            m_PrevMat.release();
            return true;
        }
        // §REVIEW-1215 R061：共享路徑已吃掉這一格當參考幀（ReferenceOnly）時直接回 false，
        // 不可再落到 CPU 路徑拿未初始化的 m_PrevMat 做插值。
        if (sharedRc == SharedSubmitReferenceOnly) {
            m_PrevMat.release();
            return false;
        }
        // Shared path failed.  Fall through to CPU staging, but discard both
        // paths' previous frames so neither interpolates across the failure.
        m_SharedHasPrev = false;
        m_PrevMat.release();
    }

    // CRITICAL: same dance as GenericFRUC — caller wrote into RTV;
    // we must unbind it before lifting the texture as SRV / staging
    // source, otherwise D3D11 silently drops the SRV bind.
    ID3D11RenderTargetView* nullRTV = nullptr;
    ctx->OMSetRenderTargets(1, &nullRTV, nullptr);
    (void)timestamp;

    // Lift the freshly-rendered frame into a CPU-readable staging
    // texture, then convert RGBA8 → planar fp32 normalized.
    ctx->CopyResource(m_StagingCurrTex.Get(), m_RenderTex.Get());
    ncnn::Mat curr_mat(static_cast<int>(m_Width), static_cast<int>(m_Height), 3);
    if (!stagingToMat(ctx, m_StagingCurrTex.Get(),
                      static_cast<int>(m_Width), static_cast<int>(m_Height),
                      curr_mat)) {
        return false;
    }

    // First frame: stash and skip.  RIFE needs prev + curr; we have
    // only curr so far.  Caller will see "no interp" but the real
    // frame still presents normally via getLastRenderSRV().
    // §REVIEW-1215 R061：用 m_PrevMat 是否為空判斷 CPU 路徑首幀，不與共享路徑共用 m_FrameCount。
    if (m_PrevMat.empty()) {
        m_PrevMat = curr_mat;
        m_FrameCount++;
        return false;
    }

    // RIFE 4.25-lite forward: in0=prev RGB, in1=curr RGB, in2=timestep
    // plane (constant 0.5 for midpoint).  out0 is the interpolated
    // RGB tensor at t=0.5 between prev and curr.
    //
    // §J.3.e.X Final.3b 2026-05-08 — env var VIPLE_RIFE_NATIVE_VK_PROD=1
    // swaps the ncnn inference call for our native Vulkan executor.
    // Lazy-init on first frame; on any failure (init or per-frame),
    // silently fall back to ncnn.
    auto t0 = std::chrono::steady_clock::now();
    ncnn::Mat out_mat;
    bool nativeUsed = false;

    static const bool s_useNative = qEnvironmentVariableIntValue("VIPLE_RIFE_NATIVE_VK_PROD") != 0;
    if (s_useNative && !m_NativeAttempted) {
        m_NativeAttempted = true;
        auto* bridge = new RifeNativeBridge();
        m_NativeImpl = bridge;
        bridge->width  = (int)m_Width;
        bridge->height = (int)m_Height;
        const size_t plane = (size_t)m_Width * (size_t)m_Height;
        bridge->in0.resize(3 * plane);
        bridge->in1.resize(3 * plane);
        bridge->out.resize(3 * plane);

        if (createDedicatedVulkanCtxForNativeRife(*bridge)) {
            viple::rife_native_vk::VulkanCtx ctx;
            ctx.instance = bridge->vkInstance;
            ctx.physicalDevice = bridge->vkPhys;
            ctx.device = bridge->vkDevice;
            ctx.computeQueueFamily = bridge->queueFamily;
            ctx.computeQueue = bridge->vkQueue;
            ctx.getInstanceProcAddr = bridge->pfnGetInstanceProcAddr;

            // §SLIM 2026-05-21 — Native RIFE Vulkan also needs both
            // flownet.param + flownet.bin in one dir; reuse the same
            // helper as NcnnFRUC::loadModel so the lazy-fetch path is
            // identical (and shares the on-disk cache).
            QString modelDir = ensureRifeModelDir(m_ModelDir);
            if (modelDir.isEmpty()) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-NCNN] Final.3b: RIFE model "
                            "unavailable for native executor — skipping");
                m_NativeReady = false;
            } else {
                viple::rife_native_vk::RifeNativeExecutor::InitOptions opts;
                opts.ctx = ctx;
                opts.modelDir = modelDir;
                opts.in0Shape.c = 3; opts.in0Shape.h = (int)m_Height; opts.in0Shape.w = (int)m_Width;
                opts.in1Shape.c = 3; opts.in1Shape.h = (int)m_Height; opts.in1Shape.w = (int)m_Width;
                opts.in2Shape.c = 1; opts.in2Shape.h = 1;             opts.in2Shape.w = 1;
                // Pipeline cache stored in user cache dir to amortise SPIR-V→
                // driver compilation across launches (~50-300 ms savings on 9
                // shaders).  Path::getCacheFileInfo gives the absolute path
                // under VipleStream's cache root.
                opts.pipelineCachePath = Path::getCacheFileInfo("rife_native_vk_pipe.cache").absoluteFilePath();

                if (bridge->executor.initialize(opts)) {
                    m_NativeReady = true;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] Final.3b: native RIFE executor "
                                "initialized — using native path for all subsequent frames");
                } else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-NCNN] Final.3b: native RIFE init failed — "
                                "falling back to ncnn for this NcnnFRUC instance");
                }
            }
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] Final.3b: dedicated Vulkan ctx setup failed — "
                        "falling back to ncnn");
        }
    }

    if (m_NativeReady && m_NativeImpl) {
        auto* bridge = static_cast<RifeNativeBridge*>(m_NativeImpl);
        const int W = (int)m_Width, H = (int)m_Height;
        const size_t plane = (size_t)W * (size_t)H;
        // ncnn::Mat with c=3 stores planes contiguously: data[c=0,0..H*W-1] |
        // data[c=1,0..H*W-1] | data[c=2,...].  But cstep may be padded;
        // use channel(c) for safe per-plane access.
        for (int c = 0; c < 3; c++) {
            const float* srcP = (const float*)m_PrevMat.channel(c);
            const float* srcC = (const float*)curr_mat.channel(c);
            memcpy(bridge->in0.data() + c * plane, srcP, plane * sizeof(float));
            memcpy(bridge->in1.data() + c * plane, srcC, plane * sizeof(float));
        }
        if (bridge->executor.runInference(
                bridge->in0.data(),
                bridge->in1.data(),
                0.5f,
                bridge->out.data())) {
            // Build output ncnn::Mat that downstream matToStaging can read.
            // Allocate once + memcpy planes back.
            out_mat.create(W, H, 3);
            for (int c = 0; c < 3; c++) {
                float* dst = (float*)out_mat.channel(c);
                memcpy(dst, bridge->out.data() + c * plane, plane * sizeof(float));
            }
            nativeUsed = true;
        } else {
            // runInference failed — log once and fall back to ncnn for this frame.
            static std::atomic<bool> s_nativeFailLogged{false};
            if (!s_nativeFailLogged.exchange(true)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] Final.3b: native runInference failed — "
                    "falling back to ncnn for this frame and onward");
            }
        }
    }

    if (!nativeUsed) {
        // Original ncnn path (unchanged).
        ncnn::Extractor ex = m_Net->create_extractor();
        ex.input("in0", m_PrevMat);
        ex.input("in1", curr_mat);
        ex.input("in2", m_TimestepMat);
        if (ex.extract("out0", out_mat) != 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-NCNN] extract(out0) failed @ frame %d",
                        m_FrameCount);
            m_PrevMat = curr_mat;
            m_FrameCount++;
            return false;
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    m_LastInferenceMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // Validate output shape — if RIFE returns garbage (e.g. wrong
    // channel count, empty mat) writing it to staging would emit a
    // black or uninitialized frame which the user sees as "flicker".
    // Bail out and let the caller fall back to real-frame-only.
    if (out_mat.empty() || out_mat.w != static_cast<int>(m_Width) ||
        out_mat.h != static_cast<int>(m_Height) || out_mat.c != 3) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] extract returned unexpected shape "
                    "(w=%d h=%d c=%d empty=%d) @ frame %d — declining interp",
                    out_mat.w, out_mat.h, out_mat.c, (int)out_mat.empty(),
                    m_FrameCount);
        m_PrevMat = curr_mat;
        m_FrameCount++;
        return false;
    }

    // §B-DUMP-NCNN-OUTPUT-CHECK 2026-05-07 — sanity check RIFE output
    // is non-zero.  On RTX 3060 Laptop + NV 596.144 + ncnn 20220729,
    // empirical: RIFE-v4.25-lite forward pass returns all-zero out_mat
    // even with valid prev/curr inputs (verified via diagnostic magenta
    // test that bypasses RIFE).  Probe time (~25ms) suggests Vulkan
    // dispatch happens but produces zeros.  Possible causes:
    //   - ncnn 20220729 + recent NV driver: known issue with rife.Warp
    //     custom layer's pack4/pack8 SPIR-V
    //   - fp16 path corruption with grid_sample-like bilinear
    //   - rife.Warp pipeline uses set_optimal_local_size_xyz which on
    //     some GPUs picks a workgroup size that produces zeros
    // Workaround: log first occurrence so user sees in log; let
    // Generic Compute pick up the slack.
    // §J.3.e.X Final.3b 2026-05-08 — when ncnn::Extractor produces all-zero
    // output (known issue on RTX 3060 + NV 596.144 + ncnn 20220729 + rife.Warp
    // pack4/pack8 SPIR-V), don't propagate the black frame downstream.  Pre-
    // viously: extract returns 0, output validates OK shape, code presents
    // black interp → user sees flicker.  Now: skip-interp this frame so
    // pacer falls back to real-frame-only (perceived as 30fps stutter, not
    // black flash).
    //
    // This becomes especially important when VIPLE_RIFE_NATIVE_VK_PROD=1 +
    // probe-bypass active + Final.3b vkCreateDevice fails — that path lands
    // here and would spam black interp every server frame without this gate.
    if (!nativeUsed) {
        static std::atomic<bool> s_zeroLogged{false};
        const float r0 = ((const float*)out_mat.channel(0))[0];
        const float g0 = ((const float*)out_mat.channel(1))[0];
        const float b0 = ((const float*)out_mat.channel(2))[0];
        const float c0 = ((const float*)out_mat.channel(0))[(out_mat.w * out_mat.h) / 2];
        const bool allZero = (r0 == 0.0f && g0 == 0.0f && b0 == 0.0f && c0 == 0.0f);
        if (allZero) {
            if (!s_zeroLogged.exchange(true)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NCNN] RIFE output is all-zero — known issue with "
                    "ncnn-vulkan + rife.Warp on this driver/GPU.  Skipping interp "
                    "frame to prevent black-frame flicker; expect 30fps stutter "
                    "instead.  Use frucBackend=Generic (D3D11 compute) for working "
                    "FRUC; or wait for §J.3.e.X Final.3b ML route to land.");
            }
            m_PrevMat = curr_mat;
            m_FrameCount++;
            return false;  // skip interp this frame — no black flash
        }
    }

    // Output back to D3D11: fp32 → RGBA8 staging → CopyResource to
    // SRV-side output texture.
    if (!matToStaging(ctx, m_StagingOutTex.Get(),
                      static_cast<int>(m_Width), static_cast<int>(m_Height),
                      out_mat)) {
        m_PrevMat = curr_mat;
        m_FrameCount++;
        return false;
    }
    ctx->CopyResource(m_OutputTex.Get(), m_StagingOutTex.Get());

    // Save current frame as the "prev" tensor for the next call.
    // ncnn::Mat is reference-counted internally so this is cheap.
    m_PrevMat = curr_mat;
    m_FrameCount++;
    return true;
}

void NcnnFRUC::skipFrame(ID3D11DeviceContext* ctx)
{
    if (!ctx) return;
    // §REVIEW-1111：這條路是「這一張已經晚了、不補幀、盡快顯示」。原本為了讓下一次補幀有最新的參考，仍然在
    // Present 之前把整張畫面複製到 staging、Map 讀回（CPU 等 GPU 畫完）、再逐像素轉成浮點（1080p 約 10 ms，
    // 每次還配置約 25 MB）——已經晚的那一張又被多拖一段，更難追回來。
    // 改成不讀回，只把「上一張參考」作廢：下一張進 submitFrame 時當成第一張（只存參考、不補），再下一張才開始補。
    // §REVIEW-1215 R061：共享與 CPU 兩條路徑的上一幀狀態都要各自作廢，不能只重設共用的 m_FrameCount。
    m_PrevMat.release();
    m_SharedHasPrev = false;
    m_FrameCount = 0;
}

void NcnnFRUC::destroy()
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-NCNN] destroy() called (initialized=%d, m_Net=%p)",
                m_Initialized.load(std::memory_order_acquire) ? 1 : 0, (void*)m_Net.get());

    // §J.3.e.X Final.3b — tear down native RIFE executor + dedicated VkDevice.
    // Order: shutdown executor (frees all its VkBuffers / VkPipelines on
    // bridge->vkDevice) → destroy VkDevice → destroy VkInstance →
    // unload vulkan-1.dll handle (HMODULE pinned via LoadLibrary; OK to
    // leak handle since system unloads at process exit).
    if (m_NativeImpl) {
        auto* bridge = static_cast<RifeNativeBridge*>(m_NativeImpl);
        bridge->executor.shutdown();
        if (bridge->vkDevice && bridge->pfnDestroyDevice) {
            bridge->pfnDestroyDevice(bridge->vkDevice, nullptr);
        }
        if (bridge->vkInstance && bridge->pfnDestroyInstance) {
            bridge->pfnDestroyInstance(bridge->vkInstance, nullptr);
        }
        delete bridge;
        m_NativeImpl = nullptr;
    }
    m_NativeReady     = false;
    m_NativeAttempted = false;

    // §REVIEW-1215 R061：submitFrameShared 的 buf→img 是 GPU 端非同步提交，銷毀 fence／command pool／
    // VkImage 前先等我們的計算佇列 idle，避免 GPU 還在讀寫即將被釋放的 Vulkan 資源。
    if (m_VkComputeQueue && m_Net) {
        HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
        if (vk) {
            auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
            if (pfnGDPA) {
                ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
                if (vkdev) {
                    const VkDevice dev = vkdev->vkdevice();
                    auto pfnQueueWaitIdle = (PFN_vkQueueWaitIdle)pfnGDPA(dev, "vkQueueWaitIdle");
                    if (pfnQueueWaitIdle) pfnQueueWaitIdle((VkQueue)m_VkComputeQueue);
                }
            }
        }
    }

    // §J.1: release fence sync FIRST.  VkSemaphore must be destroyed
    // while VulkanDevice is alive; ID3D11Fence must be released before
    // m_Device.Reset().  Idempotent if createFenceSync didn't run.
    destroyFenceSync();

    // Phase B.4b: tear down GPU shared-path resources BEFORE pipelines
    // and m_Net.  Order: query → cmdbufs → cmdpool → VkMats (auto via
    // dtor) → pipelines → m_Net → ncnn instance refcount.
    if (m_D3D11SyncQuery) {
        ((ID3D11Query*)m_D3D11SyncQuery)->Release();
        m_D3D11SyncQuery = nullptr;
    }
    if (m_VkCmdPool) {
        HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
        if (vk) {
            auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
            if (pfnGDPA && m_Net) {
                ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
                if (vkdev) {
                    const VkDevice dev = vkdev->vkdevice();
                    auto pfnDestroyPool = (PFN_vkDestroyCommandPool)pfnGDPA(dev, "vkDestroyCommandPool");
                    if (pfnDestroyPool) {
                        // FreeCommandBuffers is implicit when the pool is destroyed.
                        pfnDestroyPool(dev, (VkCommandPool)m_VkCmdPool, nullptr);
                    }
                }
            }
        }
        m_VkCmdPool = nullptr;
        m_VkCmdBufImgIn = nullptr;
        m_VkCmdBufImgOut = nullptr;
    }
    // ncnn::VkMat dtors release their VkBufferMemory back to ncnn's
    // blob allocator.  The VulkanDevice/blob allocator outlives them
    // because the m_Net.reset() below is what triggers VulkanDevice
    // teardown via destroy_gpu_instance refcount.
    m_PackedInVkMat.release();
    m_PackedOutVkMat.release();
    m_PrevVkMat.release();
    m_TimestepVkMat.release();

    // v1.3.39: release imported VkImage + VkDeviceMemory (B.3 leak).
    // Without this, every destroy/init cycle leaks ~16 MB GPU memory
    // and 2 kernel allocations.  Pre-existing in v1.3.34.  Vulkan
    // entry points still need to be loaded dynamically.
    if (m_VkRenderImage || m_VkOutputImage || m_VkRenderMem || m_VkOutputMem) {
        HMODULE vk = ::GetModuleHandleW(L"vulkan-1.dll");
        if (vk && m_Net) {
            auto pfnGDPA = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                ::GetProcAddress(vk, "vkGetDeviceProcAddr"));
            ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
            if (pfnGDPA && vkdev) {
                const VkDevice dev = vkdev->vkdevice();
                auto pfnDestroyImage = (PFN_vkDestroyImage)pfnGDPA(dev, "vkDestroyImage");
                auto pfnFreeMemory   = (PFN_vkFreeMemory)  pfnGDPA(dev, "vkFreeMemory");
                if (pfnDestroyImage && pfnFreeMemory) {
                    if (m_VkRenderImage) pfnDestroyImage(dev, (VkImage)m_VkRenderImage, nullptr);
                    if (m_VkOutputImage) pfnDestroyImage(dev, (VkImage)m_VkOutputImage, nullptr);
                    if (m_VkRenderMem)   pfnFreeMemory  (dev, (VkDeviceMemory)m_VkRenderMem, nullptr);
                    if (m_VkOutputMem)   pfnFreeMemory  (dev, (VkDeviceMemory)m_VkOutputMem, nullptr);
                }
            }
        }
        m_VkRenderImage = nullptr;
        m_VkOutputImage = nullptr;
        m_VkRenderMem   = nullptr;
        m_VkOutputMem   = nullptr;
    }

    // v1.3.39: reclaim the blob allocator we acquired in
    // initSharedPathResources (and that selftest reused).  Must happen
    // AFTER all VkMats above have released their VkBufferMemory back
    // into the allocator's internal pool but BEFORE m_Net.reset()
    // triggers destroy_gpu_instance, which would leave the allocator
    // dangling on the device's outstanding-acquired list.
    if (m_BlobAllocator) {
        ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
        if (vkdev) vkdev->reclaim_blob_allocator(m_BlobAllocator);
        m_BlobAllocator = nullptr;
    }

    m_VkImagesInGeneralLayout = false;
    // v1.3.41: reclaim the queue we acquired in initSharedPathResources.
    // Must happen before m_Net.reset() triggers destroy_gpu_instance.
    if (m_VkComputeQueue) {
        ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(m_GpuIndex);
        if (vkdev) vkdev->reclaim_queue(m_VkComputeQueueFamily, (VkQueue)m_VkComputeQueue);
        m_VkComputeQueue = nullptr;
    }

    // Phase B.4a: release the GPU conversion pipelines BEFORE m_Net.
    // ncnn::Pipeline holds references into the VulkanDevice that
    // m_Net's destructor would otherwise tear down out from under us.
    if (m_PipelinePre) {
        delete m_PipelinePre;
        m_PipelinePre = nullptr;
    }
    if (m_PipelinePost) {
        delete m_PipelinePost;
        m_PipelinePost = nullptr;
    }
    if (m_Net) {
        m_Net.reset();
        releaseNcnnGpu();
    }
    m_PrevMat.release();
    m_TimestepMat.release();
    m_FrameCount = 0;
    m_SharedHasPrev = false;
    // Close DXGI shared handles before releasing the underlying
    // D3D11 textures (CloseHandle is safe even if Vulkan-side imports
    // were already done — Vulkan keeps its own ref to the memory).
    if (m_SharedRenderHandle) {
        ::CloseHandle(m_SharedRenderHandle);
        m_SharedRenderHandle = nullptr;
    }
    if (m_SharedOutputHandle) {
        ::CloseHandle(m_SharedOutputHandle);
        m_SharedOutputHandle = nullptr;
    }
    m_SharedPathReady = false;
    m_StagingOutTex.Reset();
    m_OutputSRV.Reset();
    m_OutputTex.Reset();
    m_StagingCurrTex.Reset();
    m_LastSRV.Reset();
    m_RenderRTV.Reset();
    m_RenderTex.Reset();
    m_Device.Reset();
    m_Initialized.store(false, std::memory_order_release);
}

#endif // _WIN32
