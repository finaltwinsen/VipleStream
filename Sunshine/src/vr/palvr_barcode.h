/**
 * @file src/vr/palvr_barcode.h
 * @brief 第 1 期無人驗證用的條碼。不在 palvr_abi.h 裡，版面改了不用升 ABI。
 *
 * 左眼純色、右眼另一個純色。每眼左上角一塊 2×2 像素的位元格，內容是
 * magic、眼別、frame_seq 低 32 位、sample_id、以及 xor 檢查碼。
 * server 與探針都 include 這份，條碼才不會各寫各的。
 *
 * 這是除錯圖樣，不是線上格式。log 與註解以外的位元組佈局以這裡的常數為準。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace palvr::barcode {

  constexpr uint8_t k_magic = 0xA5;
  constexpr int k_cell = 2;
  constexpr int k_cols = 16;
  constexpr int k_origin = 2;
  constexpr int k_payload_bytes = 11; /* magic、eye、frame_lo、sample、xor */
  constexpr int k_bits = k_payload_bytes * 8;
  constexpr int k_rows = (k_bits + k_cols - 1) / k_cols; /* 6 */
  constexpr int k_grid_w = k_origin + k_cols * k_cell; /* 34 */
  constexpr int k_grid_h = k_origin + k_rows * k_cell; /* 14 */

  /* BGRA，與 DXGI_FORMAT_B8G8R8A8_UNORM 的位元組順序相同。 */
  constexpr uint8_t k_left[4] = {200, 40, 20, 255};
  constexpr uint8_t k_right[4] = {20, 180, 40, 255};
  constexpr uint8_t k_bit1[4] = {255, 255, 255, 255};
  constexpr uint8_t k_bit0[4] = {0, 0, 0, 255};

  inline void store_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) (v & 0xFFu);
    p[1] = (uint8_t) ((v >> 8) & 0xFFu);
    p[2] = (uint8_t) ((v >> 16) & 0xFFu);
    p[3] = (uint8_t) ((v >> 24) & 0xFFu);
  }

  inline uint32_t load_u32(const uint8_t *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
  }

  inline void pack_payload(uint8_t out[k_payload_bytes], int eye, uint32_t frame_lo, uint32_t sample_id) {
    out[0] = k_magic;
    out[1] = (uint8_t) (eye & 1);
    store_u32(out + 2, frame_lo);
    store_u32(out + 6, sample_id);
    uint8_t x = 0;
    for (int i = 0; i < k_payload_bytes - 1; ++i) {
      x = (uint8_t) (x ^ out[i]);
    }
    out[k_payload_bytes - 1] = x;
  }

  inline int payload_bit(const uint8_t payload[k_payload_bytes], int bit) {
    if (bit < 0 || bit >= k_bits) {
      return 0;
    }
    const int byte = bit / 8;
    const int shift = 7 - (bit % 8); /* 每個位元組由高位先寫 */
    return (payload[byte] >> shift) & 1;
  }

  inline void put_px(uint8_t *bgra, int pitch, int x, int y, const uint8_t color[4]) {
    uint8_t *p = bgra + (size_t) y * (size_t) pitch + (size_t) x * 4u;
    std::memcpy(p, color, 4);
  }

  /**
   * 畫單眼。bgra 的寬是 eye_w、高是 eye_h、pitch 是位元組。
   * 眼睛太小放不進格子時不畫條碼（呼叫端不該用小於 k_grid 的尺寸）。
   */
  inline void fill_eye(uint8_t *bgra, int pitch, int eye_w, int eye_h, int eye, uint32_t frame_lo, uint32_t sample_id) {
    const uint8_t *solid = (eye & 1) == 0 ? k_left : k_right;
    for (int y = 0; y < eye_h; ++y) {
      uint8_t *row = bgra + (size_t) y * (size_t) pitch;
      for (int x = 0; x < eye_w; ++x) {
        std::memcpy(row + (size_t) x * 4u, solid, 4);
      }
    }
    if (eye_w < k_grid_w || eye_h < k_grid_h) {
      return;
    }
    uint8_t payload[k_payload_bytes];
    pack_payload(payload, eye & 1, frame_lo, sample_id);
    for (int r = 0; r < k_rows; ++r) {
      for (int c = 0; c < k_cols; ++c) {
        const int bit = r * k_cols + c;
        const uint8_t *color = payload_bit(payload, bit) ? k_bit1 : k_bit0;
        const int x0 = k_origin + c * k_cell;
        const int y0 = k_origin + r * k_cell;
        for (int dy = 0; dy < k_cell; ++dy) {
          for (int dx = 0; dx < k_cell; ++dx) {
            put_px(bgra, pitch, x0 + dx, y0 + dy, color);
          }
        }
      }
    }
  }

  inline bool color_near(const uint8_t *px, const uint8_t expect[4]) {
    for (int i = 0; i < 4; ++i) {
      const int d = (int) px[i] - (int) expect[i];
      if (d > 8 || d < -8) {
        return false;
      }
    }
    return true;
  }

  /** (0,0) 在格子外面，必須是該眼的純色。眼別對不上（左右對調）回 false。 */
  inline bool eye_color_ok(const uint8_t *bgra, int pitch, int eye) {
    return color_near(bgra, (eye & 1) == 0 ? k_left : k_right);
  }

  struct decoded_t {
    bool ok = false;
    uint8_t eye = 0xFF;
    uint32_t frame_lo = 0;
    uint32_t sample_id = 0;
  };

  /** 讀格子中央。亮度 >= 128 當 1。檢查碼或 magic 不合時 ok 為 false。 */
  inline decoded_t decode_eye(const uint8_t *bgra, int pitch) {
    decoded_t out;
    uint8_t payload[k_payload_bytes] = {};
    for (int bit = 0; bit < k_bits; ++bit) {
      const int r = bit / k_cols;
      const int c = bit % k_cols;
      const int x = k_origin + c * k_cell;
      const int y = k_origin + r * k_cell;
      const uint8_t *px = bgra + (size_t) y * (size_t) pitch + (size_t) x * 4u;
      const int lum = ((int) px[0] + (int) px[1] + (int) px[2]) / 3;
      if (lum >= 128) {
        payload[bit / 8] = (uint8_t) (payload[bit / 8] | (uint8_t) (1u << (7 - (bit % 8))));
      }
    }
    uint8_t x = 0;
    for (int i = 0; i < k_payload_bytes - 1; ++i) {
      x = (uint8_t) (x ^ payload[i]);
    }
    if (payload[0] != k_magic || payload[k_payload_bytes - 1] != x || payload[1] > 1) {
      return out;
    }
    out.ok = true;
    out.eye = payload[1];
    out.frame_lo = load_u32(payload + 2);
    out.sample_id = load_u32(payload + 6);
    return out;
  }

}  // namespace palvr::barcode
