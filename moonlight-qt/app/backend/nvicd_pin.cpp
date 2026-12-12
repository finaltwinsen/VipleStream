#include "nvicd_pin.h"

#include <QtGlobal>
#include <QByteArray>

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <cstdint>
#include <cstdio>
#endif

namespace {
const char* g_status = nullptr;
}

void viplePinNvidiaIcd()
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // Loader 1.3.259+ 看到這個才不會在 vkDestroyInstance 時 dlclose ICD。
    // 必須在 libvulkan 第一次初始化前放進環境。ICD 本體另外用 RTLD_NODELETE
    // 釘住，避免已經載入的 loader 仍把映射卸掉、旗標被清成 0。
    qputenv("VK_LOADER_DISABLE_DYNAMIC_LIBRARY_UNLOADING", QByteArray("1"));

    void* handle = dlopen("libGLX_nvidia.so.0", RTLD_NOW | RTLD_NODELETE);
    if (handle == nullptr) {
        g_status = "[VIPLE-CC1] NVIDIA ICD not present; pin skipped";
        return;
    }

    using NegFn = int (*)(std::uint32_t*);
    auto negotiate = reinterpret_cast<NegFn>(dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    if (negotiate == nullptr) {
        g_status = "[VIPLE-CC1] NVIDIA ICD missing vk_icdNegotiateLoaderICDInterfaceVersion";
        return;
    }

    // 與 loader 1.4 的 CURRENT_LOADER_ICD_INTERFACE_VERSION 相同。驅動會把
    // 實際採用的版本寫回。這裡要的是它的副作用：單執行緒把函式指標填好。
    std::uint32_t version = 7;
    const int rc = negotiate(&version);
    static char buf[96];
    std::snprintf(buf, sizeof(buf), "[VIPLE-CC1] NVIDIA ICD pin negotiate rc=%d ver=%u", rc, version);
    g_status = buf;
#else
    g_status = nullptr;
#endif
}

const char* vipleNvidiaIcdPinStatus()
{
    return g_status;
}
