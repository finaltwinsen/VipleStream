// Linux VR：Vulkan 匯出的 RGBA／BGRA surface → pitch-linear NV12。
// 建置機沒有 nvcc。clang -O2 -x cuda --cuda-device-only 只出 PTX，執行時 cuModuleLoadData。
// -O2 不能拿掉：沒開最佳化時 device 函式不會內聯，縮小 3840x1920 會從約 0.2 ms 變成約 8 ms。
// 不能 include CUDA 標頭。色彩矩陣是 BT.709。範圍：舊入口（bgra_to_nv12／bgra_to_nv12_rect）固定 limited
// （16..235／16..240）；§VR-COLOR-RANGE 的 _v2 入口多一個 full 參數，1＝full（0..255，跟 Windows host 的 VR 一樣
// 照 client 要求的 encoderCscMode），0＝limited。nvenc_cuda.cpp 依實際用到的入口寫 HEVC VUI 的範圍旗標。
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

// viple_luma／viple_cb／viple_cr／viple_sat8 與 CPU 單元測試共用（§VR-COLOR-RANGE）。
#include "vr_nv12_color.h"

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
// 所以夾邊不會讀到範圍外（另一隻眼）的像素。off_y：上緣（§VR-DUAL-TILES 的注視點裁切；其他時候是 0）。
__attribute__((device)) static inline void viple_sample(viple_u64 surf, float sx, float sy, int src_w, int src_h, int bgr, float &r, float &g, float &b, int off_x = 0, int off_y = 0) {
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
  viple_load4(surf, x0 + off_x, y0 + off_y, c00, c01, c02);
  viple_load4(surf, x1 + off_x, y0 + off_y, c10, c11, c12);
  viple_load4(surf, x0 + off_x, y1 + off_y, c20, c21, c22);
  viple_load4(surf, x1 + off_x, y1 + off_y, c30, c31, c32);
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
// src_x：只取來源橫向的一段 [src_x, src_x + src_width)（§VR-DUAL-EYE 一隻眼）；整張時是 0。高度是整張。
// full：見檔頭（§VR-COLOR-RANGE）。global 入口都只是轉呼叫這一個。
// §VR-DUAL-TILES：dst_y0＝寫到輸出的第幾列開始（只寫 [dst_y0, dst_y0 + height) 這幾列，必須是偶數）；src_y＝來源範圍的上緣。
// 其他入口兩個都是 0。
__attribute__((device)) static inline void viple_convert(
  viple_u64 surf,
  viple_u8 *y_plane,
  viple_u8 *uv_plane,
  int pitch,
  int width,
  int height,
  int src_x,
  int src_width,
  int src_height,
  int bgr,
  int full,
  int dst_y0 = 0,
  int src_y = 0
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
    viple_load4(surf, src_x + x, src_y + y, c00, c01, c02);
    viple_load4(surf, src_x + x + 1, src_y + y, c10, c11, c12);
    viple_load4(surf, src_x + x, src_y + y + 1, c20, c21, c22);
    viple_load4(surf, src_x + x + 1, src_y + y + 1, c30, c31, c32);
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
    viple_sample(surf, sx0, sy0, src_width, src_height, bgr, r0, g0, b0, src_x, src_y);
    viple_sample(surf, sx1, sy0, src_width, src_height, bgr, r1, g1, b1, src_x, src_y);
    viple_sample(surf, sx0, sy1, src_width, src_height, bgr, r2, g2, b2, src_x, src_y);
    viple_sample(surf, sx1, sy1, src_width, src_height, bgr, r3, g3, b3, src_x, src_y);
  }
  y += dst_y0;  // 以下的 y 是寫入輸出的列

  y_plane[y * pitch + x] = viple_sat8(viple_luma(r0, g0, b0, full));
  y_plane[y * pitch + x + 1] = viple_sat8(viple_luma(r1, g1, b1, full));
  y_plane[(y + 1) * pitch + x] = viple_sat8(viple_luma(r2, g2, b2, full));
  y_plane[(y + 1) * pitch + x + 1] = viple_sat8(viple_luma(r3, g3, b3, full));

  float r = (r0 + r1 + r2 + r3) * 0.25f;
  float g = (g0 + g1 + g2 + g3) * 0.25f;
  float b = (b0 + b1 + b2 + b3) * 0.25f;
  int uv_row = y / 2;
  uv_plane[uv_row * pitch + x] = viple_sat8(viple_cb(r, g, b, full));
  uv_plane[uv_row * pitch + x + 1] = viple_sat8(viple_cr(r, g, b, full));
}

// 舊入口：整張、固定 limited。參數順序不變（舊的呼叫端照用）。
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
  viple_convert(surf, y_plane, uv_plane, pitch, width, height, 0, src_width, src_height, bgr, 0);
}

// §VR-DUAL-EYE 舊入口：只取來源橫向的一段（一張並排影像的其中一隻眼）、固定 limited。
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
  viple_convert(surf, y_plane, uv_plane, pitch, width, height, src_x, src_width, src_height, bgr, 0);
}

// §VR-COLOR-RANGE：同 bgra_to_nv12，最後多一個 full。另開名字而不是改舊入口的參數：呼叫端找得到 _v2
// 才知道 PTX 會照 full 輸出，找不到（舊的 PTX）就退回 limited 並照實寫 VUI。
extern "C" __attribute__((global)) void bgra_to_nv12_v2(
  viple_u64 surf,
  viple_u8 *y_plane,
  viple_u8 *uv_plane,
  int pitch,
  int width,
  int height,
  int src_width,
  int src_height,
  int bgr,
  int full
) {
  viple_convert(surf, y_plane, uv_plane, pitch, width, height, 0, src_width, src_height, bgr, full);
}

// §VR-COLOR-RANGE：同 bgra_to_nv12_rect，最後多一個 full。
extern "C" __attribute__((global)) void bgra_to_nv12_rect_v2(
  viple_u64 surf,
  viple_u8 *y_plane,
  viple_u8 *uv_plane,
  int pitch,
  int width,
  int height,
  int src_x,
  int src_width,
  int src_height,
  int bgr,
  int full
) {
  viple_convert(surf, y_plane, uv_plane, pitch, width, height, src_x, src_width, src_height, bgr, full);
}

// §VR-DUAL-TILES：輸出的一段列 [dst_y0, dst_y0 + dst_h)（寬是整張輸出 width）＝來源範圍 (src_x, src_y, src_width, src_height) 鋪滿。
// 一卡一眼＋分塊時每張卡呼叫兩次：上半是整張算圖縮小（全視野）、下半是注視點的原生裁切（大小相同就逐像素讀）。
// §VR-SINGLE-TILES：單卡一張影像呼叫四次；右半欄由呼叫端把 y_plane、uv_plane 都往右移偶數個 byte、width 傳一塊的寬
// （nvenc_cuda.cpp 的 convert_slot_packed_tiles）。所以這裡只能用 width 當「這一塊」的寬，不能當整張輸出的寬。
extern "C" __attribute__((global)) void bgra_to_nv12_tile_v2(
  viple_u64 surf,
  viple_u8 *y_plane,
  viple_u8 *uv_plane,
  int pitch,
  int width,
  int dst_y0,
  int dst_h,
  int src_x,
  int src_y,
  int src_width,
  int src_height,
  int bgr,
  int full
) {
  viple_convert(surf, y_plane, uv_plane, pitch, width, dst_h, src_x, src_width, src_height, bgr, full, dst_y0, src_y);
}

// §VR-DUAL-MV（HS4）：雙顯卡的主機協力向量，每張卡在自己那一眼的 NV12 Y 上估。演算法在 vr_mv_est_core.h（與 CPU 單元測試共用）。
// 一張影像依序跑：mv_luma_v1（1/8 亮度）→ mv_down_v1（1/16）→ mv_search_v1 → mv_refine_v1 → mv_pack_v1（nvenc_cuda.cpp 的 motion_launch）。
#include "vr_mv_est_core.h"

extern "C" __attribute__((global)) void mv_luma_v1(const viple_u8 *y_plane, int pitch, float *l3, viple_mv_params_t p) {
  const int x = (int) viple_gx();
  const int y = (int) viple_gy();
  if (x < p.l3_w && y < p.l3_h) {
    l3[y * p.l3_w + x] = viple_mv_luma8(y_plane, pitch, x, y, p.full_range);
  }
}

extern "C" __attribute__((global)) void mv_down_v1(const float *l3, float *l4, viple_mv_params_t p) {
  const int x = (int) viple_gx();
  const int y = (int) viple_gy();
  if (x < p.l4_w && y < p.l4_h) {
    l4[y * p.l4_w + x] = viple_mv_down2(l3, p.l3_w, x, y);
  }
}

extern "C" __attribute__((global)) void mv_search_v1(const float *cur4, const float *prev4, viple_mv_flow_t *flow4, viple_mv_params_t p) {
  const int x = (int) viple_gx();
  const int y = (int) viple_gy();
  if (x < p.l4_w && y < p.l4_h) {
    flow4[y * p.l4_w + x] = viple_mv_search4(p, cur4, prev4, x, y);
  }
}

extern "C" __attribute__((global)) void mv_refine_v1(const float *cur3, const float *prev3, const viple_mv_flow_t *flow4, viple_mv_flow_t *flow3, viple_mv_params_t p) {
  const int x = (int) viple_gx();
  const int y = (int) viple_gy();
  if (x < p.l3_w && y < p.l3_h) {
    flow3[y * p.l3_w + x] = viple_mv_subcell(p, cur3, prev3, viple_mv_refine3(p, cur3, prev3, flow4, x, y), x, y);  // §VR-MV-PARALLAX
  }
}

extern "C" __attribute__((global)) void mv_pack_v1(const viple_mv_flow_t *flow3, const viple_mv_flow_t *flow4, viple_mv_cell_t *out, viple_mv_params_t p) {
  const int x = (int) viple_gx();
  const int y = (int) viple_gy();
  if (x < p.out_w && y < p.out_h) {
    out[y * p.out_w + x] = p.out_w == p.l3_w ? viple_mv_pack3(p, flow3, x, y) : viple_mv_pack4(p, flow3, flow4, x, y);
  }
}
