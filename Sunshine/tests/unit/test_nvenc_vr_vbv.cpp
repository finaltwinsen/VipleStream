/**
 * @file tests/unit/test_nvenc_vr_vbv.cpp
 * @brief §VR-AV1-IDR-QUALITY：VR＋AV1 的 VBV 大小（nvenc/nvenc_vr_vbv.h）
 */
#include "../tests_common.h"

#include <src/nvenc/nvenc_vr_vbv.h>

using nvenc::kVrAv1VbvFrames;
using nvenc::vbv_bits;
using nvenc::vbv_percentage_increase_for;

// VR＋AV1 固定 2 幀（不看設定檔的 nvenc_vbv_increase）；其他照設定
TEST(NvencVrVbv, PercentageIncrease) {
  EXPECT_EQ(kVrAv1VbvFrames, 2);
  EXPECT_EQ(vbv_percentage_increase_for(true, 0), 100);
  EXPECT_EQ(vbv_percentage_increase_for(true, 20), 100);
  EXPECT_EQ(vbv_percentage_increase_for(false, 20), 20);
  EXPECT_EQ(vbv_percentage_increase_for(false, 0), 0);
}

// 12-14 頭盔場次的數字：要求 75 Mbps → AV1 average 68.8 Mbps（×1000/1090），144 fps
TEST(NvencVrVbv, TwoFramesAtVrRate) {
  const uint32_t avg = static_cast<uint32_t>(75000000ull * 1000 / 1090);
  const uint32_t one = avg / 144;
  EXPECT_EQ(vbv_bits(avg, 144, 0), one);
  EXPECT_EQ(vbv_bits(avg, 144, vbv_percentage_increase_for(true, 0)), one * 2);
}

// 建立與中途改幀率共用同一條式子：半速（72 fps）時一樣是 2 幀（以 72 fps 的一幀算）
TEST(NvencVrVbv, FramerateChangeKeepsFrames) {
  const uint32_t avg = 60000000u;
  const int pct = vbv_percentage_increase_for(true, 0);
  EXPECT_EQ(vbv_bits(avg, 72, pct), (avg / 72) * 2);
  EXPECT_EQ(vbv_bits(avg, 144, pct), (avg / 144) * 2);
}

// 2D 的式子不變：average／fps＋百分比；fps ≤ 0 當 1
TEST(NvencVrVbv, LegacyFormula) {
  EXPECT_EQ(vbv_bits(60000000u, 60, 20), 1000000u + 200000u);
  EXPECT_EQ(vbv_bits(1000u, 0, 0), 1000u);
  EXPECT_EQ(vbv_bits(2000000000u, 1, 100), 4000000000u);  // 中間用 64 位元算，不溢位
}
