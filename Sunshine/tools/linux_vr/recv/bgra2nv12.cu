// §LINUX-VR viple_vr_recv：RGBA／BGRA（Vulkan 匯出影像，以 CUDA surface 讀）→ NV12（pitch linear）。
// 建置機沒有 CUDA SDK／nvcc，所以用 clang 的 CUDA 前端只產生 PTX（-nocudainc -nocudalib），
// 執行時由驅動 cuModuleLoadData JIT。不能 include 任何 CUDA 標頭，surface 讀取用 inline PTX。
// 色彩：BT.709 limited range（與 Sunshine cuda.cu 的預設 VR 路徑同類）。
typedef unsigned long long u64;
typedef unsigned char u8;

#define G __attribute__((global))
#define D __attribute__((device)) static inline

D unsigned tidx() { return __nvvm_read_ptx_sreg_ctaid_x() * __nvvm_read_ptx_sreg_ntid_x() + __nvvm_read_ptx_sreg_tid_x(); }
D unsigned tidy() { return __nvvm_read_ptx_sreg_ctaid_y() * __nvvm_read_ptx_sreg_ntid_y() + __nvvm_read_ptx_sreg_tid_y(); }

// 回傳的 c0/c1/c2 是影像的第 0、1、2 個通道
D void ld(u64 surf, int x, int y, unsigned &c0, unsigned &c1, unsigned &c2) {
  unsigned a;
  asm volatile("suld.b.2d.v4.b8.clamp {%0,%1,%2,%3}, [%4, {%5,%6}];"
               : "=r"(c0), "=r"(c1), "=r"(c2), "=r"(a)
               : "l"(surf), "r"(x * 4), "r"(y));
}

D u8 yv(unsigned r, unsigned g, unsigned b) {
  float y = 16.f + (0.1826f * r + 0.6142f * g + 0.0620f * b);
  return (u8)(y + 0.5f);
}

// 每個 thread 處理 2x2 像素：寫 4 個 Y、1 組 UV。bgr≠0 表示來源是 B8G8R8A8（第 0 個通道是藍）。
extern "C" G void bgra_to_nv12(u64 surf, u8 *y_plane, u8 *uv_plane, int pitch, int w, int h, int bgr) {
  int x2 = (int)tidx(), y2 = (int)tidy();
  int x = x2 * 2, y = y2 * 2;
  if (x >= w || y >= h) return;

  unsigned r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
  if (bgr) {
    ld(surf, x, y, b0, g0, r0);
    ld(surf, x + 1, y, b1, g1, r1);
    ld(surf, x, y + 1, b2, g2, r2);
    ld(surf, x + 1, y + 1, b3, g3, r3);
  } else {
    ld(surf, x, y, r0, g0, b0);
    ld(surf, x + 1, y, r1, g1, b1);
    ld(surf, x, y + 1, r2, g2, b2);
    ld(surf, x + 1, y + 1, r3, g3, b3);
  }

  y_plane[y * pitch + x] = yv(r0, g0, b0);
  y_plane[y * pitch + x + 1] = yv(r1, g1, b1);
  y_plane[(y + 1) * pitch + x] = yv(r2, g2, b2);
  y_plane[(y + 1) * pitch + x + 1] = yv(r3, g3, b3);

  float r = (r0 + r1 + r2 + r3) * 0.25f, g = (g0 + g1 + g2 + g3) * 0.25f, b = (b0 + b1 + b2 + b3) * 0.25f;
  float u = 128.f + (-0.1006f * r - 0.3386f * g + 0.4392f * b);
  float v = 128.f + (0.4392f * r - 0.3989f * g - 0.0403f * b);
  uv_plane[y2 * pitch + x] = (u8)(u + 0.5f);
  uv_plane[y2 * pitch + x + 1] = (u8)(v + 0.5f);
}
