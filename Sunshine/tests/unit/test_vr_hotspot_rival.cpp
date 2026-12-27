/**
 * @file tests/unit/test_vr_hotspot_rival.cpp
 * @brief §VR-HOTSPOT-OTHER-SSID：別人連「不同名稱」網路時的分類與接回判斷（純邏輯，不碰 Windows）。
 */
#include <gtest/gtest.h>

#include <src/platform/windows/vr_hotspot_rival_logic.h>

#include <cstdint>
#include <string>

using namespace hotspot_rival;

namespace {
  // 合成時刻（misc.cpp 的 now_ms 是 steady_clock 毫秒，測試裡只用相對差）
  constexpr std::int64_t kT0 = 100000;

  match_e classify_str(const std::string &want, const std::string &other) {
    return classify(want.data(), want.size(), reinterpret_cast<const unsigned char *>(other.data()), other.size());
  }
}  // namespace

TEST(VrHotspotRival, SameSsidIsYieldNotDifferent) {
  // 同名：misc.cpp 照舊更新 rival_last_ms，這裡只確認分類與 tracker 不被記成不同名
  EXPECT_EQ(classify_str("HeadsetHotspot", "HeadsetHotspot"), match_e::same);
  tracker_t tr;
  EXPECT_EQ(tr.plan(kT0 + 1000, kT0), plan_e::none);
}

TEST(VrHotspotRival, DifferentSsidFailureReconnectsImmediately) {
  EXPECT_EQ(classify_str("HeadsetHotspot", "SomeOtherNetwork"), match_e::different);
  tracker_t tr;
  const auto down = kT0 + 500;  // Steam 開始連（切掉我們）後約半秒觀察到斷線
  tr.on_event(event_e::start, kT0);
  // 還在連：先等它，不發我們的
  EXPECT_EQ(tr.plan(kT0 + 1999, down), plan_e::wait_other);
  // 約 2 秒後它自己失敗：立刻接回（不等安靜時間、不等 kDownRetry）
  tr.on_event(event_e::complete_fail, kT0 + 2000, 0x1234);
  EXPECT_EQ(tr.plan(kT0 + 2000, down), plan_e::reconnect_now);
  EXPECT_EQ(tr.fail_reason, 0x1234u);
  // 用掉這一次之後，同一次失敗不再觸發立刻接回，失敗回去走平常間隔
  tr.consume();
  EXPECT_EQ(tr.plan(kT0 + 2000, down), plan_e::none);
  EXPECT_EQ(tr.plan(kT0 + 7000, down), plan_e::none);
}

TEST(VrHotspotRival, DifferentSsidSuccessNeverReconnectsNow) {
  tracker_t tr;
  tr.on_event(event_e::start, kT0);
  tr.on_event(event_e::complete_ok, kT0 + 3000);
  // 別人用不同名稱成功連上（使用者自己的網路）：回 succeeded，由 misc.cpp 照舊退讓
  EXPECT_EQ(tr.plan(kT0 + 3000, kT0 + 500), plan_e::succeeded);
  EXPECT_EQ(tr.plan(kT0 + 60000, kT0 + 500), plan_e::succeeded);
}

TEST(VrHotspotRival, BlankSsidIsUnknownAsBefore) {
  // SSID 空白或長度 0、或這一輪還沒 arm（want 為空）：視為不知道，misc.cpp 照舊當退讓對象
  EXPECT_EQ(classify_str("HeadsetHotspot", ""), match_e::unknown);
  EXPECT_EQ(classify_str("", "SomeOtherNetwork"), match_e::unknown);
  EXPECT_EQ(classify_str("HeadsetHotspot", "HeadsetHotspotX"), match_e::different);  // 長度不同就是不同
  EXPECT_EQ(classify("HeadsetHotspot", 14, nullptr, 3), match_e::unknown);
}

TEST(VrHotspotRival, ConsecutiveDifferentAttemptsEachReconnectOnce) {
  tracker_t tr;
  for (int i = 0; i < 3; ++i) {
    const auto t = kT0 + i * 43000;  // 約每 43 秒一次
    const auto down = t + 500;
    tr.on_event(event_e::start, t);
    EXPECT_EQ(tr.plan(t + 1000, down), plan_e::wait_other);
    tr.on_event(event_e::attempt_fail, t + 2000, 0x2000);
    EXPECT_EQ(tr.plan(t + 2000, down), plan_e::reconnect_now);
    EXPECT_EQ(tr.attempts, i + 1);
    EXPECT_TRUE(tr.recent_start(down));
    tr.consume();
    EXPECT_EQ(tr.plan(t + 2000, down), plan_e::none);
  }
}

TEST(VrHotspotRival, NoEndNotificationTimesOutAfterMaxWait) {
  tracker_t tr;
  tr.on_event(event_e::start, kT0);
  const auto down = kT0 + 500;
  EXPECT_EQ(tr.plan(kT0 + kMaxWaitMs - 1, down), plan_e::wait_other);
  // 滿 4 秒沒有結束通知：不再等它
  EXPECT_EQ(tr.plan(kT0 + kMaxWaitMs, down), plan_e::reconnect_now);
  // 快速加入階段（還沒有斷線時刻）逾時同樣放行
  EXPECT_EQ(tr.plan(kT0 + kMaxWaitMs, 0), plan_e::reconnect_now);
}

TEST(VrHotspotRival, OldFailureBeforeThisDownDoesNotBypass) {
  tracker_t tr;
  tr.on_event(event_e::start, kT0);
  tr.on_event(event_e::complete_fail, kT0 + 2000, 1);
  // 很久以前失敗結束的舊紀錄，和這一次斷線對不上：不跳過平常間隔
  EXPECT_EQ(tr.plan(kT0 + 60000, kT0 + 60000), plan_e::none);
  // 還在連很久以前開始的那一次，逾時也不算這一場被切的關係
  tracker_t stale;
  stale.on_event(event_e::start, kT0);
  EXPECT_EQ(stale.plan(kT0 + 60000, kT0 + 60000), plan_e::none);
}

TEST(VrHotspotRival, FastJoinWaitThenProceed) {
  // 開場快速加入：只看到不同名的別人時，等待中不發我們的，結束後照沒有別人繼續
  tracker_t tr;
  tr.on_event(event_e::start, kT0);
  EXPECT_EQ(tr.plan(kT0 + 1000, 0), plan_e::wait_other);
  tr.on_event(event_e::attempt_fail, kT0 + 2000, 2);
  EXPECT_EQ(tr.plan(kT0 + 2000, 0), plan_e::reconnect_now);
}

TEST(VrHotspotRival, EndWithoutStartAndLogThrottle) {
  tracker_t tr;
  tr.on_event(event_e::complete_fail, kT0, 7);  // 開始通知漏掉時，結束本身也算一次
  EXPECT_EQ(tr.attempts, 1);
  EXPECT_EQ(tr.plan(kT0, kT0), plan_e::reconnect_now);

  EXPECT_TRUE(log_due(0, kT0));
  EXPECT_FALSE(log_due(kT0, kT0 + kLogGapMs - 1));
  EXPECT_TRUE(log_due(kT0, kT0 + kLogGapMs));
}
