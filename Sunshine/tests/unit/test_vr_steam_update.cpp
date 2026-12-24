/**
 * @file tests/unit/test_vr_steam_update.cpp
 * @brief §VR-UPDATE-WAIT：用真實的 content_log（Linux 主機，剛開機就開桌球）驗證「等更新完再開」。
 */
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <utility>
#include <vector>

#include "src/vr/vr_steam_update.h"

using namespace vr::steam_update;

namespace {
  constexpr uint32_t k_app = 488310;

  // 第一欄＝那一天 18:46 的第幾秒。LaunchApp 在第 14 秒失敗
  const std::vector<std::pair<int, std::string>> k_real {
    {9, "[2026-12-24 18:46:09] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,"},
    {9, "[2026-12-24 18:46:09] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,"},
    {9, "[2026-12-24 18:46:09] AppID 488310 App update changed : Running Update,Reconfiguring,"},
    {11, "[2026-12-24 18:46:11] AppID 488310 update started : download 0/37435328, store 0/0, reuse 0/3150137666, delta 0/151819697, stage 0/3853042478 "},
    {11, "[2026-12-24 18:46:11] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,Update Started,"},
    {12, "[2026-12-24 18:46:12] AppID 488310 update canceled : Shader Priority (Suspended)"},
    {12, "[2026-12-24 18:46:12] AppID 488310 App update changed : None"},
    {12, "[2026-12-24 18:46:12] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Started, (Suspended)"},
    {12, "[2026-12-24 18:46:12] AppID 488310 scheduler finished : staying in schedule (result Suspended, state 0x40e) "},
    {12, "[2026-12-24 18:46:12] AppID 1282100 state changed : Fully Installed,"},
    {12, "[2026-12-24 18:46:12] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,Update Started,"},
    {14, "[2026-12-24 18:46:14] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Started,"},
    {14, "[2026-12-24 18:46:14] AppID 488310 scheduler finished : staying in schedule (result No Error, state 0x40e) "},
    {14, "[2026-12-24 18:46:14] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,Update Started,"},
    {56, "[2026-12-24 18:46:56] AppID 488310 App update changed : Running Update,Committing,"},
    {57, "[2026-12-24 18:46:57] AppID 488310 state changed : Fully Installed,Update Queued,Update Running,"},
    {57, "[2026-12-24 18:46:57] AppID 488310 finished update, 1 mounted depots (BuildID 27629780) : 488311 (2601954777258641171),"},
    {57, "[2026-12-24 18:46:57] AppID 488310 state changed : Fully Installed,Update Queued,"},
    {57, "[2026-12-24 18:46:57] AppID 488310 state changed : Fully Installed,"},
  };
}  // namespace

TEST(VrSteamUpdate, EveryPointOfTheRealUpdateCountsAsPendingUntilTheLastLine) {
  tracker_t t(k_app);
  EXPECT_FALSE(t.pending());
  for (size_t i = 0; i < k_real.size(); ++i) {
    t.feed(k_real[i].second);
    const bool last = i + 1 == k_real.size();
    EXPECT_EQ(t.pending(), !last) << k_real[i].second;
    EXPECT_EQ(t.done(), last) << k_real[i].second;
  }
}

TEST(VrSteamUpdate, RealSessionWaitsThenLaunchesAgain) {
  tracker_t t(k_app);
  size_t i = 0;
  const auto feed_until = [&](int s) {
    for (; i < k_real.size() && k_real[i].first <= s; ++i) {
      t.feed(k_real[i].second);
    }
  };
  feed_until(14);
  ASSERT_TRUE(t.pending());
  wait_t w(14'000, 20 * 60'000);
  for (int s = 14; s < 57; ++s) {
    feed_until(s);
    EXPECT_EQ(w.tick(t, s * 1000).action, wait_action_e::wait) << s;
  }
  feed_until(57);
  EXPECT_EQ(w.tick(t, 57'000).action, wait_action_e::resend);
}

TEST(VrSteamUpdate, LongDownloadWithoutNewLinesIsNotStalled) {
  tracker_t t(k_app);
  t.feed("[x] AppID 488310 state changed : Update Required,Fully Installed,Update Running,Update Started,");
  wait_t w(0, 20 * 60'000);
  EXPECT_EQ(w.tick(t, 19 * 60'000).action, wait_action_e::wait);
  EXPECT_EQ(w.tick(t, 20 * 60'000).action, wait_action_e::give_up);
}

TEST(VrSteamUpdate, GivesUpWhenSteamIsNotRunningTheUpdate) {
  tracker_t t(k_app);
  t.feed("[x] AppID 488310 state changed : Update Required,Fully Installed,Update Queued, (Suspended)");
  wait_t w(1000, 20 * 60'000);
  EXPECT_EQ(w.tick(t, 1000 + k_not_running_ms - 1).action, wait_action_e::wait);
  EXPECT_EQ(w.tick(t, 1000 + k_not_running_ms).action, wait_action_e::give_up);
}

TEST(VrSteamUpdate, OtherGamesAndUpToDateGamesDoNotCount) {
  tracker_t t(k_app);
  t.feed("[x] AppID 48831 state changed : Update Required,Update Running,");
  t.feed("[x] AppID 1488310 state changed : Update Required,Update Running,");
  t.feed("[x] AppID 488310 scheduler update : Priority First, not played for 81932 seconds, update disabled for 0 seconds");
  EXPECT_FALSE(t.pending());
  t.feed("[x] AppID 488310 state changed : Fully Installed,App Running,");
  EXPECT_FALSE(t.pending());
}

TEST(VrSteamUpdate, SeedFindsAnUpdateThatStartedBeforeTheSession) {
  const auto p = std::filesystem::temp_directory_path() / "viple_test_steam_update.txt";
  {
    std::ofstream f(p, std::ios::binary);
    for (int i = 0; i < 14; ++i) {
      f << k_real[i].second << "\r\n";
    }
    for (int i = 0; i < 2000; ++i) {
      f << "[2026-12-24 18:46:20] Created download interface of type 'SteamCache'\r\n";
    }
  }
  tracker_t t(k_app);
  t.seed(p);
  EXPECT_TRUE(t.pending());
  EXPECT_TRUE(t.running());
  std::filesystem::remove(p);
  tracker_t none(k_app);
  none.seed(p);  // 沒有這個檔
  EXPECT_FALSE(none.pending());
}
