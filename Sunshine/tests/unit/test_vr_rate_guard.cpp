/**
 * @file tests/unit/test_vr_rate_guard.cpp
 * @brief §VR-RATE-AUTO 單元測試：重啟遊戲／等待畫面／無擷取來源期間擋下自動降半速，以及退回重啟後回全速的純邏輯。
 */
#include "../tests_common.h"

#include <cstring>

#include <src/vr/vr_rate_guard.h>
#include <src/vr/vr_session.h>

namespace {
  using namespace vr::rate_guard;

  auto_down_ctx_t normal_ctx() {
    auto_down_ctx_t c;
    c.pcvr = true;
    c.bench = false;
    c.orch_active = true;
    c.relaunching = false;
    c.capture = capture_state_e::live;
    return c;
  }
}  // namespace

TEST(VrRateGuard, BlocksAutoDownDuringRelaunchAndWaiting) {
  auto c = normal_ctx();
  EXPECT_EQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), nullptr);

  c.capture = capture_state_e::unknown;
  EXPECT_EQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), nullptr);

  c = normal_ctx();
  c.relaunching = true;
  EXPECT_STREQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), "compat-relaunch");

  c = normal_ctx();
  c.orch_active = false;
  EXPECT_STREQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), "orchestrator-not-active");

  c = normal_ctx();
  c.capture = capture_state_e::pattern;
  EXPECT_STREQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), "waiting-pattern");

  c = normal_ctx();
  c.capture = capture_state_e::hold;
  EXPECT_STREQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), "capture-hold");

  c = normal_ctx();
  c.capture = capture_state_e::no_source;
  EXPECT_STREQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), "no-capture-source");
}

TEST(VrRateGuard, AllowsManualUpAndNonPcvr) {
  auto c = normal_ctx();
  c.relaunching = true;
  c.orch_active = false;
  c.capture = capture_state_e::pattern;

  EXPECT_EQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_MANUAL, 2, c), nullptr);
  EXPECT_EQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_UP, 1, c), nullptr);
  EXPECT_EQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 1, c), nullptr);

  c.pcvr = false;
  EXPECT_EQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), nullptr);

  c.pcvr = true;
  c.bench = true;
  EXPECT_EQ(ignore_auto_down_reason(VIPLE_VR_RATE_REASON_AUTO_DOWN, 2, c), nullptr);
}

TEST(VrRateGuard, ResetAfterRelaunchOnlyForAutoHalf) {
  EXPECT_TRUE(should_reset_after_relaunch(2, VIPLE_VR_RATE_REASON_AUTO_DOWN));
  EXPECT_FALSE(should_reset_after_relaunch(2, VIPLE_VR_RATE_REASON_MANUAL));
  EXPECT_FALSE(should_reset_after_relaunch(2, VIPLE_VR_RATE_REASON_AUTO_UP));
  EXPECT_FALSE(should_reset_after_relaunch(1, VIPLE_VR_RATE_REASON_AUTO_DOWN));
}

TEST(VrRateGuard, SessionTracksRateReason) {
  vr::session_state_t s {vr::negotiated_t {}, nullptr, 0};
  int applied = 0;

  s.request_rate(2, 7, VIPLE_VR_RATE_REASON_AUTO_DOWN);
  (void) s.rate_skip_image(100, applied);
  EXPECT_EQ(applied, 2);
  EXPECT_EQ(s.rate_div(), 2);
  EXPECT_EQ(s.rate_reason(), VIPLE_VR_RATE_REASON_AUTO_DOWN);

  s.request_rate(2, 8, VIPLE_VR_RATE_REASON_MANUAL);
  (void) s.rate_skip_image(101, applied);
  EXPECT_EQ(s.rate_reason(), VIPLE_VR_RATE_REASON_MANUAL);
  EXPECT_FALSE(should_reset_after_relaunch(s.rate_div(), s.rate_reason()));

  // 被擋下的要求只回覆、不改分頻也不改原因
  s.ack_rate_unchanged(9);
  EXPECT_EQ(s.rate_div(), 2);
  EXPECT_EQ(s.rate_reason(), VIPLE_VR_RATE_REASON_MANUAL);
}
