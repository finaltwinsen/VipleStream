/**
 * @file tests/unit/test_vr_hold_stale.cpp
 * @brief §VR-HOLD-STALE：判斷 Steam 是否被上一次未回應的對話框卡住而需要重啟。
 */
#include "../tests_common.h"

#include <src/vr/vr_hold_stale.h>

using vr::hold_stale::is_memory_fresh;
using vr::hold_stale::is_same_steam_instance;
using vr::hold_stale::k_graceful_shutdown_ms;
using vr::hold_stale::k_memory_max_age_ms;
using vr::hold_stale::k_no_reaction_ms;
using vr::hold_stale::restart_check_t;
using vr::hold_stale::should_restart_steam;

namespace {
  restart_check_t make_ready_check() {
    restart_check_t in;
    in.has_abandoned_dialog = true;
    in.elapsed_ms = k_no_reaction_ms;
    in.memory_age_ms = 0;
    in.same_steam_instance = true;
    in.other_game_running = false;
    return in;
  }
}  // namespace

TEST(VrHoldStale, NoMemoryNeverRestarts) {
  restart_check_t in = make_ready_check();
  in.has_abandoned_dialog = false;
  in.elapsed_ms = k_no_reaction_ms;
  EXPECT_FALSE(should_restart_steam(in));

  in.elapsed_ms = 60000;
  EXPECT_FALSE(should_restart_steam(in));
}

TEST(VrHoldStale, SteamHuskNeedsEveryCondition) {
  using vr::hold_stale::husk_check_t;
  using vr::hold_stale::is_steam_husk;
  // 主機 2026-12-26 的實際狀況：重新啟動被擋下後，steam.exe 還在，其他都沒了
  const husk_check_t husk {1, 0, true, 42LL * 3600 * 1000, 0, 0};
  EXPECT_TRUE(is_steam_husk(husk));

  auto in = husk;
  in.steam_procs = 0;  // 沒在跑：照一般流程啟動
  EXPECT_FALSE(is_steam_husk(in));
  in = husk;
  in.helper_procs = 1;  // 停在登入畫面的 Steam 還有介面行程
  EXPECT_FALSE(is_steam_husk(in));
  in = husk;
  in.active_pid = 1234;  // 還沒登入的正常 Steam 也會寫自己的 pid
  EXPECT_FALSE(is_steam_husk(in));
  in = husk;
  in.active_user = 1;
  EXPECT_FALSE(is_steam_husk(in));
  in = husk;
  in.ui_loaded = false;  // 還在自我更新：可以下載好幾分鐘，不能打斷
  EXPECT_FALSE(is_steam_husk(in));
  in = husk;
  in.youngest_age_ms = 14999;  // 剛啟動
  EXPECT_FALSE(is_steam_husk(in));
}

TEST(VrHoldStale, SteamEventPreventsRestart) {
  restart_check_t in = make_ready_check();
  in.steam_event_seen = true;
  EXPECT_FALSE(should_restart_steam(in));

  in.elapsed_ms = 60000;
  EXPECT_FALSE(should_restart_steam(in));
}

TEST(VrHoldStale, BeforeThresholdDoesNotRestart) {
  restart_check_t in = make_ready_check();
  in.elapsed_ms = -1;
  EXPECT_FALSE(should_restart_steam(in));

  in.elapsed_ms = 0;
  EXPECT_FALSE(should_restart_steam(in));

  in.elapsed_ms = k_no_reaction_ms - 1;
  EXPECT_FALSE(should_restart_steam(in));
}

TEST(VrHoldStale, SilentAtThresholdRestartsOnce) {
  restart_check_t in = make_ready_check();
  EXPECT_TRUE(should_restart_steam(in));

  in.elapsed_ms = 25000;
  EXPECT_TRUE(should_restart_steam(in));
}

TEST(VrHoldStale, AlreadyRestartedDoesNotRestartAgain) {
  restart_check_t in = make_ready_check();
  in.already_restarted = true;
  EXPECT_FALSE(should_restart_steam(in));

  in.elapsed_ms = 60000;
  EXPECT_FALSE(should_restart_steam(in));
}

TEST(VrHoldStale, GameOrRuntimeSeenPreventsRestart) {
  restart_check_t in = make_ready_check();
  in.game_or_runtime_seen = true;
  EXPECT_FALSE(should_restart_steam(in));

  in.elapsed_ms = 60000;
  EXPECT_FALSE(should_restart_steam(in));
}

TEST(VrHoldStale, CustomThresholdRespected) {
  restart_check_t in = make_ready_check();
  in.elapsed_ms = 4999;
  EXPECT_FALSE(should_restart_steam(in, 5000));

  in.elapsed_ms = 5000;
  EXPECT_TRUE(should_restart_steam(in, 5000));
}

TEST(VrHoldStale, DifferentSteamInstancePreventsRestart) {
  restart_check_t def;
  def.has_abandoned_dialog = true;
  def.elapsed_ms = k_no_reaction_ms;
  EXPECT_FALSE(def.same_steam_instance);
  EXPECT_FALSE(should_restart_steam(def));

  restart_check_t in = make_ready_check();
  in.same_steam_instance = false;
  EXPECT_FALSE(should_restart_steam(in));
}

TEST(VrHoldStale, SteamInstanceIdentityMatching) {
  EXPECT_TRUE(is_same_steam_instance(1234, 987654321ULL, 1234, 987654321ULL));
  EXPECT_FALSE(is_same_steam_instance(1234, 987654321ULL, 5678, 987654321ULL));
  EXPECT_FALSE(is_same_steam_instance(1234, 987654321ULL, 1234, 987654322ULL));
  EXPECT_FALSE(is_same_steam_instance(0, 987654321ULL, 0, 987654321ULL));
  EXPECT_FALSE(is_same_steam_instance(1234, 0, 1234, 0));
  EXPECT_FALSE(is_same_steam_instance(1234, 987654321ULL, 0, 0));
}

TEST(VrHoldStale, MemoryAgeLimitEnforced) {
  EXPECT_EQ(k_memory_max_age_ms, 12LL * 60 * 60 * 1000);

  EXPECT_TRUE(is_memory_fresh(1000, 1000));
  EXPECT_TRUE(is_memory_fresh(1000, 1000 + k_memory_max_age_ms));
  EXPECT_FALSE(is_memory_fresh(1000, 1000 + k_memory_max_age_ms + 1));
  EXPECT_FALSE(is_memory_fresh(1000, 999));
  EXPECT_FALSE(is_memory_fresh(1000, 1000, -1));

  restart_check_t in = make_ready_check();
  in.memory_age_ms = k_memory_max_age_ms;
  EXPECT_TRUE(should_restart_steam(in));

  in.memory_age_ms = k_memory_max_age_ms + 1;
  EXPECT_FALSE(should_restart_steam(in));

  in.memory_age_ms = -1;
  EXPECT_FALSE(should_restart_steam(in));

  in.memory_age_ms = 5000;
  EXPECT_TRUE(should_restart_steam(in, k_no_reaction_ms, 5000));
  EXPECT_FALSE(should_restart_steam(in, k_no_reaction_ms, 4999));
}

TEST(VrHoldStale, OtherGameRunningPreventsRestart) {
  restart_check_t in = make_ready_check();
  in.other_game_running = true;
  EXPECT_FALSE(should_restart_steam(in));

  in.elapsed_ms = 60000;
  EXPECT_FALSE(should_restart_steam(in));
}

TEST(VrHoldStale, GracefulShutdownConstantIs15Seconds) {
  EXPECT_EQ(k_graceful_shutdown_ms, 15000);
}

TEST(VrHoldStale, SteamGoneBeforeSignIn) {  // §STEAM-HUSK
  vr::hold_stale::login_gone_t g;
  EXPECT_FALSE(g.update(1000, true));
  EXPECT_FALSE(g.update(2000, false));
  EXPECT_FALSE(g.update(2000 + vr::hold_stale::k_login_gone_ms - 1, false));
  EXPECT_FALSE(g.update(7000, true));  // 自我更新的重新啟動：回來就重新算
  EXPECT_FALSE(g.update(8000, false));
  EXPECT_TRUE(g.update(8000 + vr::hold_stale::k_login_gone_ms, false));
}

TEST(VrHoldStale, RestartBeforeSteamVrOnlyWhenTheLaunchIsStuck) {  // §VR-HOLD-OLD-PROMPT
  using vr::hold_stale::pre_restart_check_t;
  using vr::hold_stale::should_restart_before_launch;
  pre_restart_check_t ok;
  ok.has_memory = ok.memory_fresh = ok.same_steam_instance = ok.prompt_in_log = ok.auto_login = true;
  ok.no_window = true;
  EXPECT_TRUE(should_restart_before_launch(ok));

  auto c = ok;
  c.no_window = false;  // 例：ShowEula。使用者可能已經在主機上按了取消（Steam 不寫 log）：沒看到真的被擋住就不動 Steam
  EXPECT_FALSE(should_restart_before_launch(c));
  c.swallowed = true;
  EXPECT_TRUE(should_restart_before_launch(c));

  for (bool pre_restart_check_t::*f : {&pre_restart_check_t::has_memory, &pre_restart_check_t::memory_fresh, &pre_restart_check_t::same_steam_instance,
                                       &pre_restart_check_t::prompt_in_log, &pre_restart_check_t::auto_login}) {
    c = ok;
    c.*f = false;
    EXPECT_FALSE(should_restart_before_launch(c));
  }
  c = ok;
  c.other_game_running = true;
  EXPECT_FALSE(should_restart_before_launch(c));
}
