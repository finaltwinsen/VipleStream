// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-REBAR：第二張卡（B）沒有 ReBAR 時的小 BAR heap 判斷與系統記憶體備援型別挑選（純函式，不碰全域狀態）。
// 放在獨立標頭裡讓單元測試可以直接引入驗證。
#pragma once

#include <cstdint>

#if !defined(VK_VERSION_1_0)
  #include <vulkan/vulkan_core.h>
#endif

namespace viple_dual_memtype {

  enum class SmallBarSkip : uint8_t {
    None = 0,
    TooBig = 1,
    NearlyFull = 2,
  };

  /// 最大的 device-local heap 大小（沒有 device-local heap 回 0）
  inline VkDeviceSize largest_local_heap(const VkPhysicalDeviceMemoryProperties &mp) {
    const uint32_t n = mp.memoryHeapCount < VK_MAX_MEMORY_HEAPS ? mp.memoryHeapCount : VK_MAX_MEMORY_HEAPS;
    VkDeviceSize best = 0;
    for (uint32_t i = 0; i < n; i++) {
      if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > best) {
        best = mp.memoryHeaps[i].size;
      }
    }
    return best;
  }

  /// 同時有 DEVICE_LOCAL 與 HOST_VISIBLE，而且所屬 heap 比最大 device-local heap 小（＝沒有 ReBAR 的小視窗）
  inline bool small_bar_type(const VkPhysicalDeviceMemoryProperties &mp, uint32_t type) {
    if (type >= mp.memoryTypeCount || type >= VK_MAX_MEMORY_TYPES) return false;
    const VkMemoryType &mt = mp.memoryTypes[type];
    constexpr VkMemoryPropertyFlags kNeed = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    if ((mt.propertyFlags & kNeed) != kNeed) return false;
    if (mt.heapIndex >= mp.memoryHeapCount || mt.heapIndex >= VK_MAX_MEMORY_HEAPS) return false;
    return mp.memoryHeaps[mt.heapIndex].size < largest_local_heap(mp);
  }

  /// 若 type 是小 BAR 型別，回傳它對應 heap 的大小；否則回 0
  inline VkDeviceSize small_bar_heap_size(const VkPhysicalDeviceMemoryProperties &mp, uint32_t type) {
    if (!small_bar_type(mp, type)) return 0;
    return mp.memoryHeaps[mp.memoryTypes[type].heapIndex].size;
  }

  /// DEVICE_LOCAL | HOST_VISIBLE 型別所屬 heap 的大小（多個符合時取最大；沒有回 0）
  inline VkDeviceSize cpu_visible_vram(const VkPhysicalDeviceMemoryProperties &mp) {
    const uint32_t nt = mp.memoryTypeCount < VK_MAX_MEMORY_TYPES ? mp.memoryTypeCount : VK_MAX_MEMORY_TYPES;
    const uint32_t nh = mp.memoryHeapCount < VK_MAX_MEMORY_HEAPS ? mp.memoryHeapCount : VK_MAX_MEMORY_HEAPS;
    constexpr VkMemoryPropertyFlags kNeed = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    VkDeviceSize best = 0;
    for (uint32_t i = 0; i < nt; i++) {
      const VkMemoryType &mt = mp.memoryTypes[i];
      if ((mt.propertyFlags & kNeed) != kNeed) continue;
      if (mt.heapIndex >= nh) continue;
      if (mp.memoryHeaps[mt.heapIndex].size > best) best = mp.memoryHeaps[mt.heapIndex].size;
    }
    return best;
  }

  /// 挑同需求但「不含 DEVICE_LOCAL」的系統記憶體型別：先試 HOST_VISIBLE|HOST_COHERENT（原本有 HOST_CACHED 就保留），
  /// 找不到再退回只要 HOST_VISIBLE|HOST_COHERENT；沒有就回 UINT32_MAX。
  inline uint32_t sysmem_type(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits, VkMemoryPropertyFlags fl) {
    uint32_t lim = mp.memoryTypeCount < VK_MAX_MEMORY_TYPES ? mp.memoryTypeCount : VK_MAX_MEMORY_TYPES;
    if (lim > 32u) lim = 32u;
    auto find_no_dl = [&](VkMemoryPropertyFlags need) -> uint32_t {
      for (uint32_t i = 0; i < lim; i++) {
        if ((bits & (1u << i)) == 0) continue;
        const VkMemoryPropertyFlags pf = mp.memoryTypes[i].propertyFlags;
        if ((pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) continue;
        if (pf == need) return i;
      }
      for (uint32_t i = 0; i < lim; i++) {
        if ((bits & (1u << i)) == 0) continue;
        const VkMemoryPropertyFlags pf = mp.memoryTypes[i].propertyFlags;
        if ((pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) continue;
        if ((pf & need) == need) return i;
      }
      return UINT32_MAX;
    };
    constexpr VkMemoryPropertyFlags kBase = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags want = kBase | (fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    uint32_t ty = find_no_dl(want);
    if (ty == UINT32_MAX && want != kBase) ty = find_no_dl(kBase);
    return ty;
  }

  /// 判斷要不要直接跳過小 BAR heap、改放系統記憶體（cap_override > 0 只給測試開關 VIPLE_TEST_B_BAR_MB 覆寫有效大小）。
  /// 門檻：單塊 > heap/4，或累計用量 used + size > heap*3/4，留空間給後面真正需要放在 BAR 上的小塊。
  inline SmallBarSkip classify_small_bar(const VkPhysicalDeviceMemoryProperties &mp, uint32_t type,
                                         VkDeviceSize size, VkDeviceSize used, VkDeviceSize cap_override = 0) {
    const VkDeviceSize raw_heap = small_bar_heap_size(mp, type);
    if (raw_heap == 0) return SmallBarSkip::None;
    const VkDeviceSize heap = cap_override > 0 ? cap_override : raw_heap;
    if (size > heap / 4) return SmallBarSkip::TooBig;
    // 以拆解方式算 heap * 3 / 4，避免大 heap 值直接乘 3 溢位
    const VkDeviceSize limit = (heap / 4) * 3 + ((heap % 4) * 3) / 4;
    if (used > limit || size > limit - used) return SmallBarSkip::NearlyFull;
    return SmallBarSkip::None;
  }

  inline bool skip_small_bar(const VkPhysicalDeviceMemoryProperties &mp, uint32_t type,
                             VkDeviceSize size, VkDeviceSize used, VkDeviceSize cap_override = 0) {
    return classify_small_bar(mp, type, size, used, cap_override) != SmallBarSkip::None;
  }

  /// §DUAL-VRAM-RESERVE：依較小那張卡的最大 device-local heap 大小計算要預留給 layer 自己用的容量。
  /// clamp(b_heap / 10, 256 MB, 512 MB)；小於 2 GB 時回 0。
  inline VkDeviceSize own_reserve(VkDeviceSize b_heap) {
    constexpr VkDeviceSize kMiB = 1024ull * 1024ull;
    constexpr VkDeviceSize kGiB = 1024ull * kMiB;
    if (b_heap < 2 * kGiB) return 0;
    const VkDeviceSize tenth = b_heap / 10;
    if (tenth < 256 * kMiB) return 256 * kMiB;
    if (tenth > 512 * kMiB) return 512 * kMiB;
    return tenth;
  }

  /// §DUAL-VRAM-RESERVE：扣除預留容量，不低於原本的一半且不下溢。
  inline VkDeviceSize app_limit(VkDeviceSize value, VkDeviceSize reserve) {
    const VkDeviceSize half = value / 2;
    if (reserve >= value) return half;
    const VkDeviceSize sub = value - reserve;
    return sub < half ? half : sub;
  }

  struct ClampLimits {
    VkDeviceSize reserve = 0;
    VkDeviceSize heap = 0;
    VkDeviceSize budget = 0;
  };

  /// §DUAL-VRAM-RESERVE：計算兩張卡共用、要回報給應用程式的上限（查 A、查 B 對調輸入結果相同，不會扣兩次）。
  /// reserve_override >= 0 時覆寫預留大小（0＝不預留）；< 0 時使用 own_reserve(較小那張的 heap)。
  inline ClampLimits dual_heap_limits(VkDeviceSize self_heap, VkDeviceSize other_heap,
                                      VkDeviceSize self_budget, VkDeviceSize other_budget,
                                      int64_t reserve_override = -1) {
    ClampLimits out {};
    if (self_heap == 0 || other_heap == 0) return out;
    const VkDeviceSize small_heap = self_heap < other_heap ? self_heap : other_heap;
    out.reserve = reserve_override >= 0 ? static_cast<VkDeviceSize>(reserve_override) : own_reserve(small_heap);
    out.heap = app_limit(small_heap, out.reserve);
    VkDeviceSize raw_bud = small_heap;
    if (self_budget > 0 && self_budget < raw_bud) raw_bud = self_budget;
    if (other_budget > 0 && other_budget < raw_bud) raw_bud = other_budget;
    const VkDeviceSize lim_bud = app_limit(raw_bud, out.reserve);
    out.budget = lim_bud < out.heap ? lim_bud : out.heap;
    return out;
  }

  /// §DUAL-VRAM-RESERVE：套用雙卡共用上限到 mp 與 bud（比上限小的 heap，例如沒有 ReBAR 的 214 MB 小 heap，不會被扣）。
  inline ClampLimits apply_dual_heap_limits(VkPhysicalDeviceMemoryProperties &mp,
                                            VkPhysicalDeviceMemoryBudgetPropertiesEXT *bud,
                                            VkDeviceSize other_heap, VkDeviceSize other_budget,
                                            int64_t reserve_override = -1) {
    const uint32_t nh = mp.memoryHeapCount < VK_MAX_MEMORY_HEAPS ? mp.memoryHeapCount : VK_MAX_MEMORY_HEAPS;
    VkDeviceSize self_heap = 0;
    uint32_t self_idx = 0;
    for (uint32_t i = 0; i < nh; i++) {
      if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > self_heap) {
        self_heap = mp.memoryHeaps[i].size;
        self_idx = i;
      }
    }
    const VkDeviceSize self_bud = (bud && self_heap > 0) ? bud->heapBudget[self_idx] : 0;
    const ClampLimits lim = dual_heap_limits(self_heap, other_heap, self_bud, other_budget, reserve_override);
    if (lim.heap == 0) return lim;
    for (uint32_t i = 0; i < nh; i++) {
      if (!(mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
      if (mp.memoryHeaps[i].size > lim.heap) mp.memoryHeaps[i].size = lim.heap;
      if (bud) {
        VkDeviceSize b = bud->heapBudget[i];
        if (b > lim.budget) b = lim.budget;
        if (b > mp.memoryHeaps[i].size) b = mp.memoryHeaps[i].size;
        bud->heapBudget[i] = b;
      }
    }
    return lim;
  }

  /// §DUAL-VRAM-RESERVE：B 的純 DEVICE_LOCAL 顯存滿時，挑選「heap 不是 device-local、且 bits 允許」的系統記憶體型別。
  /// 優先序：旗標為 0（NVIDIA 影像溢出專用）→ 剛好 HOST_VISIBLE|HOST_COHERENT → 包含 HOST_VISIBLE|HOST_COHERENT；找不到回 UINT32_MAX。
  ///
  /// bits 是 0xFFFFFFFF＝呼叫端不知道這塊之後會放什麼（DXVK 的 chunk：影像與 buffer 都從裡面切）。GTX 10 系列（Pascal）
  /// 以前的 NVIDIA 卡，旗標為 0 的系統記憶體型別有好幾個、依資源種類分開（type 0 只能放 buffer 與 linear 影像，
  /// optimal 彩色影像要 type 1，深度格式各一個）：這時挑不出一個什麼都能放的，回 UINT32_MAX、照舊當成配不到。
  /// GTX 16／RTX 20 系列起只有一個，影像與 buffer 都能放。
  inline uint32_t spill_type(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits) {
    uint32_t lim = mp.memoryTypeCount < VK_MAX_MEMORY_TYPES ? mp.memoryTypeCount : VK_MAX_MEMORY_TYPES;
    if (lim > 32u) lim = 32u;
    const uint32_t nh = mp.memoryHeapCount < VK_MAX_MEMORY_HEAPS ? mp.memoryHeapCount : VK_MAX_MEMORY_HEAPS;
    if (bits == 0xFFFFFFFFu) {
      int plain = 0;
      for (uint32_t i = 0; i < lim; i++) {
        const uint32_t hi = mp.memoryTypes[i].heapIndex;
        if (hi < nh && mp.memoryTypes[i].propertyFlags == 0 && (mp.memoryHeaps[hi].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) plain++;
      }
      if (plain > 1) return UINT32_MAX;
    }
    auto is_sysmem_heap = [&](uint32_t i) -> bool {
      if ((bits & (1u << i)) == 0) return false;
      const uint32_t hi = mp.memoryTypes[i].heapIndex;
      if (hi >= nh) return false;
      if ((mp.memoryHeaps[hi].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) return false;
      if ((mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) return false;
      return true;
    };
    for (uint32_t i = 0; i < lim; i++) {
      if (is_sysmem_heap(i) && mp.memoryTypes[i].propertyFlags == 0) return i;
    }
    constexpr VkMemoryPropertyFlags kBase = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < lim; i++) {
      if (is_sysmem_heap(i) && mp.memoryTypes[i].propertyFlags == kBase) return i;
    }
    for (uint32_t i = 0; i < lim; i++) {
      if (is_sysmem_heap(i) && (mp.memoryTypes[i].propertyFlags & kBase) == kBase) return i;
    }
    return UINT32_MAX;
  }

}  // namespace viple_dual_memtype
