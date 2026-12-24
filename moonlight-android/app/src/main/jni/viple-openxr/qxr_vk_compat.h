#pragma once

// Android 8（API 26／27）的 libvulkan.so 沒有匯出 Vulkan 1.1 的函式，直接連結會讓整個 .so 載不進去。
// 一律執行時查：查不到就當成 Vulkan 1.0，呼叫端照原本的流程回報不支援。
#include <vulkan/vulkan.h>

namespace qxr {

inline uint32_t loaderVulkanApi() {
    const auto enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    uint32_t api = 0;
    if (!enumerateVersion || enumerateVersion(&api) != VK_SUCCESS || api == 0) {
        return VK_API_VERSION_1_0;
    }
    return api;
}

// 實例要用 Vulkan 1.1 建立；查不到時 features 不變（呼叫端看到的全是 VK_FALSE）。
inline void getPhysicalDeviceFeatures2(VkInstance instance, VkPhysicalDevice device,
                                       VkPhysicalDeviceFeatures2* features) {
    const auto getFeatures = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2"));
    if (getFeatures) {
        getFeatures(device, features);
    }
}

} // namespace qxr
