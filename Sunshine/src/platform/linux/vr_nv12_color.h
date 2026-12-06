/**
 * @file src/platform/linux/vr_nv12_color.h
 * @brief §VR-COLOR-RANGE：Linux VR 的 RGB → BT.709 YCbCr（limited／full）。
 *
 * vr_bgra_to_nv12.cu（clang -x cuda，device 端）與 tests/linux_vr/test_color_range.cpp（一般 C++，CPU 端）
 * 共用同一份公式，單元測試驗的就是 PTX 裡算的那一份。不可 include 任何標頭（PTX 是 -nocudainc 建的）。
 */
#pragma once

#if defined(__CUDA__)
  #define VIPLE_COLOR_FN __attribute__((device)) static inline
#else
  #define VIPLE_COLOR_FN static inline
#endif

// full != 0：Y 0..255、Cb／Cr 以 128 為中心滿幅；0：limited（Y 16..235、Cb／Cr 16..240）。r、g、b 是 0..255。
VIPLE_COLOR_FN float viple_luma(float r, float g, float b, int full) {
  const float y = 0.2126f * r + 0.7152f * g + 0.0722f * b;
  return full ? y : 16.f + (219.f / 255.f) * y;
}

VIPLE_COLOR_FN float viple_cb(float r, float g, float b, int full) {
  const float c = (-0.114572f) * r + (-0.385428f) * g + 0.5f * b;
  return 128.f + (full ? 1.f : (224.f / 255.f)) * c;
}

VIPLE_COLOR_FN float viple_cr(float r, float g, float b, int full) {
  const float c = 0.5f * r + (-0.454153f) * g + (-0.045847f) * b;
  return 128.f + (full ? 1.f : (224.f / 255.f)) * c;
}

VIPLE_COLOR_FN unsigned char viple_sat8(float value) {
  if (value < 0.f) {
    value = 0.f;
  }
  if (value > 255.f) {
    value = 255.f;
  }
  return (unsigned char) (value + 0.5f);
}

#undef VIPLE_COLOR_FN
