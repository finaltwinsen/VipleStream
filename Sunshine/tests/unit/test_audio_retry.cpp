/**
 * @file tests/unit/test_audio_retry.cpp
 * @brief LD-016：音訊擷取初始化重試的節奏與 log 節流。
 */
#include "../tests_common.h"

#include <src/audio_retry.h>

using namespace std::chrono_literals;

TEST(AudioRetry, BackoffSteps) {
  EXPECT_EQ(audio_retry::delay_after(0), 1000ms);
  EXPECT_EQ(audio_retry::delay_after(1), 2000ms);
  EXPECT_EQ(audio_retry::delay_after(2), 5000ms);
  EXPECT_EQ(audio_retry::delay_after(3), 10000ms);
  EXPECT_EQ(audio_retry::delay_after(500), 10000ms);  // 上限 10 秒
  EXPECT_EQ(audio_retry::delay_after(-1), 10000ms);
}

TEST(AudioRetry, StateLogsOnlyOnChange) {
  audio_retry::state_t s;
  EXPECT_FALSE(s.recovered());
  EXPECT_TRUE(s.note_failure("no-audio-control"));  // 第一次一定印
  EXPECT_EQ(s.next_delay(), 1000ms);
  EXPECT_FALSE(s.note_failure("no-audio-control"));  // 同一個原因不再印
  EXPECT_EQ(s.next_delay(), 2000ms);
  EXPECT_TRUE(s.note_failure("microphone"));  // 原因變了
  EXPECT_EQ(s.next_delay(), 5000ms);
  for (int i = 0; i < 100; ++i) {
    EXPECT_FALSE(s.note_failure("microphone"));
  }
  EXPECT_EQ(s.next_delay(), 10000ms);
  EXPECT_EQ(s.failures, 103);
  EXPECT_TRUE(s.recovered());
}

TEST(AudioRetry, TotalWaitWithinFirstMinute) {
  // 開機後端點約 40 秒才出現：重試間隔加總，前 60 秒內至少要試 8 次（1+2+5+10×5=58）
  audio_retry::state_t s;
  std::chrono::milliseconds total {0};
  int tries = 0;
  while (total < 60000ms) {
    s.note_failure("x");
    total += s.next_delay();
    ++tries;
  }
  EXPECT_GE(tries, 8);
}
