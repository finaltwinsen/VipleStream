// SPDX-License-Identifier: GPL-3.0-only
// 讀擷取影像左上角條碼。建置機沒有 CUDA SDK，用 clang 只出 PTX。不能 include CUDA 標頭。
typedef unsigned long long u64;
typedef unsigned int u32;

#define G __attribute__((global))
#define D __attribute__((device)) static inline

D u32 tidx() { return __nvvm_read_ptx_sreg_ctaid_x() * __nvvm_read_ptx_sreg_ntid_x() + __nvvm_read_ptx_sreg_tid_x(); }

D void ld(u64 surf, int x, int y, u32 &c0) {
  u32 c1, c2, a;
  asm volatile("suld.b.2d.v4.b8.clamp {%0,%1,%2,%3}, [%4, {%5,%6}];"
               : "=r"(c0), "=r"(c1), "=r"(c2), "=r"(a)
               : "l"(surf), "r"(x * 4), "r"(y));
}

// origin_x：這一眼在整張影像裡的左緣（SBS 右眼 = eye_width，單眼 = 0）。
// 64 個 bit，每個 8px，採區塊中心。左邊是 bit 63。
extern "C" G void read_barcode(u64 surf, u64 *out, int origin_x) {
  if (tidx() != 0) return;
  u64 code = 0;
  for (int i = 0; i < 64; ++i) {
    u32 c0;
    ld(surf, origin_x + i * 8 + 4, 4, c0);
    if (c0 > 128u) code |= 1ull << (63 - i);
  }
  *out = code;
}
