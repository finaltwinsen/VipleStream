/**
 * @file tests/unit/test_vr_not_in_vr.cpp
 * @brief Test src/vr/vr_not_in_vr.h 的計時、重複通知上限、進 VR 後停用與換 pid 重置行為。
 */
// test imports
#include "../tests_common.h"

// local imports
#include <src/vr/vr_not_in_vr.h>

using namespace vr::not_in_vr;

namespace {
  // 門檻改了測試跟著走（2026-12-20：45 秒改 90 秒）
  constexpr int64_t D = k_first_delay_ms;
  constexpr int64_t R = k_repeat_interval_ms;
}  // namespace

TEST(VrNotInVr, NotifiesAfterFirstDelayThenEveryIntervalUpToThreeTimes) {
  tracker_t t;
  EXPECT_FALSE(t.tick(0, true, 100).notify);
  EXPECT_FALSE(t.tick(D - 1, true, 100).notify);

  auto r = t.tick(D, true, 100);
  EXPECT_TRUE(r.notify);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.open_s, D / 1000);

  EXPECT_FALSE(t.tick(D + R - 1, true, 100).notify);
  r = t.tick(D + R, true, 100);
  EXPECT_TRUE(r.notify);
  EXPECT_EQ(r.count, 2u);
  EXPECT_EQ(r.open_s, (D + R) / 1000);

  EXPECT_FALSE(t.tick(D + 2 * R - 1, true, 100).notify);
  r = t.tick(D + 2 * R, true, 100);
  EXPECT_TRUE(r.notify);
  EXPECT_EQ(r.count, 3u);
  EXPECT_EQ(r.open_s, (D + 2 * R) / 1000);

  EXPECT_FALSE(t.tick(D + 3 * R, true, 100).notify);
  EXPECT_FALSE(t.tick(D + 10 * R, true, 100).notify);
  EXPECT_EQ(t.notices_sent(), 3u);
}

TEST(VrNotInVr, FirstDelayOutlastsATitleScreen) {
  // 先顯示平面標題畫面、之後才進 VR 的遊戲（PixARK：視窗出現後 55～58 秒進 VR）不可以被提示
  EXPECT_GE(D, 75000);
  tracker_t t;
  EXPECT_FALSE(t.tick(0, true, 100).notify);
  for (int64_t ms = 1000; ms <= 58000; ms += 1000) {
    EXPECT_FALSE(t.tick(ms, true, 100).notify) << ms;
  }
  EXPECT_FALSE(t.tick(59000, false, 0).notify);
  EXPECT_TRUE(t.ever_in_vr());
}

TEST(VrNotInVr, ResetsAndDisablesOnceEnteredVr) {
  // 未通知前就進 VR：歸零且之後切回桌面也不提示
  {
    tracker_t t;
    EXPECT_FALSE(t.tick(0, true, 100).notify);
    EXPECT_FALSE(t.tick(20000, false, 0).notify);
    EXPECT_TRUE(t.ever_in_vr());
    EXPECT_EQ(t.tracked_pid(), 0u);
    EXPECT_EQ(t.notices_sent(), 0u);

    EXPECT_FALSE(t.tick(25000, true, 100).notify);
    EXPECT_FALSE(t.tick(25000 + D, true, 100).notify);
    EXPECT_FALSE(t.tick(25000 + D + 5 * R, true, 100).notify);
  }

  // 已通知 1 次後進 VR：計時與次數歸零，之後切回桌面很久也不再提示
  {
    tracker_t t;
    EXPECT_FALSE(t.tick(0, true, 100).notify);
    EXPECT_TRUE(t.tick(D, true, 100).notify);
    EXPECT_EQ(t.notices_sent(), 1u);

    EXPECT_FALSE(t.tick(D + 5000, false, 0).notify);
    EXPECT_TRUE(t.ever_in_vr());
    EXPECT_EQ(t.tracked_pid(), 0u);
    EXPECT_EQ(t.notices_sent(), 0u);

    EXPECT_FALSE(t.tick(D + 15000, true, 100).notify);
    EXPECT_FALSE(t.tick(D + 15000 + D + 5 * R, true, 100).notify);
  }
}

TEST(VrNotInVr, SomeoneElsesSceneDoesNotDisableTheSession) {
  // 場景程式是別的東西（上一款遊戲還在關、SteamVR Home、SteamVR 重啟後殘留的舊 pid）：呼叫端給「還沒進 VR」＋沒有視窗。
  // 這段時間不計時，但也不可以讓整場停用——舊場景清掉之後，這一款停在桌面照樣要提示
  tracker_t t;
  for (int64_t ms = 0; ms <= 14000; ms += 1000) {
    EXPECT_FALSE(t.tick(ms, true, 0).notify);
  }
  EXPECT_FALSE(t.ever_in_vr());
  EXPECT_FALSE(t.tick(15000, true, 100).notify);  // 舊場景清掉，這一款的視窗出現
  EXPECT_FALSE(t.tick(15000 + D - 1, true, 100).notify);
  const auto r = t.tick(15000 + D, true, 100);
  EXPECT_TRUE(r.notify);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.open_s, D / 1000);
}

TEST(VrNotInVr, PidChangeRestartsTimerAndKeepsSessionCap) {
  // 啟動器尚未通知就換成本體：從本體出現起重新計時
  {
    tracker_t t;
    EXPECT_FALSE(t.tick(0, true, 100).notify);
    EXPECT_FALSE(t.tick(30000, true, 200).notify);
    EXPECT_EQ(t.tracked_pid(), 200u);
    EXPECT_FALSE(t.tick(30000 + D - 1, true, 200).notify);

    const auto r = t.tick(30000 + D, true, 200);
    EXPECT_TRUE(r.notify);
    EXPECT_EQ(r.count, 1u);
    EXPECT_EQ(r.open_s, D / 1000);
  }

  // 啟動器通知過 1 次後換成本體：重新計時，且整場仍維持上限 3 次
  {
    tracker_t t;
    EXPECT_FALSE(t.tick(0, true, 100).notify);
    auto r = t.tick(D, true, 100);
    EXPECT_TRUE(r.notify);
    EXPECT_EQ(r.count, 1u);

    const int64_t t1 = D + 15000;  // 本體出現
    EXPECT_FALSE(t.tick(t1, true, 200).notify);
    EXPECT_FALSE(t.tick(t1 + D - 1, true, 200).notify);

    r = t.tick(t1 + D, true, 200);
    EXPECT_TRUE(r.notify);
    EXPECT_EQ(r.count, 2u);
    EXPECT_EQ(r.open_s, D / 1000);

    r = t.tick(t1 + D + R, true, 200);
    EXPECT_TRUE(r.notify);
    EXPECT_EQ(r.count, 3u);
    EXPECT_EQ(r.open_s, (D + R) / 1000);

    EXPECT_FALSE(t.tick(t1 + D + 2 * R, true, 200).notify);
  }
}

TEST(VrNotInVr, WindowDisappearanceRestartsTimerAndHandlesZeroOrBackwardTime) {
  tracker_t t;
  EXPECT_FALSE(t.tick(0, true, 0).notify);
  EXPECT_FALSE(t.tick(D + R, true, 0).notify);

  // 視窗消失後再出現：重新計時
  EXPECT_FALSE(t.tick(0, true, 100).notify);
  EXPECT_FALSE(t.tick(20000, true, 0).notify);
  EXPECT_EQ(t.tracked_pid(), 0u);
  EXPECT_FALSE(t.tick(25000, true, 100).notify);
  EXPECT_FALSE(t.tick(25000 + D - 1, true, 100).notify);
  const auto r = t.tick(25000 + D, true, 100);
  EXPECT_TRUE(r.notify);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.open_s, D / 1000);

  // 時間倒退不誤觸發通知
  tracker_t back;
  EXPECT_FALSE(back.tick(D + 5000, true, 100).notify);
  EXPECT_FALSE(back.tick(10000, true, 100).notify);
  EXPECT_FALSE(back.tick(D + 4999, true, 100).notify);
}

TEST(VrNotInVr, SceneGateAsksOncePerPidAndRechecksUnknownOnes) {
  scene_gate_t g;
  int asked = 0;
  scene_e answer = scene_e::steamvr;
  const auto classify = [&](uint32_t) {
    ++asked;
    return answer;
  };
  // 沒有場景程式：不問
  EXPECT_EQ(g.update(0, classify), scene_e::none);
  EXPECT_EQ(asked, 0);
  // SteamVR Home 整場佔著：只問一次
  for (int i = 0; i < 300; ++i) {
    EXPECT_EQ(g.update(500, classify), scene_e::steamvr);
  }
  EXPECT_EQ(asked, 1);
  // 換成這一場的遊戲：問一次，之後不再問
  answer = scene_e::ours;
  for (int i = 0; i < 300; ++i) {
    EXPECT_EQ(g.update(700, classify), scene_e::ours);
  }
  EXPECT_EQ(asked, 2);
  // 場景程式消失再出現同一個 pid：重問（pid 會被重用）
  EXPECT_EQ(g.update(0, classify), scene_e::none);
  answer = scene_e::other;
  EXPECT_EQ(g.update(700, classify), scene_e::other);
  EXPECT_EQ(asked, 3);
  // 認不出來的每 k_scene_recheck_ticks 拍重問一次，認出來就停
  for (uint32_t i = 1; i < k_scene_recheck_ticks; ++i) {
    EXPECT_EQ(g.update(700, classify), scene_e::other);
  }
  EXPECT_EQ(asked, 3);
  answer = scene_e::ours;
  EXPECT_EQ(g.update(700, classify), scene_e::ours);
  EXPECT_EQ(asked, 4);
  for (int i = 0; i < 100; ++i) {
    EXPECT_EQ(g.update(700, classify), scene_e::ours);
  }
  EXPECT_EQ(asked, 4);
}

TEST(VrNotInVr, SteamVrHomeHoldingTheSceneStillGetsTheNotice) {
  // SteamVR Home 預設開著：遊戲進 VR 之前場景程式一直是它。照「沒有場景程式」一樣計時，90 秒後要提示
  scene_gate_t g;
  tracker_t t;
  const auto home = [](uint32_t) {
    return scene_e::steamvr;
  };
  bool notified = false;
  for (int64_t ms = 0; ms <= D; ms += 1000) {
    const auto kind = g.update(500, home);
    const auto r = t.tick(ms, kind != scene_e::ours, kind == scene_e::other ? 0u : 100u);
    notified = notified || r.notify;
  }
  EXPECT_TRUE(notified);
  EXPECT_FALSE(t.ever_in_vr());
}

TEST(VrNotInVr, OldRunStillClosingIsNotThisSessionEnteringVr) {
  // 同一款剛結束又重開：前十幾秒場景程式是舊的那一個（game_closing＝true → 認不出來）。不可以因此整場停用；
  // 舊的關完、新的停在桌面 90 秒照樣提示
  scene_gate_t g;
  tracker_t t;
  bool closing = true;
  const auto classify = [&](uint32_t) {
    return closing ? scene_e::other : scene_e::ours;
  };
  int64_t ms = 0;
  for (; ms < 12000; ms += 1000) {
    const auto kind = g.update(900, classify);
    EXPECT_EQ(kind, scene_e::other);
    EXPECT_FALSE(t.tick(ms, kind != scene_e::ours, kind == scene_e::other ? 0u : 100u).notify);
  }
  EXPECT_FALSE(t.ever_in_vr());
  // 舊的關完：沒有場景程式，新的視窗開著沒進 VR
  closing = false;
  bool notified = false;
  const int64_t t0 = ms;
  for (; ms <= t0 + D + 1000; ms += 1000) {
    const auto kind = g.update(0, classify);
    notified = notified || t.tick(ms, kind != scene_e::ours, 100u).notify;
  }
  EXPECT_TRUE(notified);
  // 之後新的那一個真的進了 VR：整場停用
  const auto kind = g.update(901, classify);
  EXPECT_EQ(kind, scene_e::ours);
  EXPECT_FALSE(t.tick(ms, kind != scene_e::ours, 0u).notify);
  EXPECT_TRUE(t.ever_in_vr());
}
