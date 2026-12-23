/**
 * @file tests/unit/test_kwin_vdisplay_policy.cpp
 * @brief §LINUX-VDISP-FALLBACK：KWin 虛擬螢幕的建立逾時、重試、退回一般擷取的階梯與提早結束（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/platform/linux/kwin_vdisplay_policy.h>

using namespace kwin_vdisplay::policy;
using state_e = fallback_t::state_e;

// ---------------------------------------------------------------- 等 created 的上限

TEST(KwinVdispPolicy, CreateTimeoutKeepsTenSecondsWithoutSlowSamples) {
  EXPECT_EQ(create_timeout_ms(0, 0), 10'000);  // 沒有樣本
  EXPECT_EQ(create_timeout_ms(1'200, 0), 10'000);  // 整個建立流程 1.0–1.3 秒的機器（等 created 只會更短）
  EXPECT_EQ(create_timeout_ms(4'000, 0), 10'000);  // 4×2+2＝10
  EXPECT_EQ(create_timeout_ms(-5, 0), 10'000);  // 壞值當沒有
}

TEST(KwinVdispPolicy, CreateTimeoutWidensWithMeasuredSetupTime) {
  EXPECT_EQ(create_timeout_ms(4'300, 0), 10'600);
  EXPECT_EQ(create_timeout_ms(7'500, 0), 17'000);  // 等 created 如果要 7.5 秒（12-19 晚上整個流程是這個數字）：上限 17 秒，不再貼著 10 秒
  EXPECT_EQ(create_timeout_ms(11'500, 0), 25'000);
  EXPECT_EQ(create_timeout_ms(60'000, 0), 25'000);  // 封頂
}

TEST(KwinVdispPolicy, RetryWaitsLongerButIsCapped) {
  EXPECT_EQ(create_timeout_ms(0, 1), 20'000);
  EXPECT_EQ(create_timeout_ms(7'500, 1), 27'000);
  EXPECT_EQ(create_timeout_ms(11'500, 1), 30'000);
  EXPECT_EQ(create_timeout_ms(60'000, 5), 30'000);
  for (std::int64_t s : {0, 1'000, 5'000, 9'000, 20'000}) {
    EXPECT_GT(create_timeout_ms(s, 1), create_timeout_ms(s, 0)) << s;
  }
}

TEST(KwinVdispPolicy, HistoryKeepsLastEightAndReportsSlowest) {
  create_history_t h;
  EXPECT_EQ(h.slowest(), 0);
  h.add(1'000);
  h.add(7'500);
  h.add(4'200);
  EXPECT_EQ(h.count, 3u);
  EXPECT_EQ(h.slowest(), 7'500);
  // 再進 8 筆快的：7.5 秒那筆被擠掉，上限會回到 10 秒（機器恢復正常後自動收回）
  for (int i = 0; i < 8; ++i) {
    h.add(900 + i);
  }
  EXPECT_EQ(h.count, k_create_samples);
  EXPECT_EQ(h.slowest(), 907);
  EXPECT_EQ(create_timeout_ms(h.slowest(), 0), 10'000);
  h.add(-3);  // 壞值記成 0
  EXPECT_EQ(h.slowest(), 907);
}

TEST(KwinVdispPolicy, OnlyTimeoutIsRetriedAndOnlyOnce) {
  EXPECT_TRUE(should_retry_create(create_result_e::timeout, 1, false));
  EXPECT_FALSE(should_retry_create(create_result_e::timeout, 2, false));  // 已經試過兩次
  EXPECT_FALSE(should_retry_create(create_result_e::timeout, 1, true));  // server 停止中或 client 已斷
  for (auto r : {create_result_e::created, create_result_e::failed, create_result_e::closed, create_result_e::broken, create_result_e::aborted, create_result_e::other}) {
    EXPECT_FALSE(should_retry_create(r, 1, false)) << to_string(r);
  }
}

// ---------------------------------------------------------------- 退回階梯

TEST(KwinVdispPolicy, HoldLadderIs1_3_10Minutes) {
  EXPECT_EQ(fallback_hold_ms(0), 60'000);
  EXPECT_EQ(fallback_hold_ms(1), 60'000);
  EXPECT_EQ(fallback_hold_ms(2), 180'000);
  EXPECT_EQ(fallback_hold_ms(3), 600'000);
  EXPECT_EQ(fallback_hold_ms(50), 600'000);
}

TEST(KwinVdispPolicy, EarlyEndIntervalGrowsWithLevel) {
  EXPECT_EQ(early_end_min_ms(0), 20'000);
  EXPECT_EQ(early_end_min_ms(1), 20'000);
  EXPECT_EQ(early_end_min_ms(2), 40'000);
  EXPECT_EQ(early_end_min_ms(6), 120'000);
  EXPECT_EQ(early_end_min_ms(100), 120'000);
  // 提早結束的最短間隔一定比該級的退回時間短，否則提早結束沒有意義
  for (int l = 1; l <= 10; ++l) {
    EXPECT_LT(early_end_min_ms(l), fallback_hold_ms(l)) << l;
  }
}

TEST(KwinVdispPolicy, IdleUntilFirstFailure) {
  fallback_t f;
  EXPECT_FALSE(f.holding());
  EXPECT_EQ(f.poll(0, 0, 0), state_e::idle);
  EXPECT_EQ(f.poll(1'000'000, 5, 500), state_e::idle);  // 沒在退回時不管一般擷取的計數
}

TEST(KwinVdispPolicy, WorkingRegularCaptureServesTheWholeHold) {
  fallback_t f;
  EXPECT_EQ(f.on_failure(1'000, 100, 0), 60'000);
  EXPECT_EQ(f.level, 1);
  EXPECT_EQ(f.poll(1'000, 100, 0), state_e::holding);
  EXPECT_EQ(f.poll(31'000, 1'000, 0), state_e::holding);  // 一般擷取有畫面：照原訂時間
  EXPECT_EQ(f.poll(60'999, 1'900, 0), state_e::holding);
  EXPECT_EQ(f.poll(61'000, 1'900, 0), state_e::expired);
  EXPECT_EQ(f.poll(61'001, 1'900, 0), state_e::idle);  // expired 只回報一次
  EXPECT_EQ(f.level, 1);  // 時間到不歸零：下一次失敗退 3 分鐘
  EXPECT_EQ(f.early_ends, 0);
}

TEST(KwinVdispPolicy, DeadRegularCaptureEndsTheHoldEarly) {
  // 12-19 那一場：22:34:53 退回，之後每一張都匯入失敗、一張都沒成功
  fallback_t f;
  f.on_failure(0, 9, 0);
  EXPECT_EQ(f.poll(4'000, 9, 8), state_e::holding);  // 失敗夠多但才 4 秒：compositor 還沒忙完，不馬上再關一次實體螢幕
  EXPECT_EQ(f.poll(19'999, 9, 30), state_e::holding);
  EXPECT_EQ(f.poll(20'000, 9, 7), state_e::holding);  // 時間到了但失敗還不到 8 張
  EXPECT_EQ(f.poll(20'000, 9, 30), state_e::ended_early);
  EXPECT_FALSE(f.holding());
  EXPECT_EQ(f.poll(20'001, 9, 31), state_e::idle);
  EXPECT_EQ(f.early_ends, 1);
  EXPECT_EQ(f.level, 1);  // 提早結束不歸零
}

TEST(KwinVdispPolicy, OneGoodFrameCancelsEarlyEnd) {
  // 遲滯：退回開始之後只要匯入成功過一張，就照原訂時間，不會因為後面又失敗而來回切
  fallback_t f;
  f.on_failure(0, 0, 0);
  EXPECT_EQ(f.poll(30'000, 1, 500), state_e::holding);
  EXPECT_EQ(f.poll(59'999, 1, 5'000), state_e::holding);
  EXPECT_EQ(f.poll(60'000, 1, 5'000), state_e::expired);
}

TEST(KwinVdispPolicy, CountsBeforeTheFallbackAreIgnored) {
  // 累計值在退回之前就有很多失敗（例如上一次退回留下的）：只看這一次退回之後的增加量
  fallback_t f;
  f.on_failure(0, 1'000, 43);
  EXPECT_EQ(f.fail_since(43), 0u);
  EXPECT_EQ(f.poll(30'000, 1'000, 43), state_e::holding);
  EXPECT_EQ(f.poll(30'000, 1'000, 50), state_e::holding);  // 只多 7 張
  EXPECT_EQ(f.poll(30'000, 1'000, 51), state_e::ended_early);
}

TEST(KwinVdispPolicy, RepeatedFailuresClimbTheLadderAndSpaceOutRetries) {
  // 虛擬螢幕一直建不起來、一般擷取也沒有畫面：每次再試的間隔 20 → 40 → 60 秒，不會連續關實體螢幕
  fallback_t f;
  std::int64_t now = 0;
  const std::int64_t expect_hold[] = {60'000, 180'000, 600'000, 600'000};
  const std::int64_t expect_gap[] = {20'000, 40'000, 60'000, 80'000};
  std::uint64_t fail = 0;
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(f.on_failure(now, 0, fail), expect_hold[i]) << i;
    fail += 100;
    EXPECT_EQ(f.poll(now + expect_gap[i] - 1, 0, fail), state_e::holding) << i;
    EXPECT_EQ(f.poll(now + expect_gap[i], 0, fail), state_e::ended_early) << i;
    now += expect_gap[i];
  }
  EXPECT_EQ(f.level, 4);
  EXPECT_EQ(f.early_ends, 4);
}

TEST(KwinVdispPolicy, SuccessResetsTheLadder) {
  fallback_t f;
  f.on_failure(0, 0, 0);
  f.on_failure(100'000, 0, 0);
  EXPECT_EQ(f.level, 2);
  f.on_success();
  EXPECT_EQ(f.level, 0);
  EXPECT_FALSE(f.holding());
  EXPECT_EQ(f.poll(100'001, 0, 999), state_e::idle);
  EXPECT_EQ(f.on_failure(200'000, 0, 999), 60'000);  // 又從 1 分鐘起算
}

TEST(KwinVdispPolicy, SuccessDuringHoldEndsIt) {
  // 探測接上已存在的虛擬螢幕之類：成功就是成功
  fallback_t f;
  f.on_failure(0, 0, 0);
  ASSERT_TRUE(f.holding());
  f.on_success();
  EXPECT_EQ(f.poll(1, 0, 0), state_e::idle);
}

// ---------------------------------------------------------------- 換模式不重建（§KWIN-MODE-INPLACE）

TEST(KwinVdispPolicy, InPlaceSwitchStopsAfterAClearRefusal) {
  for (const auto r : {create_result_e::failed, create_result_e::closed}) {
    inplace_t s;
    ASSERT_TRUE(s.allowed());
    s.on_open(r);
    EXPECT_FALSE(s.allowed()) << to_string(r);
    s.on_open(create_result_e::created);
    EXPECT_FALSE(s.allowed()) << to_string(r);  // 停用後不會自己恢復
  }
}

TEST(KwinVdispPolicy, InPlaceSwitchToleratesOneSilentAttempt) {
  inplace_t s;
  s.on_open(create_result_e::timeout);
  EXPECT_TRUE(s.allowed());  // KWin 可能只是剛好在忙
  s.on_open(create_result_e::created);
  s.on_open(create_result_e::other);
  EXPECT_TRUE(s.allowed());  // 中間成功過，重新數
  s.on_open(create_result_e::timeout);
  EXPECT_FALSE(s.allowed());
}

TEST(KwinVdispPolicy, InPlaceSwitchIgnoresShutdownAndLostConnection) {
  inplace_t s;
  for (int i = 0; i < 5; ++i) {
    s.on_open(create_result_e::aborted);
    s.on_open(create_result_e::broken);
  }
  EXPECT_TRUE(s.allowed());
  s.on_capture_failed();
  EXPECT_FALSE(s.allowed());
}

TEST(KwinVdispPolicy, InPlaceSwitchNeedsAnIdleLiveDisplay) {
  inplace_t s;
  EXPECT_TRUE(can_switch_in_place(true, 0, s));
  EXPECT_FALSE(can_switch_in_place(true, 1, s));  // 還有別的擷取者
  EXPECT_FALSE(can_switch_in_place(false, 0, s));
  s.on_capture_failed();
  EXPECT_FALSE(can_switch_in_place(true, 0, s));
}

TEST(KwinVdispPolicy, OnlyTheInPlaceStreamIsGivenUpForMissingFrames) {
  EXPECT_FALSE(first_frame_overdue(true, false, 4'999));
  EXPECT_TRUE(first_frame_overdue(true, false, 5'000));
  EXPECT_FALSE(first_frame_overdue(true, true, 60'000));
  EXPECT_FALSE(first_frame_overdue(false, false, 60'000));  // 一般建立的那條照舊一直等
}
