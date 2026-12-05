// Linux VR：Vulkan 匯出的 RGBA／BGRA surface → pitch-linear NV12。
// 建置機沒有 nvcc。clang -O2 -x cuda --cuda-device-only 只出 PTX，執行時 cuModuleLoadData。
// -O2 不能拿掉：沒開最佳化時 device 函式不會內聯，縮小 3840x1920 會從約 0.2 ms 變成約 8 ms。
// 不能 include CUDA 標頭。色彩是 BT.709 limited（16..235／16..240），跟 Sunshine 的 VR 路徑同一套。
typedef unsigned long long viple_u64;
typedef unsigned char viple_u8;

// __nvvm_read_ptx_sreg_* 是 clang 的 NVPTX 內建，不要再宣告，否則會變成未定義的呼叫。
__attribute__((device)) static inline unsigned viple_gx() {
  return __nvvm_read_ptx_sreg_ctaid_x() * __nvvm_read_ptx_sreg_ntid_x() + __nvvm_read_ptx_sreg_tid_x();
}

__attribute__((device)) static inline unsigned viple_gy() {
  return __nvvm_read_ptx_sreg_ctaid_y() * __nvvm_read_ptx_sreg_ntid_y() + __nvvm_read_ptx_sreg_tid_y();
}

// x 是像素座標。surface 的 byte 位址是像素 * 4。回傳前三個通道，第四個（A）丟掉。
__attribute__((device)) static inline void viple_load4(viple_u64 surf, int x, int y, unsigned &c0, unsigned &c1, unsigned &c2) {
  unsigned alpha = 0;
  asm volatile("suld.b.2d.v4.b8.clamp {%0,%1,%2,%3}, [%4, {%5,%6}];"
               : "=r"(c0), "=r"(c1), "=r"(c2), "=r"(alpha)
               : "l"(surf), "r"(x * 4), "r"(y));
}

__attribute__((device)) static inline float viple_luma(float r, float g, float b) {
  return 16.f + (219.f / 255.f) * (0.2126f * r + 0.7152f * g + 0.0722f * b);
}

__attribute__((device)) static inline float viple_cb(float r, float g, float b) {
  return 128.f + (224.f / 255.f) * ((-0.114572f) * r + (-0.385428f) * g + 0.5f * b);
}

__attribute__((device)) static inline float viple_cr(float r, float g, float b) {
  return 128.f + (224.f / 255.f) * (0.5f * r + (-0.454153f) * g + (-0.045847f) * b);
}

__attribute__((device)) static inline viple_u8 viple_sat8(float value) {
  if (value < 0.f) {
    value = 0.f;
  }
  if (value > 255.f) {
    value = 255.f;
  }
  return (viple_u8) (value + 0.5f);
}

__attribute__((device)) static inline void viple_rgb(unsigned c0, unsigned c1, unsigned c2, int bgr, float &r, float &g, float &b) {
  if (bgr) {
    b = (float) c0;
    g = (float) c1;
    r = (float) c2;
  } else {
    r = (float) c0;
    g = (float) c1;
    b = (float) c2;
  }
}

// 輸出像素中心對到來源的連續座標，雙線性，座標夾在影像內。鋪滿，不留邊。
// off_x：來源範圍在整張影像裡的左緣（§VR-DUAL-EYE 只取一隻眼時用；整張時是 0）。sx 與 src_w 都以這個範圍為準，
// 所以夾邊不會讀到範圍外（另一隻眼）的像素。
__attribute__((device)) static inline void viple_sample(viple_u64 surf, float sx, float sy, int src_w, int src_h, int bgr, float &r, float &g, float &b, int off_x = 0) {
  if (sx < 0.f) {
    sx = 0.f;
  }
  if (sy < 0.f) {
    sy = 0.f;
  }
  float max_x = (float) (src_w - 1);
  float max_y = (float) (src_h - 1);
  if (sx > max_x) {
    sx = max_x;
  }
  if (sy > max_y) {
    sy = max_y;
  }
  int x0 = (int) sx;
  int y0 = (int) sy;
  int x1 = x0 + 1;
  int y1 = y0 + 1;
  if (x1 >= src_w) {
    x1 = src_w - 1;
  }
  if (y1 >= src_h) {
    y1 = src_h - 1;
  }
  float fx = sx - (float) x0;
  float fy = sy - (float) y0;
  unsigned c00, c01, c02, c10, c11, c12, c20, c21, c22, c30, c31, c32;
  viple_load4(surf, x0 + off_x, y0, c00, c01, c02);
  viple_load4(surf, x1 + off_x, y0, c10, c11, c12);
  viple_load4(surf, x0 + off_x, y1, c20, c21, c22);
  viple_load4(surf, x1 + off_x, y1, c30, c31, c32);
  float r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
  viple_rgb(c00, c01, c02, bgr, r00, g00, b00);
  viple_rgb(c10, c11, c12, bgr, r10, g10, b10);
  viple_rgb(c20, c21, c22, bgr, r01, g01, b01);
  viple_rgb(c30, c31, c32, bgr, r11, g11, b11);
  float w00 = (1.f - fx) * (1.f - fy);
  float w10 = fx * (1.f - fy);
  float w01 = (1.f - fx) * fy;
  float w11 = fx * fy;
  r = r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11;
  g = g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11;
  b = b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11;
}

// 每個 thread 負責輸出的 2x2：四個 Y、一組交錯的 UV。
// src 與輸出同尺寸時走逐像素讀取。不同時把來源鋪滿輸出（雙線性）。
// bgr != 0 代表通道 0 是藍（Vulkan B8G8R8A8）。
extern "C" __attribute__((global)) void bgra_to_nv12(
  viple_u64 surf,
  viple_u8 *y_plane,
  viple_u8 *uv_plane,
  int pitch,
  int width,
  int height,
  int src_width,
  int src_height,
  int bgr
) {
  int x = (int) viple_gx() * 2;
  int y = (int) viple_gy() * 2;
  if (x >= width || y >= height) {
    return;
  }
  if (src_width <= 0 || src_height <= 0) {
    src_width = width;
    src_height = height;
  }

  float r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
  if (src_width == width && src_height == height) {
    unsigned c00, c01, c02, c10, c11, c12, c20, c21, c22, c30, c31, c32;
    viple_load4(surf, x, y, c00, c01, c02);
    viple_load4(surf, x + 1, y, c10, c11, c12);
    viple_load4(surf, x, y + 1, c20, c21, c22);
    viple_load4(surf, x + 1, y + 1, c30, c31, c32);
    viple_rgb(c00, c01, c02, bgr, r0, g0, b0);
    viple_rgb(c10, c11, c12, bgr, r1, g1, b1);
    viple_rgb(c20, c21, c22, bgr, r2, g2, b2);
    viple_rgb(c30, c31, c32, bgr, r3, g3, b3);
  } else {
    float x_scale = (float) src_width / (float) width;
    float y_scale = (float) src_height / (float) height;
    float sx0 = ((float) x + 0.5f) * x_scale - 0.5f;
    float sy0 = ((float) y + 0.5f) * y_scale - 0.5f;
    float sx1 = ((float) (x + 1) + 0.5f) * x_scale - 0.5f;
    float sy1 = ((float) (y + 1) + 0.5f) * y_scale - 0.5f;
    viple_sample(surf, sx0, sy0, src_width, src_height, bgr, r0, g0, b0);
    viple_sample(surf, sx1, sy0, src_width, src_height, bgr, r1, g1, b1);
    viple_sample(surf, sx0, sy1, src_width, src_height, bgr, r2, g2, b2);
    viple_sample(surf, sx1, sy1, src_width, src_height, bgr, r3, g3, b3);
  }

  y_plane[y * pitch + x] = viple_sat8(viple_luma(r0, g0, b0));
  y_plane[y * pitch + x + 1] = viple_sat8(viple_luma(r1, g1, b1));
  y_plane[(y + 1) * pitch + x] = viple_sat8(viple_luma(r2, g2, b2));
  y_plane[(y + 1) * pitch + x + 1] = viple_sat8(viple_luma(r3, g3, b3));

  float r = (r0 + r1 + r2 + r3) * 0.25f;
  float g = (g0 + g1 + g2 + g3) * 0.25f;
  float b = (b0 + b1 + b2 + b3) * 0.25f;
  int uv_row = y / 2;
  uv_plane[uv_row * pitch + x] = viple_sat8(viple_cb(r, g, b));
  uv_plane[uv_row * pitch + x + 1] = viple_sat8(viple_cr(r, g, b));
}

// §VR-DUAL-EYE：跟 bgra_to_nv12 一樣，但只取來源橫向的一段 [src_x, src_x + src_width)（一張並排影像的其中一隻眼）。
// 高度是整張。另開一個入口而不是改參數，舊的呼叫端與舊的 PTX 不受影響。
extern "C" __attribute__((global)) void bgra_to_nv12_rect(
  viple_u64 surf,
  viple_u8 *y_plane,
  viple_u8 *uv_plane,
  int pitch,
  int width,
  int height,
  int src_x,
  int src_width,
  int src_height,
  int bgr
) {
  int x = (int) viple_gx() * 2;
  int y = (int) viple_gy() * 2;
  if (x >= width || y >= height) {
    return;
  }
  if (src_width <= 0 || src_height <= 0) {
    src_width = width;
    src_height = height;
  }

  float r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
  if (src_width == width && src_height == height) {
    unsigned c00, c01, c02, c10, c11, c12, c20, c21, c22, c30, c31, c32;
    viple_load4(surf, src_x + x, y, c00, c01, c02);
    viple_load4(surf, src_x + x + 1, y, c10, c11, c12);
    viple_load4(surf, src_x + x, y + 1, c20, c21, c22);
    viple_load4(surf, src_x + x + 1, y + 1, c30, c31, c32);
    viple_rgb(c00, c01, c02, bgr, r0, g0, b0);
    viple_rgb(c10, c11, c12, bgr, r1, g1, b1);
    viple_rgb(c20, c21, c22, bgr, r2, g2, b2);
    viple_rgb(c30, c31, c32, bgr, r3, g3, b3);
  } else {
    float x_scale = (float) src_width / (float) width;
    float y_scale = (float) src_height / (float) height;
    float sx0 = ((float) x + 0.5f) * x_scale - 0.5f;
    float sy0 = ((float) y + 0.5f) * y_scale - 0.5f;
    float sx1 = ((float) (x + 1) + 0.5f) * x_scale - 0.5f;
    float sy1 = ((float) (y + 1) + 0.5f) * y_scale - 0.5f;
    viple_sample(surf, sx0, sy0, src_width, src_height, bgr, r0, g0, b0, src_x);
    viple_sample(surf, sx1, sy0, src_width, src_height, bgr, r1, g1, b1, src_x);
    viple_sample(surf, sx0, sy1, src_width, src_height, bgr, r2, g2, b2, src_x);
    viple_sample(surf, sx1, sy1, src_width, src_height, bgr, r3, g3, b3, src_x);
  }

  y_plane[y * pitch + x] = viple_sat8(viple_luma(r0, g0, b0));
  y_plane[y * pitch + x + 1] = viple_sat8(viple_luma(r1, g1, b1));
  y_plane[(y + 1) * pitch + x] = viple_sat8(viple_luma(r2, g2, b2));
  y_plane[(y + 1) * pitch + x + 1] = viple_sat8(viple_luma(r3, g3, b3));

  float r = (r0 + r1 + r2 + r3) * 0.25f;
  float g = (g0 + g1 + g2 + g3) * 0.25f;
  float b = (b0 + b1 + b2 + b3) * 0.25f;
  int uv_row = y / 2;
  uv_plane[uv_row * pitch + x] = viple_sat8(viple_cb(r, g, b));
  uv_plane[uv_row * pitch + x + 1] = viple_sat8(viple_cr(r, g, b));
}
