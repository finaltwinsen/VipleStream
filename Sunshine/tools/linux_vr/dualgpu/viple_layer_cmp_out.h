// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-READBACK 工作 2：把上傳前的影子／last 比對移到鎖外，得到「真的不同的 4 KB 塊」清單。
// 這個標頭只有純邏輯，不依賴 Vulkan，也不管鎖；整合端負責在鎖外用快照鎖保護讀取、鎖內重新比對清單裡的塊。
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace viple_dual_cmp {

  inline constexpr uint64_t kBlock = 4096;

  /// [a,b) 裡有沒有任何位元組不同。
  inline bool any_difference(const void *a, const void *b, uint64_t n) {
    return n != 0 && std::memcmp(a, b, static_cast<size_t>(n)) != 0;
  }

  /// 把 [lo,hi) 依絕對位移切成 4 KB 塊；回傳第 id 塊和 [lo,hi) 的交集。
  inline bool block_bounds(uint64_t id, uint64_t lo, uint64_t hi, uint64_t &a, uint64_t &b, uint64_t block = kBlock) {
    if (block == 0) block = kBlock;
    const uint64_t s = id * block;
    if (s > hi) return false;
    a = std::max(lo, s);
    const uint64_t e = s + block;
    b = std::min(hi, e);
    return b > a;
  }

  /// 不重複、依序收集重疊的區間清單 [a,b) 所蓋到的 4 KB 塊編號（與 collect_diff_blocks 的 grid 相同）。
  inline void ranges_to_blocks(const std::vector<std::pair<uint64_t, uint64_t>> &ranges, std::vector<uint64_t> &out,
                               uint64_t block = kBlock) {
    out.clear();
    if (block == 0) block = kBlock;
    for (const auto &r : ranges) {
      if (r.second <= r.first) continue;
      const uint64_t first = r.first / block;
      const uint64_t last = (r.second - 1) / block;
      for (uint64_t id = first; id <= last; id++) {
        out.push_back(id);
        if (id == UINT64_MAX / block) break;
      }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
  }

  /// 比較 ranges 蓋到的每一塊 [max(lo,id*block), min(hi,(id+1)*block))，把 sh 與 ls 真的不同的塊編號依序放進 out。
  /// 同一塊被多個 range 蓋到只會看一次（用完整塊在 [lo,hi) 內的交集比對）。
  inline void collect_diff_blocks(const void *sh, const void *ls, uint64_t lo, uint64_t hi,
                                  const std::vector<std::pair<uint64_t, uint64_t>> &ranges,
                                  std::vector<uint64_t> &out, uint64_t block = kBlock) {
    out.clear();
    if (!sh || !ls || hi <= lo) return;
    if (block == 0) block = kBlock;
    std::vector<uint64_t> ids;
    for (const auto &r : ranges) {
      const uint64_t a = std::max(lo, r.first), b = std::min(hi, r.second);
      if (b <= a) continue;
      const uint64_t first = a / block;
      const uint64_t last = (b - 1) / block;
      for (uint64_t id = first; id <= last; id++) {
        ids.push_back(id);
        if (id == UINT64_MAX / block) break;
      }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    const auto *s = static_cast<const uint8_t *>(sh);
    const auto *l = static_cast<const uint8_t *>(ls);
    for (uint64_t id : ids) {
      uint64_t a = 0, b = 0;
      if (!block_bounds(id, lo, hi, a, b, block)) continue;
      if (any_difference(s + a, l + a, b - a)) out.push_back(id);
    }
  }

  /// 把塊編號清單轉成 copy_mem 逐塊處理用的區間（每塊跟 [lo,hi) 的交集，不重疊、依序）。
  inline void blocks_to_ranges(const std::vector<uint64_t> &blocks, uint64_t lo, uint64_t hi,
                               std::vector<std::pair<uint64_t, uint64_t>> &out, uint64_t block = kBlock) {
    out.clear();
    if (block == 0) block = kBlock;
    uint64_t last_end = lo;
    for (uint64_t id : blocks) {
      uint64_t a = 0, b = 0;
      if (!block_bounds(id, lo, hi, a, b, block)) continue;
      if (a < last_end) a = last_end;
      if (b <= a) continue;
      if (!out.empty() && out.back().second == a) out.back().second = b;
      else out.push_back({a, b});
      last_end = b;
    }
  }

}  // namespace viple_dual_cmp
