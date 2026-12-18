/**
 * @file src/vk_host_mem_pick.h
 * @brief §FLAT-MV-READBACK-CACHED：挑「GPU 寫、CPU 讀」用的 Vulkan 記憶體型別（純邏輯，不含 vulkan.h，給單元測試用）。
 *
 * 原本讀回緩衝用 HOST_VISIBLE|HOST_COHERENT 找第一個符合的型別。NVIDIA（Linux，GTX 1660 Ti）上第一個符合的是
 * 沒有 HOST_CACHED 的系統記憶體，CPU 逐筆讀它很慢：平面向量每張讀 120x68 的向量加 1/8 網格的代價，
 * take() 扣掉等 GPU 的時間實測約 2 ms，全部直接加在送出延遲上；改用 HOST_CACHED 的型別後同一段是 0.3～0.5 ms。
 * 也避開 DEVICE_LOCAL|HOST_VISIBLE（BAR 視窗）：那是顯示卡上的記憶體，CPU 讀要經過 PCIe。
 * 旗標值與 VkMemoryPropertyFlagBits 相同（呼叫端用 static_assert 對過）。
 */
#pragma once

#include <cstdint>

namespace vk_host_mem {
  constexpr std::uint32_t k_device_local = 0x1;
  constexpr std::uint32_t k_host_visible = 0x2;
  constexpr std::uint32_t k_host_coherent = 0x4;
  constexpr std::uint32_t k_host_cached = 0x8;
  constexpr std::uint32_t k_none = 0xFFFFFFFFu;

  /**
   * @param flags 每個記憶體型別的 propertyFlags（VkPhysicalDeviceMemoryProperties::memoryTypes[i].propertyFlags）
   * @param count 型別數
   * @param allowed VkMemoryRequirements::memoryTypeBits
   * @return 型別索引；沒有可映射又一致（不用 invalidate）的型別時回 k_none，呼叫端退回原本的挑法。
   * 優先順序：可快取 > 不在顯示卡上 > 其他。只收 HOST_COHERENT，讀之前不必 vkInvalidateMappedMemoryRanges。
   */
  inline std::uint32_t pick_readback(const std::uint32_t *flags, std::uint32_t count, std::uint32_t allowed) {
    constexpr std::uint32_t need = k_host_visible | k_host_coherent;
    std::uint32_t best = k_none;
    int best_score = -1;
    for (std::uint32_t i = 0; i < count && i < 32; ++i) {
      if ((allowed & (1u << i)) == 0 || (flags[i] & need) != need) {
        continue;
      }
      const int score = ((flags[i] & k_host_cached) ? 2 : 0) + ((flags[i] & k_device_local) ? 0 : 1);
      if (score > best_score) {  // 同分取前面的，跟驅動排的順序一致
        best_score = score;
        best = i;
      }
    }
    return best;
  }

  inline bool is_cached(const std::uint32_t *flags, std::uint32_t count, std::uint32_t index) {
    return index < count && (flags[index] & k_host_cached) != 0;
  }
}  // namespace vk_host_mem
