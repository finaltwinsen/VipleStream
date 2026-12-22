/**
 * @file tests/unit/test_rollback_guard.cpp
 * @brief §T61：start() 回滾動作堆疊（src/rollback_guard.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_rollback_guard（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/rollback_guard.h>

#include <stdexcept>
#include <vector>

TEST(RollbackGuard, RunsInReverseOrderOnFailure) {
  std::vector<int> order;
  {
    rollback_guard::guard_t guard;
    guard.push([&order] { order.push_back(1); });
    guard.push([&order] { order.push_back(2); });
    guard.push([&order] { order.push_back(3); });
    EXPECT_EQ(guard.size(), 3u);
  }
  ASSERT_EQ(order.size(), 3u);
  EXPECT_EQ(order[0], 3);
  EXPECT_EQ(order[1], 2);
  EXPECT_EQ(order[2], 1);
}

TEST(RollbackGuard, DismissCancelsAllActions) {
  std::vector<int> order;
  {
    rollback_guard::guard_t guard;
    guard.push([&order] { order.push_back(1); });
    guard.push([&order] { order.push_back(2); });
    guard.dismiss();
    EXPECT_EQ(guard.size(), 0u);
  }
  EXPECT_TRUE(order.empty());
}

TEST(RollbackGuard, ExceptionsDoNotStopRemainingActionsOrEscape) {
  std::vector<int> order;
  {
    rollback_guard::guard_t guard;
    guard.push([] { throw std::runtime_error("nested"); });
    guard.push([&order] { order.push_back(2); });
    guard.push([] { throw 7; });
    guard.push([&order] { order.push_back(1); });
    EXPECT_NO_THROW(guard.run());
    EXPECT_EQ(guard.size(), 0u);
  }
  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], 1);
  EXPECT_EQ(order[1], 2);
}

TEST(RollbackGuard, RunTwiceDoesNotRepeatActions) {
  std::vector<int> order;
  rollback_guard::guard_t guard;
  guard.push([&order] { order.push_back(1); });
  guard.run();
  guard.run();
  ASSERT_EQ(order.size(), 1u);
  EXPECT_EQ(order[0], 1);
}
