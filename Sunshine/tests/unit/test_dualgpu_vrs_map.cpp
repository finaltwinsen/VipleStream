/**
 * @file tests/unit/test_dualgpu_vrs_map.cpp
 * @brief 異色瞳不對稱：清晰區的中心要落在弱卡畫的那隻眼，並排時不可以碰到另一眼。
 */
#include "../tests_common.h"

#include "../../tools/linux_vr/dualgpu/viple_layer_vrs_map.h"

TEST(DualGpuVrsMap, WholeEyeIsCentred) {
  EXPECT_NEAR(vrsmap::radius(1000, 500, 2000, 1000, vrsmap::whole), 0.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(2000, 500, 2000, 1000, vrsmap::whole), 1.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(1000, 0, 2000, 1000, vrsmap::whole), 1.0f, 1e-5f);
}

TEST(DualGpuVrsMap, SideBySideUsesTheRightHalf) {
  EXPECT_NEAR(vrsmap::radius(3000, 1000, 4000, 2000, vrsmap::right_half), 0.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(4000, 1000, 4000, 2000, vrsmap::right_half), 1.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(2000, 1000, 4000, 2000, vrsmap::right_half), 1.0f, 1e-5f);  // 中線右側：右眼的左緣
  for (float x = 0; x < 2000; x += 50) {
    EXPECT_EQ(vrsmap::radius(x, 10, 4000, 2000, vrsmap::right_half), 0.0f) << x;  // 左眼維持 1x1
  }
}

TEST(DualGpuVrsMap, RightHalfMatchesASeparateEye) {
  for (float x = 5; x < 2000; x += 97) {
    for (float y = 5; y < 2000; y += 113) {
      EXPECT_NEAR(vrsmap::radius(2000 + x, y, 4000, 2000, vrsmap::right_half), vrsmap::radius(x, y, 2000, 2000, vrsmap::whole), 1e-4f);
    }
  }
}

TEST(DualGpuVrsMap, SampleCapOnlyLowers) {
  EXPECT_EQ(vrsmap::cap_samples(8, 4), 4u);
  EXPECT_EQ(vrsmap::cap_samples(4, 4), 4u);
  EXPECT_EQ(vrsmap::cap_samples(2, 4), 2u);
  EXPECT_EQ(vrsmap::cap_samples(1, 4), 1u);
  EXPECT_EQ(vrsmap::cap_samples(8, 0), 8u);
}

TEST(DualGpuVrsMap, CapSettingAcceptsOnlyTwoAndFour) {
  EXPECT_EQ(vrsmap::parse_cap("4"), 4u);
  EXPECT_EQ(vrsmap::parse_cap("2"), 2u);
  for (const char *v : {"", "0", "1", "8", "16", "off", "4x", "24"}) {
    EXPECT_EQ(vrsmap::parse_cap(v), 0u) << v;
  }
  EXPECT_EQ(vrsmap::parse_cap(nullptr), 0u);
}
