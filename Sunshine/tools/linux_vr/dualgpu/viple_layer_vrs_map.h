// SPDX-License-Identifier: GPL-3.0-only
// 異色瞳不對稱：密度附件的一格離「弱卡那隻眼的中心」多遠。純函式（tests/unit/test_dualgpu_vrs_map.cpp）
#pragma once
#include <cmath>
#include <cstdint>

namespace vrsmap {
  /// 弱卡那隻眼在繪圖目標裡的位置
  enum kind_e : uint8_t {
    whole = 0,  ///< 整張都是它：兩眼各畫一張，或一次畫兩眼時的其中一層
    right_half = 1,  ///< 兩眼並排在同一張，它是右半
  };

  /**
   * @brief 像素 (px, py) 的橢圓距離：眼睛中心＝0、上下左右邊緣＝1。
   * 並排時左半不是弱卡畫的那隻眼（只有全畫面的繪圖會碰到），一律回 0＝維持 1x1。
   */
  inline float radius(float px, float py, uint32_t w, uint32_t h, kind_e kind) {
    const float half_w = kind == right_half ? w * 0.25f : w * 0.5f;
    const float mid_x = kind == right_half ? w * 0.75f : w * 0.5f;
    if (kind == right_half && px < w * 0.5f) return 0.0f;
    const float cx = (px - mid_x) / half_w, cy = (py - h * 0.5f) / (h * 0.5f);
    return std::sqrt(cx * cx + cy * cy);
  }

  /// 弱卡實際用的多重取樣數：cap 是上限（0＝不限）。只往下壓，不會把沒開的變成有開
  inline uint32_t cap_samples(uint32_t n, uint32_t cap) {
    return cap && n > cap ? cap : n;
  }

  /// 設定值：只收 2、4；其他（含 off、1、8）都是 0＝不限。1 倍的來源不能 resolve，所以不收
  inline uint32_t parse_cap(const char *v) {
    return v && v[1] == 0 && (v[0] == '2' || v[0] == '4') ? (uint32_t) (v[0] - '0') : 0;
  }
}  // namespace vrsmap
