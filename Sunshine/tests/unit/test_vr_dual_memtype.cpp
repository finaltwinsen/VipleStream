/**
 * @file tests/unit/test_vr_dual_memtype.cpp
 * @brief §DUAL-REBAR：第二張卡沒有 ReBAR 時的小 BAR 判斷與系統記憶體備援型別挑選（純函式）。
 */
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <tools/linux_vr/dualgpu/viple_layer_memtype.h>

using namespace viple_dual_memtype;

namespace {

  constexpr VkDeviceSize kMiB = 1024ull * 1024ull;
  constexpr VkDeviceSize kGiB = 1024ull * kMiB;
  constexpr VkMemoryPropertyFlags kDL = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr VkMemoryPropertyFlags kHV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr VkMemoryPropertyFlags kHC = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  constexpr VkMemoryPropertyFlags kCached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

  // (a) 有 ReBAR 的 16 GB 卡：DL|HV|HC 與 DL 同在 heap0（16 GB）
  VkPhysicalDeviceMemoryProperties make_rebar_16g() {
    VkPhysicalDeviceMemoryProperties mp {};
    mp.memoryHeapCount = 2;
    mp.memoryHeaps[0] = {16 * kGiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    mp.memoryHeaps[1] = {32 * kGiB, 0};
    mp.memoryTypeCount = 5;
    mp.memoryTypes[0] = {0, 1};
    mp.memoryTypes[1] = {kDL, 0};
    mp.memoryTypes[2] = {kHV | kHC, 1};
    mp.memoryTypes[3] = {kHV | kHC | kCached, 1};
    mp.memoryTypes[4] = {kDL | kHV | kHC, 0};
    return mp;
  }

  // (b) 沒有 ReBAR 的 6 GB 卡：DL|HV|HC 獨立放在 heap2（214 MB、DEVICE_LOCAL）
  VkPhysicalDeviceMemoryProperties make_smallbar_6g() {
    VkPhysicalDeviceMemoryProperties mp {};
    mp.memoryHeapCount = 3;
    mp.memoryHeaps[0] = {6 * kGiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    mp.memoryHeaps[1] = {32 * kGiB, 0};
    mp.memoryHeaps[2] = {214 * kMiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    mp.memoryTypeCount = 5;
    mp.memoryTypes[0] = {0, 1};
    mp.memoryTypes[1] = {kDL, 0};
    mp.memoryTypes[2] = {kHV | kHC, 1};
    mp.memoryTypes[3] = {kHV | kHC | kCached, 1};
    mp.memoryTypes[4] = {kDL | kHV | kHC, 2};
    return mp;
  }

  // (c) 內顯型：只有一個 DEVICE_LOCAL heap，所有型別都帶 DEVICE_LOCAL
  VkPhysicalDeviceMemoryProperties make_igpu() {
    VkPhysicalDeviceMemoryProperties mp {};
    mp.memoryHeapCount = 1;
    mp.memoryHeaps[0] = {8 * kGiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    mp.memoryTypeCount = 3;
    mp.memoryTypes[0] = {kDL, 0};
    mp.memoryTypes[1] = {kDL | kHV | kHC, 0};
    mp.memoryTypes[2] = {kDL | kHV | kHC | kCached, 0};
    return mp;
  }

}  // namespace

TEST(VrDualMemtype, LargestLocalAndCpuVisibleVram) {
  const auto a = make_rebar_16g();
  EXPECT_EQ(largest_local_heap(a), 16 * kGiB);
  EXPECT_EQ(cpu_visible_vram(a), 16 * kGiB);

  const auto b = make_smallbar_6g();
  EXPECT_EQ(largest_local_heap(b), 6 * kGiB);
  EXPECT_EQ(cpu_visible_vram(b), 214 * kMiB);

  const auto c = make_igpu();
  EXPECT_EQ(largest_local_heap(c), 8 * kGiB);
  EXPECT_EQ(cpu_visible_vram(c), 8 * kGiB);

  VkPhysicalDeviceMemoryProperties empty {};
  EXPECT_EQ(largest_local_heap(empty), 0u);
  EXPECT_EQ(cpu_visible_vram(empty), 0u);
}

TEST(VrDualMemtype, SmallBarTypeDetection) {
  const auto a = make_rebar_16g();
  for (uint32_t i = 0; i < a.memoryTypeCount; i++) {
    EXPECT_FALSE(small_bar_type(a, i)) << "rebar type=" << i;
  }

  const auto b = make_smallbar_6g();
  EXPECT_FALSE(small_bar_type(b, 0));
  EXPECT_FALSE(small_bar_type(b, 1));
  EXPECT_FALSE(small_bar_type(b, 2));
  EXPECT_FALSE(small_bar_type(b, 3));
  EXPECT_TRUE(small_bar_type(b, 4));
  EXPECT_EQ(small_bar_heap_size(b, 4), 214 * kMiB);
  EXPECT_EQ(small_bar_heap_size(b, 1), 0u);
  EXPECT_FALSE(small_bar_type(b, 99));

  const auto c = make_igpu();
  for (uint32_t i = 0; i < c.memoryTypeCount; i++) {
    EXPECT_FALSE(small_bar_type(c, i)) << "igpu type=" << i;
  }
}

TEST(VrDualMemtype, SkipSmallBarThresholds) {
  const auto a = make_rebar_16g();
  const auto b = make_smallbar_6g();
  const auto c = make_igpu();
  const VkDeviceSize heap = 214 * kMiB;
  const VkDeviceSize quarter = heap / 4;
  const VkDeviceSize three_quarter = (heap / 4) * 3 + ((heap % 4) * 3) / 4;

  // 有 ReBAR 與內顯型都不算小 BAR
  EXPECT_FALSE(skip_small_bar(a, 4, 256 * kMiB, 15 * kGiB));
  EXPECT_FALSE(skip_small_bar(c, 1, 256 * kMiB, 7 * kGiB));
  // 非小 BAR 型別不跳過
  EXPECT_FALSE(skip_small_bar(b, 1, 256 * kMiB, 0));

  // 門檻一：單塊 > heap / 4
  EXPECT_FALSE(skip_small_bar(b, 4, quarter, 0));
  EXPECT_EQ(classify_small_bar(b, 4, quarter, 0), SmallBarSkip::None);
  EXPECT_TRUE(skip_small_bar(b, 4, quarter + 1, 0));
  EXPECT_EQ(classify_small_bar(b, 4, quarter + 1, 0), SmallBarSkip::TooBig);

  // 門檻二：used + size > heap * 3 / 4（且單塊不超過 heap / 4）
  const VkDeviceSize chunk = 32 * kMiB;
  EXPECT_FALSE(skip_small_bar(b, 4, chunk, three_quarter - chunk));
  EXPECT_EQ(classify_small_bar(b, 4, chunk, three_quarter - chunk), SmallBarSkip::None);
  EXPECT_TRUE(skip_small_bar(b, 4, chunk, three_quarter - chunk + 1));
  EXPECT_EQ(classify_small_bar(b, 4, chunk, three_quarter - chunk + 1), SmallBarSkip::NearlyFull);

  // 極大 used 不溢位
  EXPECT_TRUE(skip_small_bar(b, 4, 4 * kMiB, std::numeric_limits<VkDeviceSize>::max() - 1));

  // 主卡與第二張卡都沒有 ReBAR 時，DXVK chunk <= heap / 7，低用量不會被跳過
  EXPECT_FALSE(skip_small_bar(b, 4, heap / 7, 0));

  // 測試開關 cap_override（VIPLE_TEST_B_BAR_MB）覆寫有效小 BAR 大小
  const VkDeviceSize cap = 64 * kMiB;
  EXPECT_FALSE(skip_small_bar(b, 4, 16 * kMiB, 0, cap));
  EXPECT_TRUE(skip_small_bar(b, 4, 16 * kMiB + 1, 0, cap));
  EXPECT_FALSE(skip_small_bar(b, 4, 16 * kMiB, 32 * kMiB, cap));
  EXPECT_TRUE(skip_small_bar(b, 4, 16 * kMiB, 32 * kMiB + 1, cap));
}

TEST(VrDualMemtype, SysmemTypeAvoidsDeviceLocalAndRespectsBits) {
  const auto b = make_smallbar_6g();
  const auto c = make_igpu();
  constexpr uint32_t kAll = 0xFFFFFFFFu;

  // DL|HV|HC → 選型別 2（HV|HC，無 DL）
  const uint32_t t_uncached = sysmem_type(b, kAll, kDL | kHV | kHC);
  EXPECT_EQ(t_uncached, 2u);
  EXPECT_EQ(b.memoryTypes[t_uncached].propertyFlags & kDL, 0u);

  // 帶 HOST_CACHED → 先選型別 3；遮掉 3 後退回型別 2
  EXPECT_EQ(sysmem_type(b, kAll, kDL | kHV | kHC | kCached), 3u);
  EXPECT_EQ(sysmem_type(b, kAll & ~(1u << 3), kDL | kHV | kHC | kCached), 2u);

  // 只有型別 3 可用時，原本不要求 CACHED 也退得到型別 3
  EXPECT_EQ(sysmem_type(b, kAll & ~(1u << 2), kDL | kHV | kHC), 3u);

  // bits 把系統記憶體型別都遮掉時回 UINT32_MAX（不會硬選型別 4 的 DL|HV|HC）
  const uint32_t no_sysmem_bits = kAll & ~((1u << 2) | (1u << 3));
  EXPECT_EQ(sysmem_type(b, no_sysmem_bits, kDL | kHV | kHC), UINT32_MAX);

  // 內顯型全部帶 DEVICE_LOCAL → 一律回 UINT32_MAX
  EXPECT_EQ(sysmem_type(c, kAll, kDL | kHV | kHC), UINT32_MAX);
  EXPECT_EQ(sysmem_type(c, kAll, kDL | kHV | kHC | kCached), UINT32_MAX);
}

TEST(VrDualMemtype, OwnReserveValues) {
  EXPECT_EQ(own_reserve(1 * kGiB), 0u);
  EXPECT_EQ(own_reserve(2 * kGiB - 1), 0u);
  EXPECT_EQ(own_reserve(2 * kGiB), 256 * kMiB);
  EXPECT_EQ(own_reserve(4 * kGiB), (4 * kGiB) / 10);
  EXPECT_EQ(own_reserve(6 * kGiB), 512 * kMiB);
  EXPECT_EQ(own_reserve(8 * kGiB), 512 * kMiB);
  EXPECT_EQ(own_reserve(16 * kGiB), 512 * kMiB);
}

TEST(VrDualMemtype, AppLimitBounds) {
  // 正常扣減與不預留
  EXPECT_EQ(app_limit(5966 * kMiB, 512 * kMiB), 5454 * kMiB);
  EXPECT_EQ(app_limit(5198 * kMiB, 512 * kMiB), 4686 * kMiB);
  EXPECT_EQ(app_limit(5966 * kMiB, 0), 5966 * kMiB);

  // 不低於原本的一半
  EXPECT_EQ(app_limit(800 * kMiB, 512 * kMiB), 400 * kMiB);

  // 不下溢且仍不低於一半
  EXPECT_EQ(app_limit(100 * kMiB, 512 * kMiB), 50 * kMiB);
  EXPECT_EQ(app_limit(0, 512 * kMiB), 0u);
  EXPECT_EQ(app_limit(512 * kMiB, 512 * kMiB), 256 * kMiB);
}

TEST(VrDualMemtype, SpillTypeAcrossThreeTables) {
  const auto a = make_rebar_16g();
  const auto b = make_smallbar_6g();
  const auto c = make_igpu();
  constexpr uint32_t kAll = 0xFFFFFFFFu;

  // 有 ReBAR 的 16 GB 與無 ReBAR 的 6 GB：優先選旗標為 0 的型別 0，遮掉後選 HV|HC（型別 2），再遮掉選型別 3
  for (const auto *mp : {&a, &b}) {
    const uint32_t t0 = spill_type(*mp, kAll);
    EXPECT_EQ(t0, 0u);
    EXPECT_EQ(mp->memoryHeaps[mp->memoryTypes[t0].heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT, 0u);

    const uint32_t t2 = spill_type(*mp, kAll & ~(1u << 0));
    EXPECT_EQ(t2, 2u);
    EXPECT_EQ(mp->memoryHeaps[mp->memoryTypes[t2].heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT, 0u);

    const uint32_t t3 = spill_type(*mp, kAll & ~((1u << 0) | (1u << 2)));
    EXPECT_EQ(t3, 3u);
    EXPECT_EQ(mp->memoryHeaps[mp->memoryTypes[t3].heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT, 0u);

    // bits 把非 device-local heap 的型別全部遮掉時回 UINT32_MAX
    const uint32_t only_local = (1u << 1) | (1u << 4);
    EXPECT_EQ(spill_type(*mp, only_local), UINT32_MAX);
  }

  // 內顯型全部位於 device-local heap → 一律回 UINT32_MAX
  EXPECT_EQ(spill_type(c, kAll), UINT32_MAX);

  // 即使型別旗標為 0，只要所屬 heap 帶 DEVICE_LOCAL 也不會被選到
  VkPhysicalDeviceMemoryProperties tricky {};
  tricky.memoryHeapCount = 2;
  tricky.memoryHeaps[0] = {6 * kGiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  tricky.memoryHeaps[1] = {32 * kGiB, 0};
  tricky.memoryTypeCount = 2;
  tricky.memoryTypes[0] = {0, 0};          // 在 device-local heap 上，不可選
  tricky.memoryTypes[1] = {kHV | kHC, 1};  // 在系統記憶體 heap 上，可選
  EXPECT_EQ(spill_type(tricky, kAll), 1u);
}

TEST(VrDualMemtype, SpillTypeOnPascalNeedsToKnowTheResource) {
  // GTX 10 系列（Pascal）以前的 NVIDIA 卡（公開的 vulkaninfo，GTX 1050 Ti）：旗標為 0 的系統記憶體型別有七個，
  // 依資源種類分開——type 0 只能放 buffer 與 linear 影像，type 1 是 optimal 彩色影像，type 2～6 是各種深度格式
  VkPhysicalDeviceMemoryProperties mp {};
  mp.memoryHeapCount = 3;
  mp.memoryHeaps[0] = {4 * kGiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  mp.memoryHeaps[1] = {16 * kGiB, 0};
  mp.memoryHeaps[2] = {246 * kMiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  mp.memoryTypeCount = 11;
  for (uint32_t i = 0; i <= 6; i++) {
    mp.memoryTypes[i] = {0, 1};
  }
  mp.memoryTypes[7] = {kDL, 0};
  mp.memoryTypes[8] = {kHV | kHC, 1};
  mp.memoryTypes[9] = {kHV | kHC | kCached, 1};
  mp.memoryTypes[10] = {kDL | kHV | kHC, 2};

  // DXVK 的 chunk（不知道之後切給影像還是 buffer）：挑不出一個都能放的型別 → 不溢出，照舊當成配不到。
  // 選了 type 0 的話，之後綁上去的 optimal 貼圖違反 memoryTypeBits
  EXPECT_EQ(spill_type(mp, 0xFFFFFFFFu), UINT32_MAX);
  // 專屬配置帶著第二張卡自己的 memoryTypeBits：照它允許的挑
  EXPECT_EQ(spill_type(mp, 1u << 1), 1u);  // optimal 彩色影像
  EXPECT_EQ(spill_type(mp, 1u << 3), 3u);  // 某一種深度格式
  EXPECT_EQ(spill_type(mp, (1u << 1) | (1u << 7)), 1u);  // 影像的遮罩通常是「這一種系統記憶體＋DEVICE_LOCAL」
  EXPECT_EQ(spill_type(mp, 1u << 7), UINT32_MAX);  // 只允許 DEVICE_LOCAL：沒有可以溢出的地方

  // 旗標為 0 的型別只有一個的卡（GTX 16／RTX 20 系列起）不受影響
  EXPECT_EQ(spill_type(make_smallbar_6g(), 0xFFFFFFFFu), 0u);
  // 另一個旗標為 0 的型別在 device-local heap 上：不算在內
  auto one = make_smallbar_6g();
  one.memoryTypeCount = 6;
  one.memoryTypes[5] = {0, 0};
  EXPECT_EQ(spill_type(one, 0xFFFFFFFFu), 0u);
}

TEST(VrDualMemtype, DualHeapLimitsAndClamp) {
  // 16052 / 5966 MB、budget 15284 / 5198 MB（實際 5060 Ti + 1660 Ti 數據）
  const VkDeviceSize a_heap = 16052 * kMiB;
  const VkDeviceSize a_bud = 15284 * kMiB;
  const VkDeviceSize b_heap = 5966 * kMiB;
  const VkDeviceSize b_bud = 5198 * kMiB;

  // 查 A 與查 B 回同一個上限（不扣兩次）
  const ClampLimits lim_a = dual_heap_limits(a_heap, b_heap, a_bud, b_bud);
  const ClampLimits lim_b = dual_heap_limits(b_heap, a_heap, b_bud, a_bud);
  EXPECT_EQ(lim_a.reserve, 512 * kMiB);
  EXPECT_EQ(lim_a.heap, 5454 * kMiB);
  EXPECT_EQ(lim_a.budget, 4686 * kMiB);
  EXPECT_EQ(lim_b.reserve, lim_a.reserve);
  EXPECT_EQ(lim_b.heap, lim_a.heap);
  EXPECT_EQ(lim_b.budget, lim_a.budget);

  // apply_dual_heap_limits：查 A
  {
    auto mp_a = make_rebar_16g();
    mp_a.memoryHeaps[0].size = a_heap;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bud_a {};
    bud_a.heapBudget[0] = a_bud;
    const ClampLimits applied = apply_dual_heap_limits(mp_a, &bud_a, b_heap, b_bud);
    EXPECT_EQ(applied.reserve, 512 * kMiB);
    EXPECT_EQ(mp_a.memoryHeaps[0].size, 5454 * kMiB);
    EXPECT_EQ(bud_a.heapBudget[0], 4686 * kMiB);
  }

  // apply_dual_heap_limits：查 B（無 ReBAR 的 214 MB 小 heap 不可被扣）
  {
    auto mp_b = make_smallbar_6g();
    mp_b.memoryHeaps[0].size = b_heap;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bud_b {};
    bud_b.heapBudget[0] = b_bud;
    bud_b.heapBudget[2] = 200 * kMiB;
    const ClampLimits applied = apply_dual_heap_limits(mp_b, &bud_b, a_heap, a_bud);
    EXPECT_EQ(applied.reserve, 512 * kMiB);
    EXPECT_EQ(mp_b.memoryHeaps[0].size, 5454 * kMiB);
    EXPECT_EQ(bud_b.heapBudget[0], 4686 * kMiB);
    EXPECT_EQ(mp_b.memoryHeaps[2].size, 214 * kMiB);
    EXPECT_EQ(bud_b.heapBudget[2], 200 * kMiB);
  }

  // 兩張一樣大（6 + 6 GB）也要扣
  {
    auto mp_same = make_smallbar_6g();
    mp_same.memoryHeaps[0].size = b_heap;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bud_same {};
    bud_same.heapBudget[0] = b_bud;
    bud_same.heapBudget[2] = 214 * kMiB;
    const ClampLimits applied = apply_dual_heap_limits(mp_same, &bud_same, b_heap, b_bud);
    EXPECT_EQ(applied.reserve, 512 * kMiB);
    EXPECT_EQ(mp_same.memoryHeaps[0].size, 5454 * kMiB);
    EXPECT_EQ(bud_same.heapBudget[0], 4686 * kMiB);
    EXPECT_EQ(mp_same.memoryHeaps[2].size, 214 * kMiB);
    EXPECT_EQ(bud_same.heapBudget[2], 214 * kMiB);
  }

  // reserve_override = 0（不預留）
  const ClampLimits lim_zero = dual_heap_limits(a_heap, b_heap, a_bud, b_bud, 0);
  EXPECT_EQ(lim_zero.reserve, 0u);
  EXPECT_EQ(lim_zero.heap, b_heap);
  EXPECT_EQ(lim_zero.budget, b_bud);
}
