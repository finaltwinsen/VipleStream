// SPDX-License-Identifier: GPL-3.0-only
// §WC-READ：從顯示卡記憶體的映射（write-combined、CPU 不快取）讀資料。一般的 memcpy 每次載入都是一趟 PCIe 往返，
// 每秒只有幾十到一兩百 MB；MOVNTDQA 一次把整條 64 位元組讀進填充緩衝再分四次取，快好幾倍。
// 對一般可快取的記憶體也正確，只是沒有好處。純函式，不碰 Vulkan。
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
  #include <smmintrin.h>
#endif

namespace viple_dual_wc {
#if defined(__x86_64__)
  __attribute__((target("sse4.1"))) inline void read_stream(void *dst, const void *src, size_t n) {
    auto *d = static_cast<uint8_t *>(dst);
    auto *s = static_cast<const uint8_t *>(src);
    const size_t head = (16 - (reinterpret_cast<uintptr_t>(s) & 15)) & 15;
    if (head) {
      const size_t h = head < n ? head : n;
      std::memcpy(d, s, h);
      d += h, s += h, n -= h;
    }
    if (n >= 16) _mm_mfence();  // 填充緩衝可能還留著同一條的舊內容：之前的寫入要先看得到
    for (; n >= 64; n -= 64, s += 64, d += 64) {
      auto *p = reinterpret_cast<__m128i *>(const_cast<uint8_t *>(s));
      const __m128i a = _mm_stream_load_si128(p), b = _mm_stream_load_si128(p + 1), c = _mm_stream_load_si128(p + 2), e = _mm_stream_load_si128(p + 3);
      _mm_storeu_si128(reinterpret_cast<__m128i *>(d), a);
      _mm_storeu_si128(reinterpret_cast<__m128i *>(d + 16), b);
      _mm_storeu_si128(reinterpret_cast<__m128i *>(d + 32), c);
      _mm_storeu_si128(reinterpret_cast<__m128i *>(d + 48), e);
    }
    for (; n >= 16; n -= 16, s += 16, d += 16)
      _mm_storeu_si128(reinterpret_cast<__m128i *>(d), _mm_stream_load_si128(reinterpret_cast<__m128i *>(const_cast<uint8_t *>(s))));
    if (n) std::memcpy(d, s, n);
  }
  inline bool can_stream() {
    static const bool ok = __builtin_cpu_supports("sse4.1");
    return ok;
  }
#else
  inline void read_stream(void *dst, const void *src, size_t n) { std::memcpy(dst, src, n); }
  inline bool can_stream() { return false; }
#endif
  inline void read(void *dst, const void *src, size_t n) {
    if (can_stream()) read_stream(dst, src, n);
    else std::memcpy(dst, src, n);
  }
}  // namespace viple_dual_wc
