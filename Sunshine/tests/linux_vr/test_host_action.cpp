/**
 * @file tests/linux_vr/test_host_action.cpp
 * @brief §VR-HOST-ACTION（docs/specs/vr_host_action.md）：Steam console_log 的 GameAction 行解析、「要使用者在主機上處理」
 *        的判斷（2 秒內沒有 continues）、HOLD 的狀態轉移（時間當參數）、log 的 tail 讀取與輪替。
 *        平台無關的純邏輯（Windows 也用同一份），不開 Steam。片段取自 2026-11／12 的真實 console_log。
 */
#include "src/vr/vr_host_action.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include <unistd.h>

using namespace vr::host_action;
namespace fs = std::filesystem;
using kind = event_t::kind_e;

namespace {
  // 規格第 2 節的片段（EULA，使用者 3 秒後按了同意）
  const char *k_eula[] = {
    "[2026-12-07 00:14:29] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to ShowEula with \"\"",
    "[2026-12-07 00:14:29] GameAction [AppID 488310, ActionID 2] : LaunchApp waiting for user response to ShowEula \"\"",
    "[2026-12-07 00:14:32] GameAction [AppID 488310, ActionID 2] : LaunchApp continues with user response \"ShowEula\"",
    "[2026-12-07 00:14:34] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to Completed with \"\"",
  };

  // 正常啟動：waiting 與 continues 在同一秒
  const char *k_normal[] = {
    "[2026-12-06 21:03:49] GameAction [AppID 1135230, ActionID 1] : LaunchApp changed task to ShowInterstitials with \"\"",
    "[2026-12-06 21:03:49] GameAction [AppID 1135230, ActionID 1] : LaunchApp waiting for user response to ShowInterstitials \"\"",
    "[2026-12-06 21:03:49] GameAction [AppID 1135230, ActionID 1] : LaunchApp continues with user response \"ShowInterstitials\"",
    "[2026-12-06 21:03:49] GameAction [AppID 1135230, ActionID 1] : LaunchApp changed task to CreatingProcess with \"\"",
    "[2026-12-06 21:03:49] GameAction [AppID 1135230, ActionID 1] : LaunchApp waiting for user response to CreatingProcess \"\"",
    "[2026-12-06 21:03:49] GameAction [AppID 1135230, ActionID 1] : LaunchApp continues with user response \"CreatingProcess\"",
    "[2026-12-06 21:03:50] GameAction [AppID 1135230, ActionID 1] : LaunchApp changed task to WaitingGameWindow with \"\"",
    "[2026-12-06 21:03:50] GameAction [AppID 1135230, ActionID 1] : LaunchApp changed task to Completed with \"\"",
  };

  struct TmpFile {
    fs::path p;

    TmpFile() {
      static int n = 0;
      p = fs::temp_directory_path() / ("viple-hostaction-" + std::to_string(getpid()) + "-" + std::to_string(++n) + ".txt");
      fs::remove(p);
    }

    ~TmpFile() {
      std::error_code ec;
      fs::remove(p, ec);
    }

    void append(const std::string &s) const {
      std::ofstream(p, std::ios::binary | std::ios::app) << s;
    }

    void write(const std::string &s) const {
      std::ofstream(p, std::ios::binary | std::ios::trunc) << s;
    }
  };
}  // namespace

// ── parse_line ──────────────────────────────────────────────────────────────

TEST(HostActionParse, WaitingContinuesChanged) {
  auto w = parse_line(k_eula[1]);
  ASSERT_TRUE(w);
  EXPECT_EQ(w->appid, 488310u);
  EXPECT_EQ(w->action, 2u);
  EXPECT_EQ(w->kind, line_kind_e::waiting);
  EXPECT_EQ(w->task, "ShowEula");

  auto c = parse_line(k_eula[2]);
  ASSERT_TRUE(c);
  EXPECT_EQ(c->kind, line_kind_e::continues);
  EXPECT_EQ(c->task, "ShowEula");

  auto ch = parse_line(k_eula[3]);
  ASSERT_TRUE(ch);
  EXPECT_EQ(ch->kind, line_kind_e::changed);
  EXPECT_EQ(ch->task, "Completed");
}

TEST(HostActionParse, DetailAndOddResponses) {
  // 雲端存檔衝突：task 後面有細節字串
  auto w = parse_line("[2026-11-02 10:00:00] GameAction [AppID 620980, ActionID 1] : LaunchApp waiting for user response to SynchronizingCloud \"syncfailed\"");
  ASSERT_TRUE(w);
  EXPECT_EQ(w->task, "SynchronizingCloud");
  // 選擇啟動方式：回應是 "0"，不是 task 名稱
  auto c = parse_line("[2026-11-20 21:08:08] GameAction [AppID 1623730, ActionID 1] : LaunchApp continues with user response \"0\"");
  ASSERT_TRUE(c);
  EXPECT_EQ(c->kind, line_kind_e::continues);
  EXPECT_EQ(c->task, "0");
  // 沒有行首時間也認
  EXPECT_TRUE(parse_line("GameAction [AppID 1, ActionID 1] : LaunchApp changed task to Completed with \"\""));
}

TEST(HostActionParse, RejectsOtherLines) {
  EXPECT_FALSE(parse_line(""));
  EXPECT_FALSE(parse_line("[2026-12-07 00:14:29] STARTUP SlowJSMethodCall Apps.ContinueGameAction took 17.0ms"));
  EXPECT_FALSE(parse_line("[2026-12-07 00:14:29] GameAction [AppID x, ActionID 2] : LaunchApp waiting for user response to ShowEula \"\""));
  EXPECT_FALSE(parse_line("[2026-12-07 00:14:29] GameAction [AppID 99999999999, ActionID 2] : LaunchApp waiting"));
  auto other = parse_line("[2026-12-07 00:14:29] GameAction [AppID 5, ActionID 2] : UninstallApp something");
  ASSERT_TRUE(other);
  EXPECT_EQ(other->kind, line_kind_e::other);
}

TEST(HostActionParse, SanitizesTask) {
  auto w = parse_line("GameAction [AppID 1, ActionID 1] : LaunchApp waiting for user response to Show<b>Eula</b>;rm \"\"");
  ASSERT_TRUE(w);
  EXPECT_EQ(w->task, "ShowbEulabrm");
  EXPECT_EQ(sanitize_task(std::string(200, 'a')).size(), 64u);
}

// ── detector_t ──────────────────────────────────────────────────────────────

TEST(HostActionDetector, NormalLaunchNeverTriggers) {
  detector_t d(1135230);
  int64_t t = 1000;
  for (const char *l : k_normal) {
    EXPECT_EQ(d.feed(l, t).kind, kind::none);
  }
  for (int i = 0; i < 40; ++i) {
    t += 250;
    EXPECT_EQ(d.tick(t).kind, kind::none);
  }
  EXPECT_FALSE(d.waiting_reported());
}

TEST(HostActionDetector, WaitAndContinueReadInSeparatePollsWithinGraceDoesNotTrigger) {
  // waiting 和 continues 剛好被切在兩次讀取之間（間隔 < 2 秒）
  detector_t d(488310);
  EXPECT_EQ(d.feed(k_eula[1], 0).kind, kind::none);
  EXPECT_EQ(d.tick(1999).kind, kind::none);
  EXPECT_EQ(d.feed(k_eula[2], 1999).kind, kind::none);
  EXPECT_EQ(d.tick(5000).kind, kind::none);
}

TEST(HostActionDetector, EulaWaitTriggersThenContinues) {
  detector_t d(488310);
  EXPECT_EQ(d.feed(k_eula[0], 0).kind, kind::none);
  EXPECT_EQ(d.feed(k_eula[1], 0).kind, kind::none);
  EXPECT_EQ(d.tick(1500).kind, kind::none);
  auto ev = d.tick(2000);
  EXPECT_EQ(ev.kind, kind::needs_user);
  EXPECT_EQ(ev.task, "ShowEula");
  EXPECT_EQ(ev.action, 2u);
  EXPECT_TRUE(d.waiting_reported());
  EXPECT_EQ(d.tick(2500).kind, kind::none);  // 只回報一次
  ev = d.feed(k_eula[2], 3000);
  EXPECT_EQ(ev.kind, kind::user_responded);
  EXPECT_EQ(ev.task, "ShowEula");
  EXPECT_FALSE(d.waiting_reported());
  EXPECT_EQ(d.feed(k_eula[3], 5000).kind, kind::none);
}

TEST(HostActionDetector, CancelHasNoContinues) {
  // 12-07 00:04:48 的實例：EULA 等待之後這個 ActionID 再也沒有後續（使用者按了取消）
  detector_t d(488310);
  d.feed("[2026-12-07 00:04:48] GameAction [AppID 488310, ActionID 1] : LaunchApp changed task to ShowEula with \"\"", 0);
  d.feed("[2026-12-07 00:04:48] GameAction [AppID 488310, ActionID 1] : LaunchApp waiting for user response to ShowEula \"\"", 0);
  EXPECT_EQ(d.tick(2100).kind, kind::needs_user);
  for (int64_t t = 2200; t < 600000; t += 1000) {
    EXPECT_EQ(d.tick(t).kind, kind::none);
  }
  EXPECT_TRUE(d.waiting_reported());  // 偵測不出取消：HOLD 以遊戲有沒有起來為準
}

TEST(HostActionDetector, NewActionIdAfterCancelEndsTheOldWait) {
  // 11-20 的實例：ActionID 1 的 EULA 沒回應，使用者又開了一次（ActionID 2）
  detector_t d(1623730);
  d.feed("[2026-11-20 21:08:08] GameAction [AppID 1623730, ActionID 1] : LaunchApp waiting for user response to ShowEula \"\"", 0);
  EXPECT_EQ(d.tick(3000).kind, kind::needs_user);
  auto ev = d.feed("[2026-11-20 21:08:12] GameAction [AppID 1623730, ActionID 2] : LaunchApp changed task to ShowLaunchOption with \"\"", 4000);
  EXPECT_EQ(ev.kind, kind::user_responded);
  EXPECT_EQ(ev.action, 1u);
  // 新的一次又在等（選擇啟動方式）
  EXPECT_EQ(d.feed("[2026-11-20 21:08:12] GameAction [AppID 1623730, ActionID 2] : LaunchApp waiting for user response to ShowLaunchOption \"\"", 4000).kind,
            kind::none);
  ev = d.tick(6000);
  EXPECT_EQ(ev.kind, kind::needs_user);
  EXPECT_EQ(ev.task, "ShowLaunchOption");
  // 回應是 "0"：照樣算處理了
  ev = d.feed("[2026-11-20 21:08:14] GameAction [AppID 1623730, ActionID 2] : LaunchApp continues with user response \"0\"", 7000);
  EXPECT_EQ(ev.kind, kind::user_responded);
  EXPECT_EQ(ev.task, "ShowLaunchOption");
}

TEST(HostActionDetector, InterleavedActionsOfOtherAppsAreIgnored) {
  detector_t d(488310);
  d.feed(k_eula[1], 0);
  // 別款遊戲的行（不同 AppID）夾在中間，包括它自己的等待與回應
  EXPECT_EQ(d.feed("[2026-12-07 00:14:30] GameAction [AppID 620980, ActionID 7] : LaunchApp waiting for user response to ShowEula \"\"", 500).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-07 00:14:30] GameAction [AppID 620980, ActionID 7] : LaunchApp continues with user response \"ShowEula\"", 600).kind, kind::none);
  auto ev = d.tick(2000);
  EXPECT_EQ(ev.kind, kind::needs_user);  // 別人的 continues 不算
  // 別款遊戲自己的等待不會讓這個 detector 回報
  detector_t other(1);
  other.feed(k_eula[1], 0);
  EXPECT_EQ(other.tick(10000).kind, kind::none);
}

TEST(HostActionDetector, TwoDialogsInARow) {
  // 選擇啟動方式（"0"）之後緊接著 EULA（11-20 ActionID 1 的前半）
  detector_t d(1623730);
  d.feed("GameAction [AppID 1623730, ActionID 1] : LaunchApp waiting for user response to ShowLaunchOption \"\"", 0);
  EXPECT_EQ(d.tick(2000).kind, kind::needs_user);
  EXPECT_EQ(d.feed("GameAction [AppID 1623730, ActionID 1] : LaunchApp continues with user response \"0\"", 4000).kind, kind::user_responded);
  d.feed("GameAction [AppID 1623730, ActionID 1] : LaunchApp changed task to ShowEula with \"\"", 4000);
  d.feed("GameAction [AppID 1623730, ActionID 1] : LaunchApp waiting for user response to ShowEula \"\"", 4000);
  auto ev = d.tick(6000);
  EXPECT_EQ(ev.kind, kind::needs_user);
  EXPECT_EQ(ev.task, "ShowEula");
}

TEST(HostActionDetector, ShowInterstitialsUsesEightSecondGrace) {
  detector_t d(898580);
  EXPECT_EQ(d.feed("GameAction [AppID 898580, ActionID 1] : LaunchApp waiting for user response to ShowInterstitials \"\"", 0).kind, kind::none);
  EXPECT_EQ(d.tick(2500).kind, kind::none);
  EXPECT_EQ(d.tick(7999).kind, kind::none);
  EXPECT_EQ(d.feed("GameAction [AppID 898580, ActionID 1] : LaunchApp continues with user response \"ShowInterstitials\"", 3000).kind, kind::none);

  detector_t stuck(898580);
  stuck.feed("GameAction [AppID 898580, ActionID 2] : LaunchApp waiting for user response to ShowInterstitials \"\"", 0);
  EXPECT_EQ(stuck.tick(7999).kind, kind::none);
  auto ev = stuck.tick(8000);
  EXPECT_EQ(ev.kind, kind::needs_user);
  EXPECT_EQ(ev.task, "ShowInterstitials");
}

TEST(HostActionDetector, SteamLaunchFailedAndAppError) {
  detector_t d(2897700);
  auto ev = d.feed("GameAction [AppID 2897700, ActionID 1] : LaunchApp changed task to Failed with \"AppError\"", 100);
  EXPECT_EQ(ev.kind, kind::launch_failed);
  EXPECT_EQ(ev.task, "AppError");
}

// ── hold_t ──────────────────────────────────────────────────────────────────

namespace {
  hold_t entered(int64_t now = 0) {
    hold_t h;
    h.enter("uuid-A", "42", "488310", "Eleven Table Tennis", "ShowEula", now);
    return h;
  }
}  // namespace

TEST(HostActionHold, EnterAndQueryOnlyForOwner) {
  auto h = entered(1000);
  EXPECT_EQ(h.state(), hold_state_e::waiting);
  auto i = h.info_for("uuid-A", 38000);
  EXPECT_EQ(i.state, hold_state_e::waiting);
  EXPECT_EQ(i.app_id, "42");
  EXPECT_EQ(i.steam_app_id, "488310");
  EXPECT_EQ(i.app_name, "Eleven Table Tennis");
  EXPECT_EQ(i.task, "ShowEula");
  EXPECT_EQ(i.seconds, 37);
  EXPECT_EQ(h.info_for("uuid-B", 38000).state, hold_state_e::none);
  EXPECT_EQ(h.info_for("", 38000).state, hold_state_e::none);
  EXPECT_STREQ(state_name(h.state()), "waiting");
}

TEST(HostActionHold, HeadsetLeavingKeepsTheHold) {
  auto h = entered();
  EXPECT_TRUE(stop_keeps_hold(h.active(), true));  // /cancel、斷線
  EXPECT_FALSE(stop_keeps_hold(h.active(), false));  // server 關閉、自我測試
  EXPECT_FALSE(stop_keeps_hold(false, true));
  EXPECT_EQ(h.tick(60000), hold_end_e::none);
  EXPECT_TRUE(h.active());
}

TEST(HostActionHold, NextDialogKeepsStartTime) {
  auto h = entered(0);
  h.enter("uuid-B", "99", "1", "x", "ShowLaunchOption", 5000);  // 已在 waiting：只更新 task
  auto i = h.info_for("uuid-A", 10000);
  EXPECT_EQ(i.task, "ShowLaunchOption");
  EXPECT_EQ(i.app_id, "42");
  EXPECT_EQ(i.seconds, 10);
}

TEST(HostActionHold, WaitingTimesOutAfterTenMinutes) {
  auto h = entered(0);
  EXPECT_EQ(h.tick(k_hold_max_ms - 1), hold_end_e::none);
  EXPECT_EQ(h.tick(k_hold_max_ms), hold_end_e::timeout);
  EXPECT_FALSE(h.active());
  EXPECT_EQ(h.tick(k_hold_max_ms + 1), hold_end_e::none);
}

TEST(HostActionHold, CancelOnlyByOwner) {
  auto h = entered();
  EXPECT_FALSE(h.request_cancel("uuid-B"));
  EXPECT_FALSE(h.request_cancel(""));
  EXPECT_TRUE(h.active());
  EXPECT_TRUE(h.request_cancel("uuid-A"));
  EXPECT_EQ(h.info_for("uuid-A", 1).state, hold_state_e::none);  // 取消之後查到的是 none
  EXPECT_FALSE(h.mark_ready(2));  // 取消後遊戲才接上：不進 ready
  EXPECT_EQ(h.tick(3), hold_end_e::cancelled);
  EXPECT_FALSE(h.active());
}

TEST(HostActionHold, ReadyThenAttachBySameHeadsetAndApp) {
  auto h = entered(0);
  // waiting 時不能接（遊戲還沒起來）
  EXPECT_EQ(start_gate(h, "uuid-A", "42"), start_gate_e::busy);
  EXPECT_TRUE(h.mark_ready(30000));
  EXPECT_FALSE(h.mark_ready(30001));
  EXPECT_EQ(h.info_for("uuid-A", 31000).state, hold_state_e::ready);
  EXPECT_EQ(start_gate(h, "uuid-B", "42"), start_gate_e::busy);  // 別的頭盔
  EXPECT_EQ(start_gate(h, "uuid-A", "43"), start_gate_e::busy);  // 別的 app
  EXPECT_EQ(start_gate(h, "", "42"), start_gate_e::busy);
  EXPECT_EQ(start_gate(h, "uuid-A", "42"), start_gate_e::attach);
  EXPECT_FALSE(h.attach("uuid-B", "42"));
  EXPECT_TRUE(h.attach("uuid-A", "42"));
  EXPECT_FALSE(h.active());
  EXPECT_EQ(start_gate(h, "uuid-B", "7"), start_gate_e::normal);
  EXPECT_EQ(h.tick(31000), hold_end_e::none);
  EXPECT_TRUE(h.take_attached());
  EXPECT_FALSE(h.take_attached());
}

TEST(HostActionHold, ReadyTimesOutAfterTwoMinutesFromReady) {
  auto h = entered(0);
  EXPECT_TRUE(h.mark_ready(500000));
  // waiting 的 10 分鐘不再適用；從 ready 起算 2 分鐘
  EXPECT_EQ(h.tick(500000 + k_ready_max_ms - 1), hold_end_e::none);
  EXPECT_EQ(h.tick(k_hold_max_ms + 1), hold_end_e::none);
  EXPECT_EQ(h.tick(500000 + k_ready_max_ms), hold_end_e::ready_timeout);
  EXPECT_FALSE(h.active());
  EXPECT_FALSE(h.attach("uuid-A", "42"));  // 逾時之後頭盔才回來：照一般啟動
}

TEST(HostActionHold, ClearForgetsEverything) {
  auto h = entered(0);
  h.mark_ready(1);
  h.clear();
  EXPECT_FALSE(h.active());
  EXPECT_EQ(h.info_for("uuid-A", 2).state, hold_state_e::none);
  EXPECT_EQ(start_gate(h, "uuid-A", "42"), start_gate_e::normal);
  // 清掉之後可以重新進入
  h.enter("uuid-C", "5", "6", "y", "ShowEula", 10);
  EXPECT_EQ(h.info_for("uuid-C", 10).state, hold_state_e::waiting);
  EXPECT_EQ(h.info_for("uuid-C", 10).seconds, 0);
}

// ── tail_reader_t ───────────────────────────────────────────────────────────

TEST(HostActionTail, StartsAtEndAndReadsOnlyNewCompleteLines) {
  TmpFile f;
  f.write(std::string(k_eula[0]) + "\n" + k_eula[1] + "\n");  // 舊內容（開遊戲之前就有）
  tail_reader_t t(f.p);
  t.open_at_end();
  EXPECT_TRUE(t.poll().empty());
  f.append(std::string(k_eula[2]) + "\r\npartial line");
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], k_eula[2]);  // \r 去掉
  f.append(" continued\n");
  lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], "partial line continued");
  EXPECT_TRUE(t.poll().empty());
  EXPECT_EQ(t.rotations(), 0u);
}

TEST(HostActionTail, RotationByShrinkReadsNewFileFromStart) {
  TmpFile f;
  f.write(std::string(200, 'x') + "\n");
  tail_reader_t t(f.p);
  t.open_at_end();
  f.write(std::string(k_eula[1]) + "\n");  // 同一個路徑寫成比較短的新內容（截斷重寫）
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], k_eula[1]);
  EXPECT_EQ(t.rotations(), 1u);
}

TEST(HostActionTail, RotationByRenameReadsNewFile) {
  // Steam 的做法：舊檔改名、開一個新檔（新檔可能已經比舊的位移還長）
  TmpFile f;
  TmpFile old;
  f.write(std::string(k_eula[0]) + "\n");
  tail_reader_t t(f.p);
  t.open_at_end();
  fs::rename(f.p, old.p);
  EXPECT_TRUE(t.poll().empty());  // 改名的瞬間檔案不在：什麼都不回
  std::string fresh;
  for (const char *l : k_eula) {
    fresh += std::string(l) + "\n";
  }
  f.write(fresh);
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 4u);
  EXPECT_EQ(lines[1], k_eula[1]);
}

TEST(HostActionTail, RotationByInodeChangeWithoutShrink) {
  TmpFile f;
  TmpFile tmp;
  f.write("short\n");
  tail_reader_t t(f.p);
  t.open_at_end();
  // 另一個（更長的）檔案直接換上來：身分變了，大小沒變小
  std::string fresh;
  for (const char *l : k_eula) {
    fresh += std::string(l) + "\n";
  }
  tmp.write(fresh);
  fs::rename(tmp.p, f.p);
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 4u);
  EXPECT_EQ(lines[0], k_eula[0]);
  EXPECT_EQ(t.rotations(), 1u);
}

TEST(HostActionTail, MissingFileAtStartIsReadFromTheBeginningOnceCreated) {
  TmpFile f;
  tail_reader_t t(f.p);
  t.open_at_end();
  EXPECT_TRUE(t.poll().empty());
  f.write(std::string(k_eula[1]) + "\n");
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
}

TEST(HostActionTail, NotOpenedReturnsNothing) {
  TmpFile f;
  f.write("a\n");
  tail_reader_t t(f.p);
  EXPECT_TRUE(t.poll().empty());
}

TEST(HostActionTail, CapSplitsLargeAppends) {
  TmpFile f;
  f.write("");
  tail_reader_t t(f.p);
  t.open_at_end();
  std::string big;
  for (int i = 0; i < 100; ++i) {
    big += std::string(k_normal[i % 8]) + "\n";
  }
  f.append(big);
  size_t total = 0;
  for (int i = 0; i < 1000 && total < 100; ++i) {
    total += t.poll(1000).size();
  }
  EXPECT_EQ(total, 100u);
}

// ── 端到端：tail → detector ─────────────────────────────────────────────────

TEST(HostActionEndToEnd, TailFeedsDetector) {
  TmpFile f;
  f.write(std::string(k_eula[1]) + "\n");  // 上一次啟動留下的等待：不讀
  tail_reader_t t(f.p);
  t.open_at_end();
  detector_t d(488310);
  int64_t now = 0;
  auto pump = [&](int64_t at) {
    std::vector<event_t> evs;
    for (const auto &l : t.poll()) {
      auto e = d.feed(l, at);
      if (e.kind != kind::none) {
        evs.push_back(e);
      }
    }
    auto e = d.tick(at);
    if (e.kind != kind::none) {
      evs.push_back(e);
    }
    return evs;
  };
  EXPECT_TRUE(pump(now += 250).empty());
  EXPECT_TRUE(pump(now += 3000).empty());  // 舊的等待不算
  f.append(std::string(k_eula[0]) + "\n" + k_eula[1] + "\n");
  EXPECT_TRUE(pump(now += 250).empty());
  EXPECT_TRUE(pump(now += 1000).empty());
  auto evs = pump(now += 1000);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].kind, kind::needs_user);
  f.append(std::string(k_eula[2]) + "\n" + k_eula[3] + "\n");
  evs = pump(now += 250);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].kind, kind::user_responded);
}

// §VR-HOLD-OLD-PROMPT：2026-12-27 Windows 主機的真實片段（同一個帳號正在別台裝置上玩，對話框沒人回答）
namespace {
  const std::string k_kick_wait = "[2026-12-27 11:34:33] GameAction [AppID 488310, ActionID 103] : LaunchApp waiting for user response to KickingOtherSession \"abc \"";
  const std::string k_url = "[2026-12-27 11:36:57] ExecuteSteamURL: \"steam://launch/488310/VR\"";
}  // namespace

TEST(HostActionHold, RelaunchWhenNothingCanBeAnswered) {  // 同一個帳號正在別台玩：主機上沒有視窗可以按，再開一次要收得進來
  hold_t h;
  h.enter("uuid-A", "42", "488310", "Game", "KickingOtherSession", 0, true);
  EXPECT_EQ(start_gate(h, "uuid-A", "42"), start_gate_e::relaunch);
  EXPECT_EQ(start_gate(h, "uuid-A", "43"), start_gate_e::busy);
  EXPECT_EQ(start_gate(h, "uuid-B", "42"), start_gate_e::busy);
  EXPECT_EQ(start_gate(h, "", "42"), start_gate_e::busy);
  h.enter("uuid-A", "42", "488310", "Game", "ShowEula", 10, true);  // 主機上有對話框：照舊等使用者回答
  EXPECT_EQ(start_gate(h, "uuid-A", "42"), start_gate_e::busy);
  h.enter("uuid-A", "42", "488310", "Game", "KickingOtherSession", 15);  // SteamVR 沒開：桌面上有視窗
  EXPECT_FALSE(h.info_for("uuid-A", 15).no_dialog);
  EXPECT_EQ(start_gate(h, "uuid-A", "42"), start_gate_e::busy);
  h.enter("uuid-A", "42", "488310", "Game", "KickingOtherSession", 20, true);
  EXPECT_TRUE(h.info_for("uuid-A", 20).no_dialog);
  ASSERT_TRUE(h.mark_ready(30));
  EXPECT_EQ(start_gate(h, "uuid-A", "42"), start_gate_e::attach);
}

TEST(HostActionBlocker, OldPromptSwallowsTheNextLaunch) {
  blocker_t b(488310);
  b.feed_old(k_kick_wait);
  b.feed_old("[2026-12-27 11:35:34] Game process removed: AppID 250820 \"x\", ProcID 16452 ");
  EXPECT_FALSE(b.tick(100000).has_value());  // 還沒送出啟動
  b.feed(k_url, 1000);
  EXPECT_FALSE(b.tick(1000 + k_blocked_ms - 1).has_value());
  const auto p = b.tick(1000 + k_blocked_ms);
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->task, "KickingOtherSession");
  EXPECT_EQ(p->action, 103u);
  EXPECT_FALSE(b.tick(60000).has_value());  // 只說一次

  // 使用者之後按了繼續：照一般流程回 user_responded，再往下走
  detector_t d(488310);
  EXPECT_EQ(d.adopt(p->task, p->action, 7000).kind, kind::needs_user);
  EXPECT_EQ(d.tick(20000).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-27 11:40:00] GameAction [AppID 488310, ActionID 103] : LaunchApp continues with user response \"KickingOtherSession\"", 21000).kind, kind::user_responded);
}

TEST(HostActionBlocker, CancelledPromptDoesNotCount) {
  // 按取消時 Steam 不寫任何一行；下一次啟動 Steam 有反應，就不是被擋住
  blocker_t b(488310);
  b.feed_old(k_kick_wait);
  b.feed(k_url, 0);
  b.feed("[2026-12-27 11:36:57] GameAction [AppID 488310, ActionID 104] : LaunchApp changed task to CheckShaderDepotManifest with \"\"", 100);
  EXPECT_FALSE(b.tick(60000).has_value());
}

TEST(HostActionBlocker, OnlyRealUnansweredPrompts) {
  {  // 回答過了
    blocker_t b(488310);
    b.feed_old(k_eula[1]);
    b.feed_old(k_eula[2]);
    b.feed(k_url, 0);
    EXPECT_FALSE(b.tick(60000).has_value());
  }
  {  // Steam 重開過
    blocker_t b(488310);
    b.feed_old(k_kick_wait);
    b.feed_old("[2026-12-27 11:36:00] Client version: 1766000000");
    b.feed(k_url, 0);
    EXPECT_FALSE(b.tick(60000).has_value());
  }
  {  // Steam 自己在跑的步驟不是對話框
    blocker_t b(488310);
    b.feed_old("GameAction [AppID 488310, ActionID 5] : LaunchApp waiting for user response to ProcessingShaderCache \"\"");
    b.feed(k_url, 0);
    EXPECT_FALSE(b.tick(60000).has_value());
  }
  {  // 沒有對話框、只是 Steam 慢
    blocker_t b(488310);
    b.feed(k_url, 0);
    EXPECT_FALSE(b.tick(60000).has_value());
  }
  {  // 別款遊戲在等不算（2026-12-21 真實情況：Steam 照常處理另一款）；別款之後的行也不會蓋掉這一款還在等的事實
    blocker_t b(488310);
    b.feed_old("GameAction [AppID 805550, ActionID 195] : LaunchApp waiting for user response to KickingOtherSession \"x\"");
    b.feed(k_url, 0);
    EXPECT_FALSE(b.tick(60000).has_value());
  }
  {
    blocker_t b(488310);
    b.feed_old(k_kick_wait);
    b.feed_old("GameAction [AppID 1135230, ActionID 104] : LaunchApp changed task to Completed with \"\"");
    b.feed("[2026-12-27 11:36:57] ExecuteSteamURL: \"steam://launch/4883101/VR\"", 0);  // 網址要是這一款的
    EXPECT_FALSE(b.tick(60000).has_value());
    b.feed("[2026-12-27 11:36:57] ExecuteSteamURL: \"steam://rungameid/488310\"", 0);
    EXPECT_TRUE(b.tick(60000).has_value());
  }
}
