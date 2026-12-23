/**
 * @file tests/linux_vr/test_game.cpp
 * @brief §VR-LINUX-GAME：從假的 /proc 樹找 SteamAppId 行程（排除 Steam 用戶端、別的 uid、別款遊戲）、收場順序、
 *        等 runtime 逾時的原因判斷與狀態碼、圖形工作階段與 PATH 查找。不開 Steam、不送任何訊號。
 */
#include "src/platform/linux/vr_linux_game.h"

#include <moonlight-common-c/src/VipleVr.h>

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

using namespace platf::linux_vr;
namespace fs = std::filesystem;

namespace {
  struct FakeProc {
    fs::path root;

    FakeProc() {
      static int n = 0;
      root = fs::temp_directory_path() / ("viple-proc-" + std::to_string(getpid()) + "-" + std::to_string(++n));
      fs::remove_all(root);
      fs::create_directories(root);
    }

    ~FakeProc() {
      std::error_code ec;
      fs::remove_all(root, ec);
    }

    static void put(const fs::path &p, const std::string &s) {
      std::ofstream(p, std::ios::binary) << s;
    }

    /// env 以 '|' 分隔，寫檔時換成 '\0'；env 是 nullptr＝沒有 environ 檔（讀不到）
    void add(int pid, uid_t uid, int ppid, const std::string &comm, const char *env) {
      const fs::path d = root / std::to_string(pid);
      fs::create_directories(d);
      put(d / "status", "Name:\t" + comm + "\nUmask:\t0022\nState:\tS (sleeping)\nTgid:\t" + std::to_string(pid) + "\nPid:\t" + std::to_string(pid) +
                          "\nPPid:\t" + std::to_string(ppid) + "\nUid:\t" + std::to_string(uid) + "\t" + std::to_string(uid) + "\t" + std::to_string(uid) + "\t" +
                          std::to_string(uid) + "\nGid:\t100\t100\t100\t100\n");
      put(d / "comm", comm + "\n");
      if (env) {
        std::string e(env);
        for (auto &c : e) {
          if (c == '|') c = '\0';
        }
        put(d / "environ", e);
      }
    }
  };
}  // namespace

TEST(LinuxGame, EnvironMatchIsExact) {
  using namespace std::string_literals;
  EXPECT_TRUE(environ_has_appid("HOME=/h\0SteamAppId=488310\0PATH=/bin\0"s, 488310));
  EXPECT_TRUE(environ_has_appid("SteamAppId=488310"s, 488310));  // 最後一項沒有結尾的 \0
  EXPECT_FALSE(environ_has_appid("SteamAppId=4883100\0"s, 488310));
  EXPECT_FALSE(environ_has_appid("SteamAppId=48831\0"s, 488310));
  EXPECT_FALSE(environ_has_appid("XSteamAppId=488310\0"s, 488310));
  EXPECT_FALSE(environ_has_appid("SteamGameId=488310\0"s, 488310));
  EXPECT_FALSE(environ_has_appid("SteamAppId=0\0"s, 0));  // appid 0 一律不算
  EXPECT_FALSE(environ_has_appid(""s, 488310));
}

TEST(LinuxGame, CommClassification) {
  EXPECT_TRUE(is_steam_client_comm("steam\n"));
  EXPECT_TRUE(is_steam_client_comm("steamwebhelper"));
  EXPECT_TRUE(is_steam_client_comm("steamerrorrepor"));  // comm 只到 15 字元
  EXPECT_FALSE(is_steam_client_comm("steam.exe"));  // Proton 裡的 steam.exe 是這款遊戲的一部分
  EXPECT_FALSE(is_steam_client_comm("Eleven.exe"));
  EXPECT_TRUE(is_launch_supervisor_comm("reaper"));
  EXPECT_TRUE(is_launch_supervisor_comm("pressure-vessel"));  // pressure-vessel-wrap 截成 15 字元
  EXPECT_TRUE(is_launch_supervisor_comm("pv-adverb\n"));
  EXPECT_TRUE(is_launch_supervisor_comm("steam-launch-wr"));
  EXPECT_FALSE(is_launch_supervisor_comm("wineserver"));
  EXPECT_FALSE(is_launch_supervisor_comm("Eleven.exe"));
}

TEST(LinuxGame, FindsOnlyThisGamesProcesses) {
  FakeProc p;
  const uid_t me = 1000;
  p.add(100, me, 50, "reaper", "SteamAppId=488310|SteamGameId=488310");
  p.add(101, me, 100, "pv-adverb", "SteamAppId=488310");
  p.add(102, me, 101, "wineserver", "SteamAppId=488310");
  p.add(103, me, 101, "Eleven.exe", "WINEDEBUG=-all|SteamAppId=488310");  // Wine 改了名字的行程：一樣認得
  p.add(50, me, 1, "steam", "SteamAppId=488310");  // Steam 用戶端：絕不列
  p.add(51, me, 50, "steamwebhelper", "SteamAppId=488310");
  p.add(200, 1001, 1, "Eleven.exe", "SteamAppId=488310");  // 別的帳號
  p.add(201, me, 1, "Beat Saber.exe", "SteamAppId=620980");  // 別款遊戲
  p.add(202, me, 1, "firefox", "HOME=/h");
  p.add(203, me, 1, "kthread", nullptr);  // 讀不到 environ
  p.add(300, me, 1, "viplestream-ser", "SteamAppId=488310");  // 自己（self_pid）
  fs::create_directories(p.root / "self");  // 非數字的項目跳過
  FakeProc::put(p.root / "uptime", "1 1\n");

  const auto got = find_game_processes(p.root, me, 488310, 300);
  ASSERT_EQ(got.size(), 4u);
  EXPECT_EQ(got[0].pid, 100);
  EXPECT_EQ(got[0].comm, "reaper");
  EXPECT_TRUE(got[0].supervisor);
  EXPECT_EQ(got[0].ppid, 50);
  EXPECT_EQ(got[1].pid, 101);
  EXPECT_TRUE(got[1].supervisor);
  EXPECT_EQ(got[2].pid, 102);
  EXPECT_FALSE(got[2].supervisor);
  EXPECT_EQ(got[3].pid, 103);
  EXPECT_EQ(got[3].comm, "Eleven.exe");
  EXPECT_FALSE(got[3].supervisor);

  // 第一輪 SIGTERM 只給遊戲本體，外殼等子行程走了自己會結束
  const auto first = first_round_targets(got);
  ASSERT_EQ(first.size(), 2u);
  EXPECT_EQ(first[0], 102);
  EXPECT_EQ(first[1], 103);
  EXPECT_EQ(describe_procs(got, 2), "reaper(100) pv-adverb(101) +2");

  // appid 0、別的 uid 都找不到東西
  EXPECT_TRUE(find_game_processes(p.root, me, 0, 300).empty());
  EXPECT_TRUE(find_game_processes(p.root, 4242, 488310, 300).empty());
  // 別款遊戲照樣找得到它自己
  const auto other = find_game_processes(p.root, me, 620980, 300);
  ASSERT_EQ(other.size(), 1u);
  EXPECT_EQ(other[0].pid, 201);
  // /proc 不存在：空
  EXPECT_TRUE(find_game_processes(p.root / "missing", me, 488310, 300).empty());
}

TEST(LinuxGame, OnlySupervisorsLeftGetSignalledToo) {
  std::vector<game_proc_t> procs(2);
  procs[0].pid = 10;
  procs[0].supervisor = true;
  procs[1].pid = 11;
  procs[1].supervisor = true;
  const auto t = first_round_targets(procs);
  ASSERT_EQ(t.size(), 2u);
  EXPECT_TRUE(first_round_targets({}).empty());
}

// §REVIEW-1224 P11-6：遊戲本體走完、只剩 Wine 的服務行程與外殼時要認得出來（原本每一場都把 5 秒寬限期等滿）
TEST(LinuxGame, GameGoneWhenOnlyWineServicesAndWrappersLeft) {
  auto p = [](pid_t pid, const char *comm, bool supervisor) {
    game_proc_t g;
    g.pid = pid;
    g.comm = comm;
    g.supervisor = supervisor;
    return g;
  };
  const auto reaper = p(10, "reaper", true);
  const auto bwrap = p(11, "srt-bwrap", true);
  const auto adverb = p(12, "pv-adverb", true);
  const auto service = p(20, "winedevice.exe", false);
  const auto game = p(30, "game.exe", false);
  const std::vector<pid_t> termed {20, 21, 30, 31};

  EXPECT_TRUE(only_wine_services_left({reaper, bwrap, adverb, service}, termed));
  EXPECT_TRUE(only_wine_services_left({reaper, service, p(21, "winedevice.exe", false)}, termed));
  // 遊戲還沒走完（可能在存檔）：不可以提早叫外殼收
  EXPECT_FALSE(only_wine_services_left({reaper, bwrap, adverb, service, game}, termed));
  EXPECT_FALSE(only_wine_services_left({reaper, service, p(31, "wineserver", false)}, termed));
  // 還沒送過 SIGTERM 的（剛開的）不算
  EXPECT_FALSE(only_wine_services_left({reaper, service, p(22, "winedevice.exe", false)}, termed));
  EXPECT_FALSE(only_wine_services_left({reaper, service}, {}));
  // 只剩外殼：它們自己會走，照舊等；沒有外殼可以收：照舊等；全部結束：不必再收
  EXPECT_FALSE(only_wine_services_left({reaper, bwrap, adverb}, termed));
  EXPECT_FALSE(only_wine_services_left({service}, termed));
  EXPECT_FALSE(only_wine_services_left({}, termed));
}

TEST(LinuxGame, WaitFailureClassification) {
  // 遊戲行程從沒出現：Steam 在主機桌面等人（EULA）
  EXPECT_EQ(classify_wait_failure(false, false, false, true), wait_fail_e::host_action_required);
  EXPECT_EQ(classify_wait_failure(false, false, false, false), wait_fail_e::host_action_required);
  // 起來過又結束
  EXPECT_EQ(classify_wait_failure(true, false, false, true), wait_fail_e::game_exited);
  // 開場前就在跑、還在
  EXPECT_EQ(classify_wait_failure(true, true, true, true), wait_fail_e::game_was_running);
  // 開場前就在跑、中途結束了
  EXPECT_EQ(classify_wait_failure(true, false, true, true), wait_fail_e::game_exited);
  // 在跑但沒接上：設定檔沒切換 / 有切換
  EXPECT_EQ(classify_wait_failure(true, true, false, false), wait_fail_e::guard_not_switched);
  EXPECT_EQ(classify_wait_failure(true, true, false, true), wait_fail_e::runtime_not_connected);

  EXPECT_EQ(VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED, 24);
  EXPECT_EQ(wait_failure_code(wait_fail_e::host_action_required), VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED);
  EXPECT_EQ(wait_failure_code(wait_fail_e::game_exited), VIPLE_VR_STATE_CODE_GAME_CRASHED);
  EXPECT_EQ(wait_failure_code(wait_fail_e::game_was_running), VIPLE_VR_STATE_CODE_VR_APP_RUNNING);
  EXPECT_EQ(wait_failure_code(wait_fail_e::guard_not_switched), VIPLE_VR_STATE_CODE_GUARD_FAILED);
  EXPECT_EQ(wait_failure_code(wait_fail_e::runtime_not_connected), VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE);
  for (auto f : {wait_fail_e::host_action_required, wait_fail_e::game_exited, wait_fail_e::game_was_running, wait_fail_e::guard_not_switched,
                 wait_fail_e::runtime_not_connected}) {
    EXPECT_STRNE(wait_failure_name(f), "?");
  }
}

TEST(LinuxGame, GraphicalSession) {
  EXPECT_TRUE(has_graphical_session("wayland-0", nullptr));
  EXPECT_TRUE(has_graphical_session(nullptr, ":0"));
  EXPECT_TRUE(has_graphical_session("", ":1"));
  EXPECT_FALSE(has_graphical_session(nullptr, nullptr));
  EXPECT_FALSE(has_graphical_session("", ""));
}

TEST(LinuxGame, FindInPath) {
  FakeProc t;  // 只借它的暫存目錄
  const fs::path a = t.root / "a";
  const fs::path b = t.root / "b";
  fs::create_directories(a);
  fs::create_directories(b);
  FakeProc::put(a / "steam", "#!/bin/sh\n");  // 沒有執行權限：跳過
  FakeProc::put(b / "steam", "#!/bin/sh\n");
  ::chmod((b / "steam").c_str(), 0755);
  fs::create_directories(a / "steamdir");
  const std::string path = "relative:" + a.string() + ":" + b.string();
  EXPECT_EQ(find_in_path("steam", path.c_str()), b / "steam");
  EXPECT_TRUE(find_in_path("steamdir", path.c_str()).empty());  // 目錄不算
  EXPECT_TRUE(find_in_path("nope", path.c_str()).empty());
  EXPECT_TRUE(find_in_path("steam", nullptr).empty());
  EXPECT_TRUE(find_in_path("steam", "").empty());
  EXPECT_TRUE(find_in_path("../steam", path.c_str()).empty());  // 名字裡有斜線不查
}

// §REVIEW-1213 M24：開場前就在跑的那一份還活著就不結束（使用者自己開的）；都不在了（或開場前沒有）才結束
TEST(LinuxGame, StopGameOnlyWhenPreexistingIsGone) {
  auto p = [](pid_t pid) {
    game_proc_t g;
    g.pid = pid;
    return g;
  };
  EXPECT_TRUE(should_stop_game_at_end({}, {p(200)}));
  EXPECT_TRUE(should_stop_game_at_end({}, {}));
  EXPECT_FALSE(should_stop_game_at_end({p(100), p(101)}, {p(101), p(300)}));
  EXPECT_TRUE(should_stop_game_at_end({p(100)}, {p(300)}));
  EXPECT_TRUE(should_stop_game_at_end({p(100)}, {}));
}
