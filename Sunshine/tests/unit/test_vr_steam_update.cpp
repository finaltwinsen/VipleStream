/**
 * @file tests/unit/test_vr_steam_update.cpp
 * @brief Test src/vr/vr_steam_update.h：Steam content_log 的更新狀態解析、等待完成後只重送一次，以及更新失敗／暫停／
 *        進度卡住／超時／取消的乾淨結束。只用標準函式庫與 gtest，可直接單獨編譯。
 */
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <src/vr/vr_host_action.h>
#include <src/vr/vr_steam_update.h>

using namespace vr::steam_update;

namespace {
  const char *k_running = "[2026-12-14 18:46:14] AppID 488310 App update changed : Running Update,";
  const char *k_started =
    "[2026-12-14 18:46:14] AppID 488310 update started : download 2273632/37435328, store 0/0, reuse 33665588/3150137666, ...";
  const char *k_finished = "[2026-12-14 18:46:57] AppID 488310 finished update, 1 mounted depots (BuildID 27629780) : ...";
  const char *k_state_installed = "[2026-12-14 18:46:57] AppID 488310 state changed : Fully Installed,";
  const char *k_scheduler_ok =
    "[2026-12-14 18:46:57] AppID 488310 scheduler finished : removed from schedule (result No Error, state 0xc)";

  struct temp_dir_t {
    std::filesystem::path path;
    temp_dir_t() {
      const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
      path = std::filesystem::temp_directory_path() / ("viple_test_vr_steam_update_" + std::to_string(stamp));
      std::filesystem::create_directories(path);
    }
    ~temp_dir_t() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  };

  void write_file(const std::filesystem::path &p, const std::string &s) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
  }

  void append_file(const std::filesystem::path &p, const std::string &s) {
    std::ofstream out(p, std::ios::binary | std::ios::app);
    out << s;
  }
}  // namespace

TEST(VrSteamUpdate, ParsesRealContentLogLines) {
  {
    const auto p = parse_line(k_running);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->appid, 488310u);
    EXPECT_EQ(p->kind, line_kind_e::running_update);
    EXPECT_EQ(p->state, "Running Update");
  }
  {
    const auto p = parse_line(k_started);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->kind, line_kind_e::update_started);
    EXPECT_TRUE(p->has_progress);
    EXPECT_EQ(p->downloaded, 2273632u);
    EXPECT_EQ(p->total, 37435328u);
  }
  {
    const auto p = parse_line(k_finished);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->kind, line_kind_e::update_finished);
  }
  {
    const auto p = parse_line(k_state_installed);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->kind, line_kind_e::state_changed);
    EXPECT_EQ(p->state, "Fully Installed");
  }
  {
    const auto p = parse_line(k_scheduler_ok);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->kind, line_kind_e::scheduler_finished);
    EXPECT_NE(p->state.find("No Error"), std::string::npos);
  }
  // console_log 的 GameAction 行不是 content_log 的更新行
  EXPECT_FALSE(parse_line("[2026-12-14 18:46:14] GameAction [AppID 488310, ActionID 1] : LaunchApp failed with AppError_19 with \"\"").has_value());
  // 與更新無關的 AppID 行回 kind=none
  const auto other = parse_line("[2026-12-14 18:46:14] AppID 488310 something unrelated");
  ASSERT_TRUE(other);
  EXPECT_EQ(other->appid, 488310u);
  EXPECT_EQ(other->kind, line_kind_e::none);
}

TEST(VrSteamUpdate, WaitsForInstalledStateThenResendsOnlyOnce) {
  tracker_t t(488310);
  EXPECT_TRUE(t.feed(k_running, 1000));
  EXPECT_TRUE(t.updating());
  EXPECT_FALSE(t.done());

  wait_t w;
  w.begin(1000, t);
  EXPECT_TRUE(w.active());
  EXPECT_EQ(w.tick(t, 1500).action, wait_action_e::wait);

  EXPECT_TRUE(t.feed(k_started, 1000));
  EXPECT_EQ(t.downloaded(), 2273632u);
  EXPECT_EQ(t.total(), 37435328u);
  EXPECT_EQ(w.tick(t, 10000).action, wait_action_e::wait);

  // finished update 還不算完成：要等 Fully Installed 且沒有 Update 旗標
  EXPECT_TRUE(t.feed(k_finished, 50000));
  EXPECT_TRUE(t.updating());
  EXPECT_EQ(w.tick(t, 52000).action, wait_action_e::wait);

  EXPECT_TRUE(t.feed(k_state_installed, 53000));
  EXPECT_TRUE(t.done());
  EXPECT_FALSE(t.updating());
  const auto r = w.tick(t, 54000);
  EXPECT_EQ(r.action, wait_action_e::resend);
  EXPECT_STREQ(r.reason, "update finished");
  EXPECT_FALSE(w.active());
  EXPECT_TRUE(w.resend_requested());

  // 只重送一次：之後就算再 tick 也不會再要求重送
  EXPECT_EQ(w.tick(t, 55000).action, wait_action_e::wait);
  EXPECT_EQ(w.tick(t, 100000).action, wait_action_e::wait);

  // scheduler 成功收尾不會把已完成的狀態改回去
  EXPECT_TRUE(t.feed(k_scheduler_ok, 56000));
  EXPECT_TRUE(t.done());
}

TEST(VrSteamUpdate, OtherGamesUpdateLinesDoNotCount) {
  tracker_t t(488310);
  t.feed(k_running, 0);
  ASSERT_TRUE(t.updating());

  EXPECT_FALSE(t.feed("[2026-12-14 18:46:15] AppID 999999 App update changed : Running Update,", 100));
  EXPECT_FALSE(t.feed("[2026-12-14 18:46:15] AppID 999999 update started : download 10/100, store 0/0, reuse 0/0", 200));
  EXPECT_FALSE(t.feed("[2026-12-14 18:46:16] AppID 999999 finished update, 1 mounted depots (BuildID 1) : ...", 300));
  EXPECT_FALSE(t.feed("[2026-12-14 18:46:16] AppID 999999 state changed : Fully Installed,", 400));
  EXPECT_TRUE(t.updating());
  EXPECT_FALSE(t.done());
  EXPECT_EQ(t.downloaded(), 0u);  // 別款遊戲的下載進度不記到這一款

  EXPECT_TRUE(t.feed(k_state_installed, 500));
  EXPECT_TRUE(t.done());
}

TEST(VrSteamUpdate, CompletionFollowsInstalledStateRegardlessOfLogOrder) {
  // 真實順序：finished update → state changed : Fully Installed → scheduler finished
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    t.feed(k_finished, 100);
    EXPECT_FALSE(t.done());
    t.feed(k_state_installed, 200);
    EXPECT_TRUE(t.done());
    t.feed(k_scheduler_ok, 300);
    EXPECT_TRUE(t.done());
  }
  // 不同順序：state changed : Fully Installed 先出現，finished update／scheduler 之後才到，不可退回更新中
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    t.feed(k_state_installed, 100);
    EXPECT_TRUE(t.done());
    t.feed(k_finished, 200);
    EXPECT_TRUE(t.done());
    t.feed(k_scheduler_ok, 300);
    EXPECT_TRUE(t.done());
    t.feed("[2026-12-14 18:46:58] AppID 488310 update progress : download 999999/999999, store 0/0, reuse 0/0", 400);
    EXPECT_TRUE(t.done());
  }
  // scheduler 先到，仍要等 Fully Installed
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    t.feed(k_scheduler_ok, 100);
    EXPECT_FALSE(t.done());
    t.feed(k_finished, 200);
    EXPECT_FALSE(t.done());
    t.feed(k_state_installed, 300);
    EXPECT_TRUE(t.done());
  }
  // Fully Installed 但還帶著 Update 旗標：不算完成
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    t.feed("[2026-12-14 18:46:57] AppID 488310 state changed : Fully Installed, Update Required,", 100);
    EXPECT_FALSE(t.done());
    EXPECT_TRUE(t.updating());
    t.feed(k_state_installed, 200);
    EXPECT_TRUE(t.done());
  }
}

TEST(VrSteamUpdate, TailReaderRotationKeepsUpdateStateAndReadsNewFile) {
  temp_dir_t dir;
  const auto log_dir = dir.path / "logs";
  std::filesystem::create_directories(log_dir);
  const auto path = log_dir / "content_log.txt";
  // 舊檔夠大，輪替後的新檔較小，Windows（沒有 inode 身分）也認得出換檔
  std::string old_text;
  for (int i = 0; i < 20; ++i) {
    old_text += "[2026-12-14 18:40:00] AppID 488310 old padding line " + std::to_string(i) + " 0123456789012345678901234567890123456789\n";
  }
  write_file(path, old_text);

  vr::host_action::tail_reader_t tail(path);
  tail.open_at_end();
  tracker_t t(488310);
  wait_t w;
  bool waiting_started = false;

  append_file(path, std::string(k_running) + "\n" + k_started + "\n");
  for (const auto &line : tail.poll()) {
    const int64_t now = waiting_started ? 10000 : 0;
    t.feed(line, now);
  }
  EXPECT_TRUE(t.updating());
  w.begin(0, t);
  waiting_started = true;
  EXPECT_EQ(w.tick(t, 20000).action, wait_action_e::wait);
  EXPECT_EQ(tail.rotations(), 0u);

  // 輪替：舊檔改名，Steam 開新的 content_log.txt；新檔從開頭讀，狀態接續同一個 tracker
  std::filesystem::rename(path, path.string() + ".old");
  write_file(path, std::string(k_finished) + "\n" + k_state_installed + "\n");
  const auto lines = tail.poll();
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(tail.rotations(), 1u);
  for (const auto &line : lines) {
    t.feed(line, 60000);
  }
  EXPECT_TRUE(t.done());
  EXPECT_EQ(w.tick(t, 61000).action, wait_action_e::resend);
}

TEST(VrSteamUpdate, WaitGivesUpCleanlyOnPausedFailedStalledTimeoutAndCancel) {
  // 暫停
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    wait_t w;
    w.begin(0, t);
    EXPECT_TRUE(t.feed("[2026-12-14 18:47:00] AppID 488310 App update changed : Update Paused,", 1000));
    const auto r = w.tick(t, 2000);
    EXPECT_EQ(r.action, wait_action_e::give_up);
    EXPECT_STREQ(r.reason, "update paused");
    EXPECT_FALSE(w.active());
  }
  // 失敗
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    wait_t w;
    w.begin(0, t);
    EXPECT_TRUE(t.feed("[2026-12-14 18:47:00] AppID 488310 App update changed : Update Failed,", 1000));
    const auto r = w.tick(t, 2000);
    EXPECT_EQ(r.action, wait_action_e::give_up);
    EXPECT_STREQ(r.reason, "update failed");
  }
  // 排程器回報錯誤也當更新失敗
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    wait_t w;
    w.begin(0, t);
    EXPECT_TRUE(t.feed("[2026-12-14 18:47:00] AppID 488310 scheduler finished : removed from schedule (result Failure, state 0x2)", 1000));
    const auto r = w.tick(t, 2000);
    EXPECT_EQ(r.action, wait_action_e::give_up);
    EXPECT_STREQ(r.reason, "update failed");
  }
  // 進度很久不動（重複同一筆進度不算動）
  {
    tracker_t t(488310);
    t.feed("[2026-12-14 18:46:14] AppID 488310 update started : download 100/1000, store 0/0, reuse 0/0", 0);
    wait_t w;
    w.begin(0, t);
    EXPECT_EQ(w.tick(t, k_stall_ms - 1).action, wait_action_e::wait);
    t.feed("[2026-12-14 18:46:14] AppID 488310 update progress : download 100/1000, store 0/0, reuse 0/0", 1000);
    EXPECT_EQ(w.tick(t, k_stall_ms + 100).action, wait_action_e::give_up);
    tracker_t t2(488310);
    t2.feed("[2026-12-14 18:46:14] AppID 488310 update started : download 100/1000, store 0/0, reuse 0/0", 0);
    wait_t w2;
    w2.begin(0, t2);
    t2.feed("[2026-12-14 18:50:00] AppID 488310 update progress : download 200/1000, store 0/0, reuse 0/0", 240000);
    EXPECT_EQ(w2.tick(t2, 240000).action, wait_action_e::wait);
    EXPECT_EQ(w2.tick(t2, 240000 + k_stall_ms - 1).action, wait_action_e::wait);
    const auto stalled = w2.tick(t2, 240000 + k_stall_ms);
    EXPECT_EQ(stalled.action, wait_action_e::give_up);
    EXPECT_STREQ(stalled.reason, "update stalled");
  }
  // 總等待上限（進度一直有動也一樣，20 分鐘）
  {
    tracker_t t(488310);
    t.feed("[2026-12-14 18:30:00] AppID 488310 update started : download 0/1000, store 0/0, reuse 0/0", 0);
    wait_t w(k_wait_max_ms, k_stall_ms);
    w.begin(0, t);
    uint64_t progress = 0;
    for (int minute = 1; minute <= 19; ++minute) {
      ++progress;
      const int64_t ms = static_cast<int64_t>(minute) * 60 * 1000;
      t.feed("[2026-12-14 18:31:00] AppID 488310 update progress : download " + std::to_string(progress) + "/1000, store 0/0, reuse 0/0", ms);
      EXPECT_EQ(w.tick(t, ms).action, wait_action_e::wait) << "minute " << minute;
    }
    t.feed("[2026-12-14 18:50:00] AppID 488310 update progress : download 999/1000, store 0/0, reuse 0/0", k_wait_max_ms - 1000);
    const auto r = w.tick(t, k_wait_max_ms);
    EXPECT_EQ(r.action, wait_action_e::give_up);
    EXPECT_STREQ(r.reason, "timeout");
  }
  // 使用者停止場次
  {
    tracker_t t(488310);
    t.feed(k_started, 0);
    wait_t w;
    w.begin(0, t);
    const auto r = w.tick(t, 1000, true);
    EXPECT_EQ(r.action, wait_action_e::give_up);
    EXPECT_STREQ(r.reason, "cancelled");
    EXPECT_FALSE(w.active());
  }
}

TEST(VrSteamUpdate, NonUpdateFailureIsNotAnUpdate) {
  // 沒有更新行就不是更新中；不能因為別款遊戲或一般行誤判
  tracker_t t(488310);
  EXPECT_FALSE(t.feed("[2026-12-14 18:46:15] AppID 488310 something unrelated", 0));
  EXPECT_EQ(t.state(), state_e::none);
  EXPECT_FALSE(t.updating());
  EXPECT_FALSE(t.feed("[2026-12-14 18:46:15] AppID 999999 update started : download 0/100, store 0/0, reuse 0/0", 100));
  EXPECT_EQ(t.state(), state_e::none);
  EXPECT_FALSE(t.updating());
  EXPECT_FALSE(t.feed("[2026-12-14 18:46:15] AppID 999999 state changed : Fully Installed,", 200));
  EXPECT_EQ(t.state(), state_e::none);
}
