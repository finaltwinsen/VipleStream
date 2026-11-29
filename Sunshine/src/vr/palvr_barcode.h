/**
 * @file src/vr/palvr_barcode.h
 * @brief 無人驗證用的條碼。不在 palvr_abi.h 裡，版面改了不用升 ABI。
 *
 * 左眼純色、右眼另一個純色。每眼左上角一塊 2×2 像素的位元格。
 * 前 11 個位元組是第 1 期的內容：magic、眼別、frame_seq 低 32 位、sample_id、以及這 10 個位元組的 xor。
 * 第 2 期在後面加 4 個 int16（套用那一筆姿態的四元數，各分量量化到 ±32767）與這 8 個位元組的 xor。
 * 只讀前 88 個位元的舊解碼仍能對上第 1 期的欄位；格子高度變了，server 與探針要一起換這份標頭。
 *
 * 這是除錯圖樣，不是線上格式。log 與註解以外的位元組佈局以這裡的常數為準。
 * 探針是 C++20，這份標頭不用 C++23 才有的語法。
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
  constexpr int k_core_bytes = 11; /* magic、eye、frame_lo、sample、xor。與第 1 期相同 */
  constexpr int k_quat_bytes = 8; /* 4×int16，小端，x,y,z,w */
  constexpr int k_payload_bytes = k_core_bytes + k_quat_bytes + 1; /* 20：四元數後面再一個 xor */
  constexpr int k_bits = k_payload_bytes * 8; /* 160 */
  constexpr int k_rows = (k_bits + k_cols - 1) / k_cols; /* 10 */
  constexpr int k_grid_w = k_origin + k_cols * k_cell; /* 34 */
  constexpr int k_grid_h = k_origin + k_rows * k_cell; /* 22 */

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

  inline void store_i16(uint8_t *p, int16_t v) {
    const uint16_t u = static_cast<uint16_t>(v);
    p[0] = static_cast<uint8_t>(u & 0xFFu);
    p[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
  }

  inline int16_t load_i16(const uint8_t *p) {
    const uint16_t u = static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
    return static_cast<int16_t>(u);
  }

  /// 分量夾在 [-1, 1] 後四捨五入到 ±32767。不用 ±32768，int16 的負端會溢位。NaN 當 -1。
  inline int16_t quantize_component(float v) {
    if (!(v >= -1.0f)) {
      v = -1.0f;
    } else if (v > 1.0f) {
      v = 1.0f;
    }
    const double scaled = static_cast<double>(v) * 32767.0;
    long rounded = static_cast<long>(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
    if (rounded > 32767) {
      rounded = 32767;
    }
    if (rounded < -32767) {
      rounded = -32767;
    }
    return static_cast<int16_t>(rounded);
  }

  /// rot 為 null 時用單位四元數 (0,0,0,1)。
  inline void quantize_quat(const float rot[4], int16_t out[4]) {
    float q[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (rot) {
      q[0] = rot[0];
      q[1] = rot[1];
      q[2] = rot[2];
      q[3] = rot[3];
    }
    for (int i = 0; i < 4; ++i) {
      out[i] = quantize_component(q[i]);
    }
  }

  /// 每個分量允許差 1，蓋過四捨五入。q 與 -q 是同一個旋轉，但兩邊抄的是同一組浮點數，比分量就夠。
  inline bool quat_quant_close(const int16_t a[4], const int16_t b[4]) {
    for (int i = 0; i < 4; ++i) {
      const int d = static_cast<int>(a[i]) - static_cast<int>(b[i]);
      if (d > 1 || d < -1) {
        return false;
      }
    }
    return true;
  }

  inline void pack_payload(uint8_t out[k_payload_bytes], int eye, uint32_t frame_lo, uint32_t sample_id, const float rot[4]) {
    out[0] = k_magic;
    out[1] = (uint8_t) (eye & 1);
    store_u32(out + 2, frame_lo);
    store_u32(out + 6, sample_id);
    uint8_t x = 0;
    for (int i = 0; i < k_core_bytes - 1; ++i) {
      x = (uint8_t) (x ^ out[i]);
    }
    out[k_core_bytes - 1] = x;
    int16_t q[4];
    quantize_quat(rot, q);
    for (int i = 0; i < 4; ++i) {
      store_i16(out + k_core_bytes + i * 2, q[i]);
    }
    uint8_t qx = 0;
    for (int i = 0; i < k_quat_bytes; ++i) {
      qx = (uint8_t) (qx ^ out[k_core_bytes + i]);
    }
    out[k_payload_bytes - 1] = qx;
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
   * rot 是這一幀套用的姿態；null 畫成單位四元數。
   * 眼睛太小放不進格子時不畫條碼（呼叫端不該用小於 k_grid 的尺寸）。
   */
  inline void fill_eye(uint8_t *bgra, int pitch, int eye_w, int eye_h, int eye, uint32_t frame_lo, uint32_t sample_id, const float rot[4] = nullptr) {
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
    pack_payload(payload, eye & 1, frame_lo, sample_id, rot);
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
    bool ok = false; /* 前 11 個位元組的 magic 與 xor。跟四元數無關 */
    bool quat_ok = false; /* 四元數那 8 個位元組的 xor。ok 為 false 時這個也是 false */
    uint8_t eye = 0xFF;
    uint32_t frame_lo = 0;
    uint32_t sample_id = 0;
    int16_t quat[4] = {};
  };

  /** 讀格子中央。亮度 >= 128 當 1。核心檢查碼或 magic 不合時 ok 為 false。四元數檢查碼不合只讓 quat_ok 為 false。 */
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
    for (int i = 0; i < k_core_bytes - 1; ++i) {
      x = (uint8_t) (x ^ payload[i]);
    }
    if (payload[0] != k_magic || payload[k_core_bytes - 1] != x || payload[1] > 1) {
      return out;
    }
    out.ok = true;
    out.eye = payload[1];
    out.frame_lo = load_u32(payload + 2);
    out.sample_id = load_u32(payload + 6);
    uint8_t qx = 0;
    for (int i = 0; i < k_quat_bytes; ++i) {
      qx = (uint8_t) (qx ^ payload[k_core_bytes + i]);
    }
    if (payload[k_payload_bytes - 1] == qx) {
      out.quat_ok = true;
      for (int i = 0; i < 4; ++i) {
        out.quat[i] = load_i16(payload + k_core_bytes + i * 2);
      }
    }
    return out;
  }

}  // namespace palvr::barcode
