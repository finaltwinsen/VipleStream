/**
 * @file tests/unit/test_kwin_display_hz.cpp
 * @brief Test src/platform/linux/kwin_vdisplay_logic.h 的 display_hz（§FRUC-HOSTHZ：有／沒有顯示卡餘裕時的虛擬螢幕更新率）。
 */
#include <gtest/gtest.h>

#include <src/platform/linux/kwin_vdisplay_logic.h>

using kwin_vdisplay::logic::display_hz;

TEST(KwinDisplayHz, DoubleRateOnlyWithHeadroom) {
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, false, false), 60.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, false, true), 120.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 5994, true, false, true), 119.88);
  EXPECT_DOUBLE_EQ(display_hz(60, 5994, true, false, false), 59.94);
}

TEST(KwinDisplayHz, TripleAndNonFrucSessionsIgnoreHeadroom) {
  EXPECT_DOUBLE_EQ(display_hz(40, 0, true, false, true), 120.0);
  EXPECT_DOUBLE_EQ(display_hz(40, 0, true, false, false), 120.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, true, true), 180.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, true, false), 180.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, false, false, true), 60.0);
}
