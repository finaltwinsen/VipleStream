/**
 * @file tests/unit/test_ctrl_bad_tag.cpp
 * @brief §CTRL-BADTAG-BUDGET：控制訊息解密驗證失敗的容忍額度（src/ctrl_bad_tag.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_ctrl_bad_tag（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/ctrl_bad_tag.h>

namespace bt = ctrl_bad_tag;
using namespace std::chrono_literals;

namespace {
  const bt::steady::time_point t0 = bt::steady::time_point {} + 100s;
}  // namespace

// 10 秒內第 1～9 則丟掉、第 10 則收場；log 在第 1 與第 5 則印
TEST(CtrlBadTag, DropsUntilTenthWithinWindow) {
  bt::budget_t b;
  for (std::size_t i = 1; i < bt::k_limit; ++i) {
    const auto r = b.record(t0 + std::chrono::milliseconds(i * 100));
    EXPECT_FALSE(r.stop);
    EXPECT_EQ(r.count, i);
    EXPECT_EQ(r.log, i == 1 || i == 5);
  }
  const auto r10 = b.record(t0 + 9s);
  EXPECT_TRUE(r10.stop);
  EXPECT_EQ(r10.count, bt::k_limit);
  EXPECT_FALSE(r10.log);
}

// 剛好 9.999 秒仍在視窗內，滿 10 秒才滑出
TEST(CtrlBadTag, WindowBoundaryExact) {
  bt::budget_t b;
  for (std::size_t i = 0; i < bt::k_limit - 1; ++i) {
    const auto r = b.record(t0);
    EXPECT_FALSE(r.stop);
  }
  const auto inside = b.record(t0 + 9999ms);
  EXPECT_TRUE(inside.stop);
  EXPECT_EQ(inside.count, bt::k_limit);

  bt::budget_t b2;
  for (std::size_t i = 0; i < bt::k_limit - 1; ++i) {
    EXPECT_FALSE(b2.record(t0).stop);
  }
  const auto expired = b2.record(t0 + 10s);
  EXPECT_FALSE(expired.stop);
  EXPECT_EQ(expired.count, 1u);
}

// 滑動視窗部分過期：舊的滑出後計數減少，新的累計滿 10 仍會收場
TEST(CtrlBadTag, SlidingWindowPartialExpiry) {
  bt::budget_t b;
  for (int i = 0; i < 5; ++i) {
    EXPECT_FALSE(b.record(t0).stop);
  }
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(b.record(t0 + 6s).stop);
  }
  // t0 + 10s：t0 的 5 則過期，剩 t0+6s 的 4 則；再加這一則為 5
  auto r = b.record(t0 + 10s);
  EXPECT_FALSE(r.stop);
  EXPECT_EQ(r.count, 5u);

  for (int i = 0; i < 4; ++i) {
    r = b.record(t0 + 11s);
    EXPECT_FALSE(r.stop);
    EXPECT_EQ(r.count, static_cast<std::size_t>(6 + i));
  }
  r = b.record(t0 + 11s);
  EXPECT_TRUE(r.stop);
  EXPECT_EQ(r.count, bt::k_limit);
}

// 慢速滴灌：每 2 秒 1 則，視窗內最多 5 則，不會收場；log 每 5 則印一次（第 1、5、10、15、20）
TEST(CtrlBadTag, SlowDripNeverStopsAndThrottlesLog) {
  bt::budget_t b;
  for (int i = 1; i <= 20; ++i) {
    const auto r = b.record(t0 + std::chrono::seconds(i * 2));
    EXPECT_FALSE(r.stop);
    EXPECT_LE(r.count, 5u);
    EXPECT_EQ(r.log, i == 1 || i % 5 == 0);
  }
}

// 時間倒退時不清除既有紀錄、也不會下溢或崩潰
TEST(CtrlBadTag, ClockRewindIsSafe) {
  bt::budget_t b;
  EXPECT_FALSE(b.record(t0 + 5s).stop);
  EXPECT_FALSE(b.record(t0 + 5s).stop);
  const auto r = b.record(t0 + 1s);
  EXPECT_FALSE(r.stop);
  EXPECT_EQ(r.count, 3u);
}
