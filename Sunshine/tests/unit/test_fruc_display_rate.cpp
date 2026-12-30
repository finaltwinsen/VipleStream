/**
 * @file tests/unit/test_fruc_display_rate.cpp
 * @brief Test src/fruc_display_rate.h（§FRUC-HOSTHZ：補幀場次的主機螢幕更新率）。
 */
#include "../tests_common.h"

#include <src/fruc_display_rate.h>

using fruc_display_rate::learn;
using fruc_display_rate::multiplier;
using fruc_display_rate::state_e;
using fruc_display_rate::usable;

TEST(FrucDisplayRate, DoubleSessionsNeedKnownHeadroom) {
  EXPECT_EQ(multiplier(60, true, false, true), 2);
  EXPECT_EQ(multiplier(59.94, true, false, true), 2);
  EXPECT_EQ(multiplier(60, true, false, false), 1);
}

TEST(FrucDisplayRate, TripleAndSlowSessionsKeepThreeTimes) {
  EXPECT_EQ(multiplier(60, true, true), 3);
  EXPECT_EQ(multiplier(40, true, false), 3);
  EXPECT_EQ(multiplier(30, true, false), 3);
}

TEST(FrucDisplayRate, PlainSessionsAreLeftAlone) {
  EXPECT_EQ(multiplier(60, false, false, true), 1);
  EXPECT_EQ(multiplier(120, false, true), 1);
  EXPECT_EQ(multiplier(0, true, false), 1);
}

TEST(FrucDisplayRate, LockedViewersMayDoubleWithoutInterpolation) {
  using fruc_display_rate::may_double;
  EXPECT_TRUE(may_double(60, false, false, true));
  EXPECT_FALSE(may_double(60, false, false, false));  // 觀看端沒鎖住更新率：不動
  EXPECT_FALSE(may_double(30, false, false, true));
  // 補幀的場次照原本的規則，不受觀看端影響
  EXPECT_TRUE(may_double(60, true, false, false));
  EXPECT_FALSE(may_double(60, true, true, true));
  EXPECT_FALSE(may_double(40, true, false, true));
}

TEST(FrucDisplayRate, DoubleNeedsAWholeMultiple) {
  EXPECT_TRUE(usable(120, 60, 2));
  EXPECT_TRUE(usable(119.88, 60, 2));
  EXPECT_TRUE(usable(240, 60, 2));
  EXPECT_FALSE(usable(144, 60, 2));
  EXPECT_FALSE(usable(75, 60, 2));
  EXPECT_FALSE(usable(60, 60, 2));
}

TEST(FrucDisplayRate, TripleOnlyNeedsToBeFastEnough) {
  EXPECT_TRUE(usable(144, 40, 3));
  EXPECT_FALSE(usable(100, 40, 3));
  EXPECT_FALSE(usable(120, 60, 1));
}

TEST(FrucDisplayRate, LearnsFromTheLoadOfTheLastSession) {
  // 前兩個視窗是啟動與載入，不算
  EXPECT_TRUE(learn(state_e::unknown, false, {99, 99, 30, 31, 32, 33}) == state_e::raise);
  EXPECT_TRUE(learn(state_e::unknown, false, {0, 0, 97, 98, 97, 98}) == state_e::unknown);
  // 太短的場次不下結論
  EXPECT_TRUE(learn(state_e::unknown, false, {30, 30, 30, 30, 30}) == state_e::unknown);
  EXPECT_TRUE(learn(state_e::raise, true, {}) == state_e::raise);
}

TEST(FrucDisplayRate, GivesUpWhenTwiceTheRateFillsTheCard) {
  EXPECT_TRUE(learn(state_e::raise, true, {50, 50, 96, 97, 97, 98}) == state_e::full);
  EXPECT_TRUE(learn(state_e::raise, true, {50, 50, 60, 70, 70, 75}) == state_e::raise);
  // 吃滿過的不再試，一倍時看起來有餘裕也一樣，不然每隔一場就變慢一次
  EXPECT_TRUE(learn(state_e::full, false, {30, 30, 60, 60, 60, 60}) == state_e::full);
  EXPECT_TRUE(learn(state_e::raise, false, {30, 30, 90, 90, 90, 90}) == state_e::unknown);
}
