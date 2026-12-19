/**
 * @file streaming/video/av1hwgate.h
 * @brief §AV1-HW-GATE（2.1.31）：不實際試解，就判斷這台機器「一定沒有」AV1 硬體解碼。純邏輯，不依賴 Qt／Vulkan。
 *
 * 為什麼需要：沒有 AV1 硬解的 NVIDIA（例如 GTX 1660 Ti）上，解碼器探測會把每一種 renderer 整套建起來試一張再拆掉，
 * 重複二十幾次才放棄；Linux 實測每次按下開始都卡 11～13.5 秒。這裡假設 NVIDIA 驅動有 AV1 硬解時一定會列出
 * VK_KHR_video_decode_av1（1660 Ti 實測沒列、三種硬解路徑也都失敗），列舉一次就知道答案。
 *
 * 只在證據完整時回 true；任何看不清楚的情況（有別家的 GPU、Vulkan 列出的張數比 render node 少、驅動太舊）都回 false，
 * 由呼叫端照舊實際試解。單元測試：moonlight-qt/tests/av1_hw_gate。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Av1HwGate {

constexpr uint32_t kVendorNvidia = 0x10de;
// VK_KHR_video_decode_av1 從 550 系列的正式版開始提供；留餘裕，更舊的驅動一律不下結論
constexpr uint32_t kMinNvidiaDriverMajor = 560;

struct Gpu {
    uint32_t vendor = 0;
    uint32_t driverMajor = 0;
    bool decodesH265 = false;
    bool decodesAv1 = false;
};

// NVIDIA 的 VkPhysicalDeviceProperties::driverVersion：最高 10 位元是主版號
inline uint32_t nvidiaDriverMajor(uint32_t driverVersion)
{
    return driverVersion >> 22;
}

/**
 * @param gpus              Vulkan 列出的實體 GPU（不含 CPU 型的軟體實作）
 * @param renderNodeVendors /sys/class/drm/renderD* 的 PCI vendor（讀不到的填 0）
 */
inline bool provesNoAv1(const std::vector<Gpu>& gpus, const std::vector<uint32_t>& renderNodeVendors)
{
    if (gpus.empty() || renderNodeVendors.empty() || gpus.size() < renderNodeVendors.size()) {
        return false;
    }
    for (uint32_t vendor : renderNodeVendors) {
        if (vendor != kVendorNvidia) {
            return false;
        }
    }
    for (const Gpu& g : gpus) {
        // decodesH265：確認這個驅動真的有回報影片解碼能力，而不是整組擴充都沒開
        if (g.vendor != kVendorNvidia || g.driverMajor < kMinNvidiaDriverMajor || !g.decodesH265 || g.decodesAv1) {
            return false;
        }
    }
    return true;
}

}  // namespace Av1HwGate
