/**
 * @file tests/unit/test_vr_fovea_sane.cpp
 * @brief §VR-FOVEA-SANE-1214：三次曲線的中央密度上限（vr::fovea::sane_curve_pct）
 */
#include "../tests_common.h"

#include <src/vr/vr_fovea_profile.h>

using vr::fovea::render_width;
using vr::fovea::sane_curve_pct;

// 12-14 頭盔場次：串流每眼 2160、算圖 2160（100%）、client 要 200% → 不做（原本做 200%，邊緣只剩 50%）
TEST(VrFoveaSane, RenderEqualsStreamTurnsOff) {
  EXPECT_EQ(sane_curve_pct(2160, 2160, 200), 100);
  EXPECT_EQ(sane_curve_pct(2160, render_width(2160, 100, 0), 200), 100);
}

// 算圖比串流小（自動調降到 50～99%）更不該做
TEST(VrFoveaSane, RenderSmallerThanStreamTurnsOff) {
  EXPECT_EQ(sane_curve_pct(2160, 1728, 200), 100);
  EXPECT_EQ(sane_curve_pct(2160, render_width(2160, 50, 0), 250), 100);
}

// 算圖只大一點（不到 kMinDensity）也不做：中央幾乎沒有多的細節，邊緣卻會被壓
TEST(VrFoveaSane, BelowMinDensityTurnsOff) {
  EXPECT_EQ(sane_curve_pct(2000, 2160, 200), 100);  // 1.08 倍
}

// 算圖比串流大：中央最多到原生（算圖／串流），不超過 client 要求
TEST(VrFoveaSane, CappedAtRenderOverStream) {
  EXPECT_EQ(sane_curve_pct(1440, 2160, 200), 150);
  EXPECT_EQ(sane_curve_pct(1152, 2304, 200), 200);
  EXPECT_EQ(sane_curve_pct(1152, 2304, 150), 150);  // client 要求較小 → 照要求
  EXPECT_EQ(sane_curve_pct(1000, 3000, 250), 250);  // 上限 250
}

// client 沒要（≤100）或尺寸不合法 → 不做
TEST(VrFoveaSane, NoRequestOrBadInput) {
  EXPECT_EQ(sane_curve_pct(1440, 2160, 100), 100);
  EXPECT_EQ(sane_curve_pct(0, 2160, 200), 100);
  EXPECT_EQ(sane_curve_pct(1440, 0, 200), 100);
}

// 不變式：結果一定不超過要求、也不超過算圖／串流（四捨五入一點以內）
TEST(VrFoveaSane, NeverExceedsSourceOrRequest) {
  for (int eye = 1024; eye <= 2304; eye += 64) {
    for (int pct = 50; pct <= 250; pct += 10) {
      const int rw = render_width(eye, pct, 8192);
      for (int req = 100; req <= 250; req += 25) {
        const int s = sane_curve_pct(eye, rw, req);
        EXPECT_LE(s, std::max(req, 100));
        EXPECT_LE(s, std::max(100, rw * 100 / eye + 1));
        if (rw <= eye) {
          EXPECT_EQ(s, 100);
        }
      }
    }
  }
}
