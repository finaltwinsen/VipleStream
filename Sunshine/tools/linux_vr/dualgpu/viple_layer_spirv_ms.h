// SPDX-License-Identifier: GPL-3.0-only
// 弱卡降多重取樣數（VIPLE_MIRROR_ASYM_MSAA）與降周邊密度（VIPLE_MIRROR_ASYM_VRS）要看／改的 SPIR-V。
// 純函式（tests/unit/test_dualgpu_vrs_map.cpp）。
//
// ms_wrap：著色器常把取樣數寫死，自己把第 0～7 個取樣點逐一讀出來平均或取最近深度。貼圖在第二張卡只剩 2 或 4 個取樣點時，
// 超出的編號會讀到 0：畫面變暗（4 → 2 倍正好剩一半）、水面深度全錯。把編號繞回有效範圍（編號 & (上限-1)）之後，
// 每個取樣點被讀到的次數相同，平均不變；最大／最小值也對。
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vrsspv {
  constexpr uint32_t kMagic = 0x07230203;

  /// 帶有影像運算元的讀取：[op|長度, 結果型別, 結果, 影像, 座標, 遮罩, 運算元…]。回傳取樣編號在指令裡的位置，沒有就是 0
  inline uint32_t sample_word(const uint32_t *ins, uint32_t op, uint32_t wc) {
    if ((op != 95 && op != 98 && op != 313 && op != 320) || wc < 7) return 0;  // ImageFetch、ImageRead 與各自的 Sparse 版
    const uint32_t mask = ins[5];
    if (!(mask & 0x40)) return 0;
    uint32_t at = 6;
    for (uint32_t bit : {0x1u, 0x2u, 0x4u, 0x8u, 0x10u, 0x20u})  // Bias、Lod、Grad（兩個）、ConstOffset、Offset、ConstOffsets
      if (mask & bit) at += bit == 0x4u ? 2 : 1;
    return at < wc ? at : 0;
  }

  /// 有要改的地方就寫進 out 並回 true；不是 SPIR-V、格式不對或沒有依編號讀取樣點都回 false（照原樣用）。cap 要是 2 的次方
  inline bool ms_wrap(const uint32_t *w, size_t n, uint32_t cap, std::vector<uint32_t> &out) {
    if (!w || n < 5 || w[0] != kMagic || cap < 2 || (cap & (cap - 1))) return false;
    uint32_t int_t = 0;
    size_t first_fn = 0, hits = 0;
    for (size_t i = 5; i < n;) {
      const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
      if (!wc || i + wc > n) return false;
      if (op == 21 && wc >= 4 && w[i + 2] == 32 && !int_t) int_t = w[i + 1];
      else if (op == 54 && !first_fn) first_fn = i;
      hits += sample_word(w + i, op, wc) != 0;
      i += wc;
    }
    if (!hits || !first_fn) return false;
    uint32_t bound = w[3];
    out.clear();
    out.reserve(n + 8 + hits * 5);
    out.insert(out.end(), w, w + first_fn);
    if (!int_t) {
      int_t = bound++;
      out.insert(out.end(), {(4u << 16) | 21, int_t, 32u, 0u});
    }
    const uint32_t c = bound++;
    out.insert(out.end(), {(4u << 16) | 43, int_t, c, cap - 1});
    for (size_t i = first_fn; i < n;) {
      const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
      if (const uint32_t at = sample_word(w + i, op, wc)) {
        const uint32_t id = bound++;
        out.insert(out.end(), {(5u << 16) | 199, int_t, id, w[i + at], c});  // OpBitwiseAnd
        out.insert(out.end(), w + i, w + i + wc);
        out[out.size() - wc + at] = id;
      } else out.insert(out.end(), w + i, w + i + wc);
      i += wc;
    }
    out[3] = bound;
    return true;
  }

  /// 會丟棄像素（鏤空的葉子、用網點淡出的物件）：粗著色時一次丟一整塊，前後兩層丟的不一致就會透出背景
  inline bool discards(const uint32_t *w, size_t n) {
    if (!w || n < 5 || w[0] != kMagic) return false;
    for (size_t i = 5; i < n;) {
      const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
      if (!wc || i + wc > n) return false;
      if (op == 252 || op == 4416 || op == 5380) return true;  // OpKill、OpTerminateInvocation、OpDemoteToHelperInvocation
      i += wc;
    }
    return false;
  }
}  // namespace vrsspv
