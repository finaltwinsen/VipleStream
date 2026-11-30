// Linux VR：Vulkan 匯出的 RGBA／BGRA surface → pitch-linear NV12。
// 建置機沒有 nvcc。clang -x cuda --cuda-device-only 只出 PTX，執行時 cuModuleLoadData。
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

// 每個 thread 負責 2x2 像素：四個 Y、一組交錯的 UV。bgr != 0 代表通道 0 是藍（Vulkan B8G8R8A8）。
extern "C" __attribute__((global)) void bgra_to_nv12(viple_u64 surf, viple_u8 *y_plane, viple_u8 *uv_plane, int pitch, int width, int height, int bgr) {
  int x = (int) viple_gx() * 2;
  int y = (int) viple_gy() * 2;
  if (x >= width || y >= height) {
    return;
  }

  unsigned c00, c01, c02, c10, c11, c12, c20, c21, c22, c30, c31, c32;
  viple_load4(surf, x, y, c00, c01, c02);
  viple_load4(surf, x + 1, y, c10, c11, c12);
  viple_load4(surf, x, y + 1, c20, c21, c22);
  viple_load4(surf, x + 1, y + 1, c30, c31, c32);

  float r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
  if (bgr) {
    b0 = (float) c00;
    g0 = (float) c01;
    r0 = (float) c02;
    b1 = (float) c10;
    g1 = (float) c11;
    r1 = (float) c12;
    b2 = (float) c20;
    g2 = (float) c21;
    r2 = (float) c22;
    b3 = (float) c30;
    g3 = (float) c31;
    r3 = (float) c32;
  } else {
    r0 = (float) c00;
    g0 = (float) c01;
    b0 = (float) c02;
    r1 = (float) c10;
    g1 = (float) c11;
    b1 = (float) c12;
    r2 = (float) c20;
    g2 = (float) c21;
    b2 = (float) c22;
    r3 = (float) c30;
    g3 = (float) c31;
    b3 = (float) c32;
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
