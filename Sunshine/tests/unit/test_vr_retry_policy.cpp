/**
 * @file tests/unit/test_vr_retry_policy.cpp
 * @brief Test §VR-CAP-RETRY：一卡一眼開擷取失敗的重試退避，以及計畫內重建的立即重連次數。
 *        純邏輯，不碰 Vulkan／socket；Windows／Linux 都能編。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <cstdint>

// local imports
#include <tools/linux_vr/common/viple_vr_retry_policy.h>
#include <tools/linux_vr/dualgpu/viple_layer_ring_policy.h>

TEST(VrRetryPolicy, ExponentialBackoffDoublesAndCaps) {
  EXPECT_EQ(viple_vr::viple_retry_delay_ms(0, 250, 2000), 0u);
  EXPECT_EQ(viple_vr::viple_retry_delay_ms(1, 250, 2000), 250u);
  EXPECT_EQ(viple_vr::viple_retry_delay_ms(2, 250, 2000), 500u);
  EXPECT_EQ(viple_vr::viple_retry_delay_ms(3, 250, 2000), 1000u);
  EXPECT_EQ(viple_vr::viple_retry_delay_ms(4, 250, 2000), 2000u);
  EXPECT_EQ(viple_vr::viple_retry_delay_ms(5, 250, 2000), 2000u);
  EXPECT_EQ(viple_vr::viple_retry_delay_ms(50, 250, 2000), 2000u);
}

TEST(VrRetryPolicy, AttemptLimitCountsTheFirstTry) {
  EXPECT_TRUE(viple_vr::viple_retry_should_continue(0, 5));
  EXPECT_TRUE(viple_vr::viple_retry_should_continue(4, 5));
  EXPECT_FALSE(viple_vr::viple_retry_should_continue(5, 5));
  EXPECT_FALSE(viple_vr::viple_retry_should_continue(6, 5));
}

TEST(VrRetryPolicy, DualEncoderOpenUsesItsOwnLimits) {
  EXPECT_EQ(viple_vr::dual_capture_open_retry_delay_ms(1), viple_vr::kDualCaptureOpenInitialDelayMs);
  EXPECT_EQ(viple_vr::dual_capture_open_retry_delay_ms(2), 500u);
  EXPECT_EQ(viple_vr::dual_capture_open_retry_delay_ms(3), viple_vr::kDualCaptureOpenMaxDelayMs);
  EXPECT_TRUE(viple_vr::dual_capture_open_retry_should_continue(viple_vr::kDualCaptureOpenMaxAttempts - 1));
  EXPECT_FALSE(viple_vr::dual_capture_open_retry_should_continue(viple_vr::kDualCaptureOpenMaxAttempts));
}

TEST(VrRetryPolicy, EncoderRetryStaysUnderTwoSecondsBecauseTeardownWaitsForIt) {
  // 編碼器重試卡在編碼執行緒上，串流收場要等它：總等待不可超過 2 秒
  const uint64_t total = viple_vr::viple_retry_total_wait_ms(viple_vr::kDualCaptureOpenMaxAttempts, viple_vr::kDualCaptureOpenInitialDelayMs,
                                                            viple_vr::kDualCaptureOpenMaxDelayMs);
  EXPECT_EQ(total, 1750u);
  EXPECT_LE(total, 2000u);
}

TEST(VrRetryPolicy, CaptureSocketRetriesLongerThanTheEncoders) {
  EXPECT_GT(viple_vr::kDualCaptureSocketMaxAttempts, viple_vr::kDualCaptureOpenMaxAttempts);
  EXPECT_EQ(viple_vr::dual_capture_socket_retry_delay_ms(1), viple_vr::kDualCaptureSocketInitialDelayMs);
  EXPECT_EQ(viple_vr::dual_capture_socket_retry_delay_ms(10), viple_vr::kDualCaptureSocketMaxDelayMs);
  EXPECT_TRUE(viple_vr::dual_capture_socket_retry_should_continue(viple_vr::kDualCaptureSocketMaxAttempts - 1));
  EXPECT_FALSE(viple_vr::dual_capture_socket_retry_should_continue(viple_vr::kDualCaptureSocketMaxAttempts));
  EXPECT_EQ(viple_vr::viple_retry_total_wait_ms(viple_vr::kDualCaptureSocketMaxAttempts, viple_vr::kDualCaptureSocketInitialDelayMs,
                                                viple_vr::kDualCaptureSocketMaxDelayMs),
            5750u);
}

TEST(VrRetryPolicy, BothEyesGapSeparatesPlannedRebuildFromReconnect) {
  const viple_vr::EyeShape before {1234, 2160, 2160, 37};
  // 同一個程式換尺寸＝layer 計畫內重建擷取環
  EXPECT_EQ(viple_vr::classify_both_eyes_gap(before, {1234, 2030, 2030, 37}), viple_vr::BothEyesGap::RingRebuild);
  // 只換格式也算重建
  EXPECT_EQ(viple_vr::classify_both_eyes_gap(before, {1234, 2160, 2160, 44}), viple_vr::BothEyesGap::RingRebuild);
  // 同尺寸同格式＝斷了又連回來
  EXPECT_EQ(viple_vr::classify_both_eyes_gap(before, before), viple_vr::BothEyesGap::Reconnect);
  // 換程式優先於尺寸
  EXPECT_EQ(viple_vr::classify_both_eyes_gap(before, {999, 2030, 2030, 37}), viple_vr::BothEyesGap::NewProcess);
  EXPECT_STREQ(viple_vr::both_eyes_gap_name(viple_vr::BothEyesGap::RingRebuild), "planned ring rebuild");
  EXPECT_STREQ(viple_vr::both_eyes_gap_name(viple_vr::BothEyesGap::Reconnect), "reconnect");
}

TEST(VrRetryPolicy, LayerConnectReasonLabelsTheFirstConnection) {
  // 場次第一次連線不管預設的原因是什麼，都不是「重」連
  EXPECT_STREQ(mp_cap_connect_reason_name(MpCapResetKind::Disconnect, 0), "首次連線");
  EXPECT_STREQ(mp_cap_connect_reason_name(MpCapResetKind::PlannedRebuild, 0), "首次連線");
  EXPECT_STREQ(mp_cap_connect_reason_name(MpCapResetKind::PlannedRebuild, 3), "計畫內重建");
  EXPECT_STREQ(mp_cap_connect_reason_name(MpCapResetKind::Disconnect, 3), "斷線後重連");
}

TEST(VrRetryPolicy, PlannedRebuildReconnectsImmediatelyThenFallsBack) {
  // 計畫內重建：第一次連線（0 次失敗）與前 3 次失敗都不用等，讓 server 收完舊連線。
  for (uint32_t failed = 0; failed <= kMpPlannedRebuildImmediateRetries; failed++) {
    EXPECT_EQ(mp_reconnect_retry_delay_ns(MpCapResetKind::PlannedRebuild, failed), 0u) << "failed=" << failed;
  }
  EXPECT_EQ(mp_reconnect_retry_delay_ns(MpCapResetKind::PlannedRebuild, kMpPlannedRebuildImmediateRetries + 1), kMpCapReconnectDelayNs);

  // 真的斷線：連第一次都要等 0.5 秒，之後也是 0.5 秒（行為不變）。
  for (uint32_t failed = 0; failed <= 10; failed++) {
    EXPECT_EQ(mp_reconnect_retry_delay_ns(MpCapResetKind::Disconnect, failed), kMpCapReconnectDelayNs) << "failed=" << failed;
  }
}

TEST(VrRetryPolicy, ResetPolicyStillSeparatesPlannedRebuildFromDisconnect) {
  const MpCapResetPolicy disc = mp_cap_reset_policy(MpCapResetKind::Disconnect);
  EXPECT_EQ(disc.reconnect_delay_ns, kMpCapReconnectDelayNs);
  EXPECT_TRUE(disc.count_disconnect);

  const MpCapResetPolicy rebuild = mp_cap_reset_policy(MpCapResetKind::PlannedRebuild);
  EXPECT_EQ(rebuild.reconnect_delay_ns, 0u);
  EXPECT_FALSE(rebuild.count_disconnect);
}

TEST(VrRetryPolicy, RingOomNeedsToPersist) {  // §DUAL-BFAIL-RING（host 12-18 Hellsweeper：第一次配不到、1 秒後成功）
  constexpr uint64_t s = 1000000000ull;
  EXPECT_FALSE(ring_fail_is_fault(-2, 1, 0));  // 第一次
  EXPECT_FALSE(ring_fail_is_fault(-2, 4, 12 * s));  // 夠久但次數不夠
  EXPECT_FALSE(ring_fail_is_fault(-2, 9, 8 * s));  // 次數夠但不夠久
  EXPECT_TRUE(ring_fail_is_fault(-2, 11, 10 * s));
  EXPECT_TRUE(ring_fail_is_fault(-1, 11, 10 * s));
  EXPECT_TRUE(ring_fail_is_fault(-4, 1, 0));  // 裝置掉了：當場
  EXPECT_FALSE(ring_fail_is_fault(-3, 50, 60 * s));  // 其他錯誤不在這裡判

  // §DUAL-VRAM-RESERVE：還沒送過畫面時（遊戲載入中）放寬到 30 秒才算壞
  EXPECT_FALSE(ring_fail_is_fault(-2, 11, 29 * s, false));
  EXPECT_TRUE(ring_fail_is_fault(-2, 11, 30 * s, false));
  EXPECT_FALSE(ring_fail_is_fault(-2, 4, 30 * s, false));
  EXPECT_TRUE(ring_fail_is_fault(-4, 1, 0, false));
}
