/**
 * @file tests/unit/test_dualgpu_swap_eyes.cpp
 * @brief 強卡畫慣用眼：只有兩邊都確定才對調（執行環境的 views 與 layer 的標籤），只對調一邊、或一邊還沒確定都不對調。
 */
#include "../tests_common.h"

#include "../../tools/linux_vr/common/viple_swap_eyes.h"

TEST(DualGpuSwapEyes, SettingIsOnOnlyForOne) {
  EXPECT_EQ(vswap::parse("1"), vswap::decision_e::on);
  for (const char *v : {"", "0", "off", "on", "true", "10", " 1"}) {
    EXPECT_EQ(vswap::parse(v), vswap::decision_e::off) << v;
  }
  EXPECT_EQ(vswap::parse(nullptr), vswap::decision_e::off);
}

TEST(DualGpuSwapEyes, NeedsBothSidesConfirmed) {
  using vswap::decision_e;
  EXPECT_TRUE(vswap::enabled(vswap::decide(decision_e::on, decision_e::on)));
  // 反例：一邊確定要對調、另一邊沒確定（unknown：沒載入／舊版／場次未決定）→ 不對調
  EXPECT_FALSE(vswap::enabled(vswap::decide(decision_e::on, decision_e::unknown)));
  EXPECT_FALSE(vswap::enabled(vswap::decide(decision_e::unknown, decision_e::on)));
  EXPECT_EQ(vswap::decide(decision_e::on, decision_e::unknown), decision_e::unknown);
  EXPECT_EQ(vswap::decide(decision_e::unknown, decision_e::unknown), decision_e::unknown);
  // 反例：一邊確定不要 → 不管另一邊是什麼都不對調
  EXPECT_EQ(vswap::decide(decision_e::on, decision_e::off), decision_e::off);
  EXPECT_EQ(vswap::decide(decision_e::off, decision_e::on), decision_e::off);
  EXPECT_EQ(vswap::decide(decision_e::off, decision_e::unknown), decision_e::off);
  EXPECT_EQ(vswap::decide(decision_e::unknown, decision_e::off), decision_e::off);
  EXPECT_EQ(vswap::decide(decision_e::off, decision_e::off), decision_e::off);
}

TEST(DualGpuSwapEyes, LabelsFollowTheSwap) {
  // 不對調：第 0 眼是左眼、第 1 眼是右眼
  EXPECT_FALSE(vswap::user_right(0, false));
  EXPECT_TRUE(vswap::user_right(1, false));
  EXPECT_EQ(vswap::wire_index(0, false), 0);
  EXPECT_EQ(vswap::wire_index(1, false), 1);
  // 對調：第 0 眼（強卡畫的）變右眼、第 1 眼變左眼
  EXPECT_TRUE(vswap::user_right(0, true));
  EXPECT_FALSE(vswap::user_right(1, true));
  EXPECT_EQ(vswap::wire_index(0, true), 1);
  EXPECT_EQ(vswap::wire_index(1, true), 0);
  // 對調兩次回到原樣
  for (int e = 0; e < 2; e++) {
    EXPECT_EQ(vswap::wire_index(vswap::wire_index(e, true), true), e);
  }
}

TEST(DualGpuSwapEyes, SideBySideSegmentsSwap) {
  // 並排在同一張：每眼寬 1000、總寬 2000。不對調時第 0 眼在左段
  EXPECT_EQ(vswap::dst_seg(0, false, 1000).x, 0);
  EXPECT_EQ(vswap::dst_seg(1, false, 1000).x, 1000);
  // 對調：第 0 眼移到右段、第 1 眼移到左段，兩段仍互不重疊且蓋滿全寬
  const vswap::seg_t s0 = vswap::dst_seg(0, true, 1000), s1 = vswap::dst_seg(1, true, 1000);
  EXPECT_EQ(s0.x, 1000);
  EXPECT_EQ(s0.w, 1000);
  EXPECT_EQ(s1.x, 0);
  EXPECT_EQ(s1.w, 1000);
}

TEST(DualGpuSwapEyes, SegmentSwapExchangesXandW) {
  // 兩段寬度不一時也要整段對換（x 與 w 一起，不只是起點）
  vswap::seg_t left {0, 100}, right {120, 80};
  vswap::swap_segments(left, right, false);
  EXPECT_EQ(left.x, 0);
  EXPECT_EQ(left.w, 100);
  EXPECT_EQ(right.x, 120);
  EXPECT_EQ(right.w, 80);
  vswap::swap_segments(left, right, true);
  EXPECT_EQ(left.x, 120);
  EXPECT_EQ(left.w, 80);
  EXPECT_EQ(right.x, 0);
  EXPECT_EQ(right.w, 100);
  // 對調兩次回到原樣
  vswap::swap_segments(left, right, true);
  EXPECT_EQ(left.x, 0);
  EXPECT_EQ(left.w, 100);
  EXPECT_EQ(right.x, 120);
  EXPECT_EQ(right.w, 80);
}
