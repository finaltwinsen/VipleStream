/**
 * @file tests/unit/test_keep_awake.cpp
 * @brief §MEDIA-AWAKE／§STREAM-AWAKE：Linux keep-awake 純邏輯（到期延後、失敗冷卻、斷線重取、釋放中續期）。
 */
#include "../tests_common.h"

#include <src/keep_awake_policy.h>

using namespace keep_awake_policy;

TEST(KeepAwakePolicy, FirstRequestAcquiresAndExtendsOnlyForward) {
  state_t st;
  const auto t0 = clock::now();

  EXPECT_EQ(st.next_action(t0), action_e::none);

  st.extend(t0, 10);
  EXPECT_EQ(st.next_action(t0), action_e::acquire);
  st.on_acquired();
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(1)), action_e::none);

  // 3 分鐘後再要 5 分鐘（到期為 t0+8m），不可縮短原本的 t0+10m
  st.extend(t0 + std::chrono::minutes(3), 5);
  EXPECT_EQ(st.until, t0 + std::chrono::minutes(10));

  // 8 分鐘後再要 5 分鐘（到期為 t0+13m），往後延
  st.extend(t0 + std::chrono::minutes(8), 5);
  EXPECT_EQ(st.until, t0 + std::chrono::minutes(13));
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(10)), action_e::none);
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(13)), action_e::release);
}

TEST(KeepAwakePolicy, NonPositiveMinutesClampedToOneMinute) {
  state_t st;
  const auto t0 = clock::now();

  st.extend(t0, 0);
  EXPECT_EQ(st.until, t0 + std::chrono::minutes(1));

  state_t st_neg;
  st_neg.extend(t0, -5);
  EXPECT_EQ(st_neg.until, t0 + std::chrono::minutes(1));
}

TEST(KeepAwakePolicy, FailureCooldownSuppressesRetryForTenMinutes) {
  state_t st;
  const auto t0 = clock::now();

  st.extend(t0, 20);
  ASSERT_EQ(st.next_action(t0), action_e::acquire);
  EXPECT_TRUE(st.on_acquire_failed(t0));

  // 1 分鐘、9 分 59 秒、剛好 10 分鐘都不重試
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(1)), action_e::none);
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(9) + std::chrono::seconds(59)), action_e::none);
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(10)), action_e::none);

  // 超過 10 分鐘後才重試；再次失敗時 warning 不再重複要求列印
  const auto retry_tp = t0 + std::chrono::minutes(10) + std::chrono::seconds(1);
  EXPECT_EQ(st.next_action(retry_tp), action_e::acquire);
  EXPECT_FALSE(st.on_acquire_failed(retry_tp));
}

TEST(KeepAwakePolicy, SuccessAfterCooldownClearsFailureState) {
  state_t st;
  const auto t0 = clock::now();

  st.extend(t0, 5);
  ASSERT_EQ(st.next_action(t0), action_e::acquire);
  EXPECT_TRUE(st.on_acquire_failed(t0));

  // 超過 10 分鐘重試並成功
  const auto t1 = t0 + std::chrono::minutes(11);
  st.extend(t1, 5);
  ASSERT_EQ(st.next_action(t1), action_e::acquire);
  st.on_acquired();
  EXPECT_FALSE(st.has_failed);

  // 正常到期釋放後，下一次請求可立即重新取得
  const auto t2 = t1 + std::chrono::minutes(5);
  ASSERT_EQ(st.next_action(t2), action_e::release);
  st.on_released();
  st.extend(t2 + std::chrono::seconds(1), 5);
  EXPECT_EQ(st.next_action(t2 + std::chrono::seconds(1)), action_e::acquire);
}

TEST(KeepAwakePolicy, ConnectionLostReacquiresImmediately) {
  state_t st;
  const auto t0 = clock::now();

  st.extend(t0, 10);
  ASSERT_EQ(st.next_action(t0), action_e::acquire);
  st.on_acquired();

  // 未到期時斷線：清掉 held 並立刻重取
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(2), true), action_e::acquire);
  EXPECT_FALSE(st.held);

  // 重新取得後，若已到期才斷線：不需再重取
  st.on_acquired();
  EXPECT_EQ(st.next_action(t0 + std::chrono::minutes(10), true), action_e::none);
  EXPECT_FALSE(st.held);
}

TEST(KeepAwakePolicy, RequestDuringReleaseReacquiresOnNextCycle) {
  state_t st;
  const auto t0 = clock::now();

  st.extend(t0, 5);
  ASSERT_EQ(st.next_action(t0), action_e::acquire);
  st.on_acquired();

  const auto expire_tp = t0 + std::chrono::minutes(5);
  ASSERT_EQ(st.next_action(expire_tp), action_e::release);

  // 釋放途中收到新請求，把 until 往後推
  st.extend(expire_tp + std::chrono::milliseconds(10), 5);
  st.on_released();
  EXPECT_EQ(st.until, expire_tp + std::chrono::milliseconds(10) + std::chrono::minutes(5));
  EXPECT_EQ(st.next_action(expire_tp + std::chrono::milliseconds(20)), action_e::acquire);
}
