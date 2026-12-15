// §VR-XR-PORT（2026-12-08）擷取驗測用的測試圖樣：測試程式（viple_xr_probe_d3d11）照這個畫，接收端（viple_vr_recv_win）
// 從收到的像素解出「第幾幀、哪一眼」，再照同一份算法算出整張應有的像素逐位元組比對。只用 C++ 標準標頭。
//
// 每眼一張 w×h，邏輯上是 RGBA8（位元組順序 R,G,B,A；BGRA 類格式由呼叫端自己換順序）：
//   底色        左眼 (200,40,40)、右眼 (40,40,200)
//   漸層帶      y∈[64,128)：(x&255, y&255, (x+y+64*eye)&255)
//   移動方塊    128×128，左眼黃 (255,255,0)、右眼青 (0,255,255)；位置隨幀號移動（square_pos）
//   幀號條碼    y∈[16,24)、x∈[16,16+8*36)：36 格、每格 8×8；第 i 格白＝第 i 位元為 1（0..31 幀號、32..35 眼別）
//   alpha 一律 255
#pragma once

#include <cstddef>
#include <cstdint>

namespace viple_test {

  inline constexpr uint32_t kCodeX = 16, kCodeY = 16, kCodeCell = 8, kCodeBits = 36;
  inline constexpr uint32_t kGradY0 = 64, kGradY1 = 128;
  inline constexpr uint32_t kSquare = 128, kSquareY0 = 160;

  inline void square_pos(uint32_t frame, uint32_t w, uint32_t h, uint32_t *x, uint32_t *y) {
    *x = w > kSquare ? (frame * 16u) % (w - kSquare) : 0;
    const uint32_t span = h > kSquareY0 + kSquare ? h - kSquareY0 - kSquare : 1;
    *y = kSquareY0 + (frame * 8u) % span;
  }

  inline uint64_t code_value(uint32_t frame, uint32_t eye) {
    return (uint64_t) frame | ((uint64_t) (eye & 15u) << 32);
  }

  /// 底色＋漸層（不隨幀變的部分）
  inline void base_pixel(uint32_t eye, uint32_t x, uint32_t y, uint8_t out[4]) {
    if (y >= kGradY0 && y < kGradY1) {
      out[0] = (uint8_t) (x & 255u);
      out[1] = (uint8_t) (y & 255u);
      out[2] = (uint8_t) ((x + y + 64u * eye) & 255u);
    } else if (eye == 0) {
      out[0] = 200, out[1] = 40, out[2] = 40;
    } else {
      out[0] = 40, out[1] = 40, out[2] = 200;
    }
    out[3] = 255;
  }

  inline void square_color(uint32_t eye, uint8_t out[4]) {
    out[0] = eye == 0 ? 255 : 0;
    out[1] = 255;
    out[2] = eye == 0 ? 0 : 255;
    out[3] = 255;
  }

  /// 條碼格（cell 為 0..kCodeBits-1）的顏色
  inline void code_color(uint64_t code, uint32_t cell, uint8_t out[4]) {
    const uint8_t v = ((code >> cell) & 1u) ? 255 : 0;
    out[0] = out[1] = out[2] = v;
    out[3] = 255;
  }

  /// 第 frame 幀、eye 眼的 (x,y) 應該是什麼
  inline void pixel(uint32_t eye, uint32_t frame, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t out[4]) {
    if (y >= kCodeY && y < kCodeY + kCodeCell && x >= kCodeX && x < kCodeX + kCodeCell * kCodeBits) {
      code_color(code_value(frame, eye), (x - kCodeX) / kCodeCell, out);
      return;
    }
    uint32_t sx, sy;
    square_pos(frame, w, h, &sx, &sy);
    if (x >= sx && x < sx + kSquare && y >= sy && y < sy + kSquare) {
      square_color(eye, out);
      return;
    }
    base_pixel(eye, x, y, out);
  }

  /// 從 RGBA 影像（row_pitch 以位元組計）讀條碼。每格取中心像素的 R 是否 > 127。
  /// §REVIEW-1215 R032：改為接受寬高並先檢查條碼區域在影像範圍內；越界時回 false，不再直接讀出界。
  inline bool read_code(const uint8_t *rgba, size_t row_pitch, uint32_t w, uint32_t h, uint64_t *out) {
    if (!rgba || !out) return false;
    const uint32_t need_w = kCodeX + kCodeBits * kCodeCell;
    const uint32_t need_h = kCodeY + kCodeCell;
    if (w < need_w || h < need_h || row_pitch < (size_t) w * 4) return false;
    uint64_t v = 0;
    const uint32_t cy = kCodeY + kCodeCell / 2;
    for (uint32_t i = 0; i < kCodeBits; i++) {
      const uint32_t cx = kCodeX + i * kCodeCell + kCodeCell / 2;
      if (rgba[(size_t) cy * row_pitch + (size_t) cx * 4] > 127) v |= (uint64_t) 1 << i;
    }
    *out = v;
    return true;
  }

}  // namespace viple_test
