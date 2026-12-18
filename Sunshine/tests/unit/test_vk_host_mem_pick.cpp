/**
 * @file tests/unit/test_vk_host_mem_pick.cpp
 * @brief §FLAT-MV-READBACK-CACHED：讀回緩衝的 Vulkan 記憶體型別挑選（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/vk_host_mem_pick.h>

using namespace vk_host_mem;

namespace {
  constexpr std::uint32_t VIS_COH = k_host_visible | k_host_coherent;
  constexpr std::uint32_t VIS_COH_CACHED = k_host_visible | k_host_coherent | k_host_cached;
  constexpr std::uint32_t BAR = k_device_local | k_host_visible | k_host_coherent;
}  // namespace

// NVIDIA（Linux，GTX 1660 Ti 實際列出的順序）：0＝無、1／2＝顯示卡、3＝系統記憶體不可快取、4＝可快取、5＝BAR
TEST(VkHostMemPick, NvidiaLinuxPicksCachedSystemMemory) {
  const std::uint32_t flags[] = {0, k_device_local, k_device_local, VIS_COH, VIS_COH_CACHED, BAR};
  const std::uint32_t idx = pick_readback(flags, 6, 0x3Fu);
  EXPECT_EQ(idx, 4u);
  EXPECT_TRUE(is_cached(flags, 6, idx));
}

TEST(VkHostMemPick, FallsBackToUncachedWhenNoCachedType) {
  const std::uint32_t flags[] = {k_device_local, VIS_COH, BAR};
  const std::uint32_t idx = pick_readback(flags, 3, 0x7u);
  EXPECT_EQ(idx, 1u);
  EXPECT_FALSE(is_cached(flags, 3, idx));
}

TEST(VkHostMemPick, AvoidsBarWindowWhenSystemMemoryExists) {
  // BAR 排在前面也不要選：CPU 讀它要走 PCIe
  const std::uint32_t flags[] = {BAR, VIS_COH};
  EXPECT_EQ(pick_readback(flags, 2, 0x3u), 1u);
}

TEST(VkHostMemPick, UsesBarOnlyWhenItIsTheOnlyMappableType) {
  const std::uint32_t flags[] = {k_device_local, BAR};
  EXPECT_EQ(pick_readback(flags, 2, 0x3u), 1u);
}

TEST(VkHostMemPick, IntegratedGpuCachedDeviceLocalIsAccepted) {
  // 內顯常見：全部都是 DEVICE_LOCAL，可快取的那個最好
  const std::uint32_t flags[] = {k_device_local, BAR, BAR | k_host_cached};
  EXPECT_EQ(pick_readback(flags, 3, 0x7u), 2u);
}

TEST(VkHostMemPick, RespectsAllowedBits) {
  const std::uint32_t flags[] = {0, k_device_local, k_device_local, VIS_COH, VIS_COH_CACHED, BAR};
  // 這個緩衝不能放在 4 號型別
  EXPECT_EQ(pick_readback(flags, 6, 0x3Fu & ~(1u << 4)), 3u);
}

TEST(VkHostMemPick, NonCoherentCachedIsNotPicked) {
  // 不一致的可快取記憶體讀之前要 invalidate，這裡不收，交給呼叫端原本的挑法
  const std::uint32_t flags[] = {k_device_local, k_host_visible | k_host_cached};
  EXPECT_EQ(pick_readback(flags, 2, 0x3u), k_none);
}

TEST(VkHostMemPick, EmptyOrDisallowedReturnsNone) {
  const std::uint32_t flags[] = {VIS_COH_CACHED};
  EXPECT_EQ(pick_readback(flags, 0, 0x1u), k_none);
  EXPECT_EQ(pick_readback(flags, 1, 0x0u), k_none);
  EXPECT_FALSE(is_cached(flags, 1, k_none));
}

TEST(VkHostMemPick, FirstOfEqualScoreWins) {
  const std::uint32_t flags[] = {VIS_COH_CACHED, VIS_COH_CACHED};
  EXPECT_EQ(pick_readback(flags, 2, 0x3u), 0u);
}
