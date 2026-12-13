/**
 * @file src/platform/windows/display_ram_rotate.h
 * @brief §REVIEW-1213 H28：RAM 擷取（DDA 軟體編碼）把未旋轉的擷取貼圖轉成桌面方向。
 *
 * DDA 交出來的貼圖是面板掃描方向（width_before_rotation × height_before_rotation），桌面（width × height）
 * 在 90／270 度時寬高對調。VRAM 路徑靠 shader 轉（base_vs.hlsl，convert 用 -(rotation-1) 步）；RAM 路徑原本
 * 整塊照抄，90／270 度時尺寸永遠對不上（每幀 reinit、沒有畫面），180 度時畫面上下顛倒。
 *
 * 對應關係（與 shader、gpu_cursor_t::update_viewport 一致；W、H 是桌面寬高）：
 *   ROTATE90  桌面 (x, y) ← 貼圖 (y, W-1-x)
 *   ROTATE180 桌面 (x, y) ← 貼圖 (W-1-x, H-1-y)
 *   ROTATE270 桌面 (x, y) ← 貼圖 (H-1-y, x)
 * 只處理每像素 4 位元組（RAM 路徑只收 B8G8R8A8／B8G8R8X8）。不含 Windows 標頭，方便單元測試。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace platf::dxgi::ram_rotate {

  // 與 DXGI_MODE_ROTATION 的值相同（UNSPECIFIED=0、IDENTITY=1、ROTATE90=2、ROTATE180=3、ROTATE270=4）
  constexpr int k_unspecified = 0;
  constexpr int k_identity = 1;
  constexpr int k_rotate90 = 2;
  constexpr int k_rotate180 = 3;
  constexpr int k_rotate270 = 4;

  constexpr bool needs_rotation(int rotation) {
    return rotation == k_rotate90 || rotation == k_rotate180 || rotation == k_rotate270;
  }

  constexpr bool swaps_axes(int rotation) {
    return rotation == k_rotate90 || rotation == k_rotate270;
  }

  /**
   * @brief 把擷取貼圖（src，未旋轉）複製成桌面方向（dst）。
   * @param src_w, src_h 擷取貼圖的寬高（width_before_rotation／height_before_rotation）。
   * @param dst_pitch 目的每列位元組數（至少 dst 寬 × 4）。
   * @return false＝參數不合（不寫任何東西）。
   */
  inline bool copy_rotated_32bpp(const std::uint8_t *src, std::size_t src_pitch, int src_w, int src_h, std::uint8_t *dst, std::size_t dst_pitch, int rotation) {
    if (!src || !dst || src_w <= 0 || src_h <= 0) {
      return false;
    }
    const int dst_w = swaps_axes(rotation) ? src_h : src_w;
    const int dst_h = swaps_axes(rotation) ? src_w : src_h;
    if (src_pitch < static_cast<std::size_t>(src_w) * 4 || dst_pitch < static_cast<std::size_t>(dst_w) * 4) {
      return false;
    }
    if (!needs_rotation(rotation)) {
      for (int y = 0; y < src_h; ++y) {
        std::memcpy(dst + y * dst_pitch, src + y * src_pitch, static_cast<std::size_t>(src_w) * 4);
      }
      return true;
    }
    for (int dy = 0; dy < dst_h; ++dy) {
      std::uint8_t *out = dst + dy * dst_pitch;
      for (int dx = 0; dx < dst_w; ++dx) {
        int tx;
        int ty;
        switch (rotation) {
          case k_rotate90:
            tx = dy;
            ty = dst_w - 1 - dx;
            break;
          case k_rotate180:
            tx = dst_w - 1 - dx;
            ty = dst_h - 1 - dy;
            break;
          default:  // k_rotate270
            tx = dst_h - 1 - dy;
            ty = dx;
            break;
        }
        std::uint32_t px;
        std::memcpy(&px, src + ty * src_pitch + static_cast<std::size_t>(tx) * 4, 4);
        std::memcpy(out + static_cast<std::size_t>(dx) * 4, &px, 4);
      }
    }
    return true;
  }

}  // namespace platf::dxgi::ram_rotate
