/**
 * @file tests/linux_vr/test_color_range.cpp
 * @brief §VR-COLOR-RANGE：PTX 用的 RGB → YCbCr（vr_nv12_color.h）對獨立的 BT.709 參考實作。
 *
 * 參考實作直接由 Kr＝0.2126、Kb＝0.0722（ITU-R BT.709／H.273 matrix 1）推，用 double；
 * 跟 header 裡的單精度係數比，差距不得超過 1（四捨五入的差）。
 */
#include "src/platform/linux/vr_nv12_color.h"

#include <gtest/gtest.h>

#include <cmath>

namespace {
  struct Ycc {
    int y;
    int cb;
    int cr;
  };

  int round_clamp(double v) {
    v = std::floor(v + 0.5);
    return v < 0 ? 0 : (v > 255 ? 255 : static_cast<int>(v));
  }

  Ycc reference(int r8, int g8, int b8, bool full) {
    const double kr = 0.2126, kb = 0.0722, kg = 1.0 - kr - kb;
    const double r = r8 / 255.0, g = g8 / 255.0, b = b8 / 255.0;
    const double y = kr * r + kg * g + kb * b;  // 0..1
    const double pb = (b - y) / (2.0 * (1.0 - kb));  // -0.5..0.5
    const double pr = (r - y) / (2.0 * (1.0 - kr));
    if (full) {
      return {round_clamp(255.0 * y), round_clamp(128.0 + 255.0 * pb), round_clamp(128.0 + 255.0 * pr)};
    }
    return {round_clamp(16.0 + 219.0 * y), round_clamp(128.0 + 224.0 * pb), round_clamp(128.0 + 224.0 * pr)};
  }

  Ycc shared(int r, int g, int b, bool full) {
    const float fr = static_cast<float>(r), fg = static_cast<float>(g), fb = static_cast<float>(b);
    const int f = full ? 1 : 0;
    return {viple_sat8(viple_luma(fr, fg, fb, f)), viple_sat8(viple_cb(fr, fg, fb, f)), viple_sat8(viple_cr(fr, fg, fb, f))};
  }

  void expect_close(int r, int g, int b, bool full) {
    const Ycc want = reference(r, g, b, full);
    const Ycc got = shared(r, g, b, full);
    EXPECT_LE(std::abs(got.y - want.y), 1) << "Y rgb=" << r << "," << g << "," << b << " full=" << full;
    EXPECT_LE(std::abs(got.cb - want.cb), 1) << "Cb rgb=" << r << "," << g << "," << b << " full=" << full;
    EXPECT_LE(std::abs(got.cr - want.cr), 1) << "Cr rgb=" << r << "," << g << "," << b << " full=" << full;
  }
}  // namespace

TEST(VrColorRange, GrayLevelsExact) {
  // 灰階：Cb／Cr 一律 128；full 時 Y＝輸入值，limited 時 Y＝16＋219×v/255
  const int levels[] = {0, 16, 128, 235, 255};
  const int limited_y[] = {16, 30, 126, 218, 235};
  for (int i = 0; i < 5; ++i) {
    const int v = levels[i];
    const Ycc full = shared(v, v, v, true);
    EXPECT_EQ(full.y, v) << v;
    EXPECT_EQ(full.cb, 128) << v;
    EXPECT_EQ(full.cr, 128) << v;
    const Ycc lim = shared(v, v, v, false);
    EXPECT_EQ(lim.y, limited_y[i]) << v;
    EXPECT_EQ(lim.cb, 128) << v;
    EXPECT_EQ(lim.cr, 128) << v;
  }
}

TEST(VrColorRange, BlackAndWhiteEndpoints) {
  // 回報的症狀：full 解讀 limited 黑（16）＝灰。full 輸出的黑一定是 0、白一定是 255
  EXPECT_EQ(shared(0, 0, 0, true).y, 0);
  EXPECT_EQ(shared(255, 255, 255, true).y, 255);
  EXPECT_EQ(shared(0, 0, 0, false).y, 16);
  EXPECT_EQ(shared(255, 255, 255, false).y, 235);
}

TEST(VrColorRange, PrimariesMatchReference) {
  const int values[] = {0, 16, 128, 235, 255};
  for (int full = 0; full < 2; ++full) {
    for (int r : values) {
      for (int g : values) {
        for (int b : values) {
          expect_close(r, g, b, full != 0);
        }
      }
    }
  }
  // 純色的色度端點：full 時 Cb(藍)＝255、Cr(紅)＝255；limited 時 240
  EXPECT_EQ(shared(0, 0, 255, true).cb, 255);
  EXPECT_EQ(shared(255, 0, 0, true).cr, 255);
  EXPECT_EQ(shared(0, 0, 255, false).cb, 240);
  EXPECT_EQ(shared(255, 0, 0, false).cr, 240);
}
