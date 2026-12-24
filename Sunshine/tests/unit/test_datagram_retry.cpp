/**
 * @file tests/unit/test_datagram_retry.cpp
 * @brief §Q-DGRAM-RETRY：datagram 送不出去時的重排上限與不可重排的情況（src/datagram_retry.h）。
 */
#include "../tests_common.h"

#include <src/datagram_retry.h>

namespace dr = datagram_retry;

TEST(DatagramRetry, RequeuesVideoAndAudioDatagramsUntilTheLimit) {
  EXPECT_TRUE(dr::should_requeue(false, false, false, 0));
  EXPECT_TRUE(dr::should_requeue(false, false, false, dr::k_max_requeue - 1));
  EXPECT_FALSE(dr::should_requeue(false, false, false, dr::k_max_requeue));
  EXPECT_FALSE(dr::should_requeue(false, false, false, dr::k_max_requeue + 1));
}

TEST(DatagramRetry, NeverRequeuesStreamsReinjectCopiesOrAFinalConnection) {
  EXPECT_FALSE(dr::should_requeue(true, false, false, 0));   // stream #0 走可靠佇列
  EXPECT_FALSE(dr::should_requeue(false, true, false, 0));   // reinject 重排會多送一份
  EXPECT_FALSE(dr::should_requeue(false, false, true, 0));   // 連線已關，重排只是拖著
}
