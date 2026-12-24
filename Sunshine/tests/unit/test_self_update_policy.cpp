/**
 * @file tests/unit/test_self_update_policy.cpp
 * @brief 主機自我更新的純規則（src/self_update_policy.h）單元測試。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_self_update_policy（header-only，沒有其他來源）。
 */
#include "../tests_common.h"

#include <string>

#include <src/self_update_policy.h>

namespace p = self_update_policy;

TEST(SelfUpdatePolicySha256, ValidHex) {
  EXPECT_TRUE(p::sha256_hex_valid(std::string(64, 'a')));
  EXPECT_TRUE(p::sha256_hex_valid(std::string(64, '0')));
  EXPECT_TRUE(p::sha256_hex_valid(std::string(64, 'F')));
  EXPECT_FALSE(p::sha256_hex_valid(""));
  EXPECT_FALSE(p::sha256_hex_valid(std::string(63, 'a')));
  EXPECT_FALSE(p::sha256_hex_valid(std::string(65, 'a')));
  EXPECT_FALSE(p::sha256_hex_valid(std::string(64, 'g')));
  EXPECT_FALSE(p::sha256_hex_valid("none"));
}

TEST(SelfUpdatePolicySha256, CompareIsCaseInsensitiveAndFailsClosed) {
  const std::string download = std::string(64, 'a');
  const std::string recomputed = std::string(64, 'A');
  EXPECT_TRUE(p::sha256_hex_matches(download, recomputed));
  EXPECT_TRUE(p::sha256_hex_matches(recomputed, download));

  std::string different = download;
  different.back() = 'b';
  EXPECT_FALSE(p::sha256_hex_matches(download, different));

  // 下載後沒驗到值、或算出來不是 64 字元十六進位：一律不採用
  EXPECT_FALSE(p::sha256_hex_matches("", download));
  EXPECT_FALSE(p::sha256_hex_matches(download, ""));
  EXPECT_FALSE(p::sha256_hex_matches("none", "none"));
  EXPECT_FALSE(p::sha256_hex_matches(std::string(63, 'a'), std::string(63, 'a')));
}

TEST(SelfUpdatePolicyQuote, PathsWithSpacesAndTrailingBackslash) {
  // 服務路徑：Program Files 含空白，一定要整串包起來
  EXPECT_EQ(p::quote_windows_arg(L"C:\\Program Files\\VipleStream-Server\\tools\\viplestream-svc.exe"),
            L"\"C:\\Program Files\\VipleStream-Server\\tools\\viplestream-svc.exe\"");
  // 沒有空白也照樣加引號，呼叫端不必自己判斷
  EXPECT_EQ(p::quote_windows_arg(L"C:\\VipleStream"), L"\"C:\\VipleStream\"");
  // 結尾反斜線要加倍，否則會把結尾的引號逃逸掉
  EXPECT_EQ(p::quote_windows_arg(L"C:\\Program Files\\VipleStream-Server\\"),
            L"\"C:\\Program Files\\VipleStream-Server\\\\\"");
  // 路徑裡不可能有引號，但規則仍要正確
  EXPECT_EQ(p::quote_windows_arg(L"a\"b"), L"\"a\\\"b\"");
  EXPECT_EQ(p::quote_windows_arg(L""), L"\"\"");
}

TEST(SelfUpdatePolicyTimeout, OnlyStartingMayBeTerminated) {
  EXPECT_EQ(p::timeout_action("starting"), p::timeout_action_e::terminate);
  EXPECT_TRUE(p::timeout_left_running("starting") == false);

  // 已經開始動服務或檔案：不可以中途殺掉
  EXPECT_EQ(p::timeout_action("replacing"), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("restarting"), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("done"), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("failed"), p::timeout_action_e::leave_running);

  // 沒寫、讀不到、未知值：寧可留著讓它走完回滾
  EXPECT_EQ(p::timeout_action(""), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("whatever"), p::timeout_action_e::leave_running);
  EXPECT_TRUE(p::timeout_left_running("replacing"));
  EXPECT_TRUE(p::timeout_left_running(""));
}

TEST(SelfUpdatePolicyVrBackupName, MatchesOldTimestampPatternOnly) {
  EXPECT_TRUE(p::is_vr_old_backup_name("viple_openxr.dll.old-20261222023000"));
  EXPECT_TRUE(p::is_vr_old_backup_name("VkLayer_viple_dualgpu.dll.old-20261222023000-1"));
  EXPECT_TRUE(p::is_vr_old_backup_name("viple_openxr.dll.OLD-123"));
  EXPECT_TRUE(p::is_vr_old_backup_name("C:\\Program Files\\VipleStream-Server\\vr\\viple_openxr.dll.old-1"));
  EXPECT_TRUE(p::is_vr_old_backup_name("vr/dxvk/d3d11.dll.old-123-rb"));
  EXPECT_TRUE(p::is_vr_old_backup_name("vr/dxvk/d3d11.dll.old-20261222023000-rb-1"));
  EXPECT_TRUE(p::is_vr_old_backup_name("viple_openxr.dll.old-20261222023000-1-rb"));

  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-"));
  EXPECT_FALSE(p::is_vr_old_backup_name(".old-123"));
  EXPECT_FALSE(p::is_vr_old_backup_name("vr/.old-123"));
  EXPECT_FALSE(p::is_vr_old_backup_name(""));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-abc"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-123-"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-123--rb"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-123-1-2"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-123-rb-x"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-123-rb-rb"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-123-abc"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old123"));
}

TEST(SelfUpdatePolicyVrLockHelpers, NormalizesProcessAndModuleNames) {
  EXPECT_EQ(p::normalize_process_stem("C:\\Program Files (x86)\\Steam\\Steam.EXE"), "steam");
  EXPECT_EQ(p::normalize_process_stem("  steamwebhelper.exe\r\n"), "steamwebhelper");
  EXPECT_EQ(p::normalize_process_stem("vrserver"), "vrserver");
  EXPECT_EQ(p::normalize_process_stem("/usr/bin/vrmonitor"), "vrmonitor");

  EXPECT_TRUE(p::is_steam_client_process("steam.exe", "C:\\Program Files (x86)\\Steam\\steam.exe",
                                         "C:\\Program Files (x86)\\Steam"));
  EXPECT_TRUE(p::is_steam_client_process("STEAM.EXE", "c:/program files (x86)/steam/steam.exe",
                                         "C:\\Program Files (x86)\\Steam\\"));
  EXPECT_TRUE(p::is_steam_client_process("steam", "C:\\Steam\\bin\\..\\steam.exe", "C:\\Steam"));
  EXPECT_TRUE(p::is_steam_client_process("C:\\Program Files (x86)\\Steam\\steamwebhelper.exe",
                                         "C:\\Program Files (x86)\\Steam\\bin\\cef\\steamwebhelper.exe",
                                         "C:\\Program Files (x86)\\Steam"));
  // 只有名稱對不夠：路徑要在 Steam 安裝目錄底下（且比到目錄邊界）
  EXPECT_FALSE(p::is_steam_client_process("steam.exe", "", "C:\\Steam"));
  EXPECT_FALSE(p::is_steam_client_process("steam.exe", "C:\\Elsewhere\\steam.exe", "C:\\Steam"));
  EXPECT_FALSE(p::is_steam_client_process("steam.exe", "C:\\Steam2\\steam.exe", "C:\\Steam"));
  EXPECT_FALSE(p::is_steam_client_process("steam.exe", "C:\\Steam\\steam.exe", ""));
  EXPECT_FALSE(p::is_steam_client_process("steam.exe", "C:\\Steam", "C:\\Steam"));
  EXPECT_TRUE(p::is_steam_client_process("steam.exe", "C:\\Steam\\steam.exe", "C:\\Steam\\"));
  EXPECT_FALSE(p::is_steam_client_process("steamservice.exe", "C:\\Steam\\steamservice.exe", "C:\\Steam"));
  EXPECT_FALSE(p::is_steam_client_process("vrserver.exe", "C:\\Steam\\vrserver.exe", "C:\\Steam"));
  EXPECT_FALSE(p::is_steam_client_process("steam_game.exe", "C:\\Steam\\steam_game.exe", "C:\\Steam"));

  EXPECT_TRUE(p::is_path_under_directory("C:\\Steam\\sub\\file.dll", "C:\\Steam\\"));
  EXPECT_TRUE(p::is_path_under_directory("c:/STEAM/sub/file.dll", "C:\\Steam"));
  EXPECT_FALSE(p::is_path_under_directory("C:\\Steam", "C:\\Steam"));
  EXPECT_FALSE(p::is_path_under_directory("C:\\Steam2\\file.dll", "C:\\Steam"));
  EXPECT_FALSE(p::is_path_under_directory("", "C:\\Steam"));
  EXPECT_FALSE(p::is_path_under_directory("C:\\Steam\\file.dll", ""));

  EXPECT_TRUE(p::is_steamvr_process("vrserver.exe"));
  EXPECT_TRUE(p::is_steamvr_process("VRCompositor.EXE"));
  EXPECT_TRUE(p::is_steamvr_process("vrmonitor"));
  EXPECT_FALSE(p::is_steamvr_process("steam.exe"));
  EXPECT_FALSE(p::is_steamvr_process("vrclient.exe"));

  EXPECT_TRUE(p::is_vr_runtime_module_name("viple_openxr.dll"));
  EXPECT_TRUE(p::is_vr_runtime_module_name("C:\\Program Files\\VipleStream-Server\\vr\\VkLayer_viple_dualgpu.dll"));
  EXPECT_TRUE(p::is_vr_runtime_module_name("viple_openxr.dll.old-20261222"));
  EXPECT_TRUE(p::is_vr_runtime_module_name("C:/vr/VkLayer_viple_dualgpu.dll.OLD-20261222-1"));
  EXPECT_FALSE(p::is_vr_runtime_module_name("d3d11.dll"));
  EXPECT_FALSE(p::is_vr_runtime_module_name("other_openxr.dll"));
}

TEST(SelfUpdatePolicyVrLockDecision, DecidesReplaceOrAbort) {
  const std::string steam_dir = "C:\\Program Files (x86)\\Steam";

  // 未被鎖：正常整目錄替換
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = false;
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::replace_normal);
    EXPECT_FALSE(d.held_by_steam_only);
  }

  // 被鎖、只有 Steam 用戶端（名稱與路徑都在 Steam 安裝目錄）：就地替換
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.steam_install_dir = steam_dir;
    in.holders = {
      {"steam.exe", 1234, "C:\\Program Files (x86)\\Steam\\steam.exe"},
      {"steamwebhelper.exe", 2345, "C:\\Program Files (x86)\\Steam\\bin\\cef\\steamwebhelper.exe"},
    };
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::replace_in_place);
    EXPECT_TRUE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("Steam client"), std::string::npos);
  }

  // 被鎖、佔用者清單查不到（含已有 Steam 佔用者）：未知，中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = false;
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("holder list unavailable"), std::string::npos);
  }
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = false;
    in.steam_install_dir = steam_dir;
    in.holders = {{"steam.exe", 1234, "C:\\Program Files (x86)\\Steam\\steam.exe"}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("holder list unavailable"), std::string::npos);
  }

  // 被鎖、佔用者清單查得到但是空的（有鎖檔卻沒有人承認）：不確定，中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("no holding process"), std::string::npos);
  }

  // 被鎖、佔用者有 SteamVR 核心行程（即使同時有 steam.exe）：中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.steam_install_dir = steam_dir;
    in.holders = {
      {"steam.exe", 1234, "C:\\Program Files (x86)\\Steam\\steam.exe"},
      {"vrserver.exe", 4321, "C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR\\bin\\win64\\vrserver.exe"},
    };
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("vr files in use"), std::string::npos);
    EXPECT_NE(d.reason.find("SteamVR"), std::string::npos);
    EXPECT_NE(d.reason.find("vrserver"), std::string::npos);
  }
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.holders = {{"vrcompositor.exe", 4444, ""}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_NE(d.reason.find("vrcompositor"), std::string::npos);
  }

  // 被鎖、有 VR 遊戲或其他行程佔用（單獨或與 steam.exe 並存）：中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.steam_install_dir = steam_dir;
    in.holders = {
      {"steam.exe", 1234, "C:\\Program Files (x86)\\Steam\\steam.exe"},
      {"pong_waves_vr.exe", 5678, "C:\\Games\\Pong\\pong_waves_vr.exe"},
    };
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("pong_waves_vr.exe"), std::string::npos);
    EXPECT_NE(d.reason.find("5678"), std::string::npos);
  }

  // 被鎖、行程名稱是 steam，但 Path 讀不到／不在 Steam 安裝目錄（含目錄邊界）：中止，不可當成 Steam
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.steam_install_dir = steam_dir;
    in.holders = {{"steam.exe", 1234, ""}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("unknown"), std::string::npos);
  }
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.steam_install_dir = steam_dir;
    in.holders = {{"steam.exe", 1234, "C:\\Steam\\steam.exe"}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("steam.exe"), std::string::npos);
  }
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.steam_install_dir = steam_dir;
    in.holders = {{"steam.exe", 1234, "C:\\Program Files (x86)\\Steam2\\steam.exe"}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
  }
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.holders = {{"steam.exe", 1234, "C:\\Program Files (x86)\\Steam\\steam.exe"}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
  }

  // 被鎖、行程已消失／名稱讀不到：實務上 PowerShell 會送空名稱，一律當未知中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.holder_list_available = true;
    in.holders = {{"", 999, ""}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_NE(d.reason.find("unknown"), std::string::npos);
  }
}

TEST(SelfUpdatePolicy, AutoInstallWaitsADayAfterAFailedTry) {
  namespace p = self_update_policy;
  constexpr std::int64_t now = 1'800'000'000;
  EXPECT_TRUE(p::auto_install_allowed("", 0, "2.2.0", now));
  EXPECT_TRUE(p::auto_install_allowed("2.1.0", now - 60, "2.2.0", now));  // 上次試的是別版
  EXPECT_FALSE(p::auto_install_allowed("2.2.0", now - 60, "2.2.0", now));
  EXPECT_FALSE(p::auto_install_allowed("2.2.0", now - p::auto_retry_seconds + 1, "2.2.0", now));
  EXPECT_TRUE(p::auto_install_allowed("2.2.0", now - p::auto_retry_seconds, "2.2.0", now));
  EXPECT_TRUE(p::auto_install_allowed("2.2.0", now + 60, "2.2.0", now));  // 時鐘被調回去
  EXPECT_TRUE(p::auto_install_allowed("2.2.0", 0, "2.2.0", now));  // 檔案壞掉、讀不到時間
}

TEST(SelfUpdatePolicy, BadVersionIsNeverInstalledAutomatically) {
  const std::int64_t now = 1'800'000'000;
  EXPECT_FALSE(p::auto_install_allowed("", 0, "2.1.200", now, "2.1.200"));
  // 過了一天的重試期限也不裝同一個壞版本
  EXPECT_FALSE(p::auto_install_allowed("2.1.200", now - 10 * p::auto_retry_seconds, "2.1.200", now, "2.1.200"));
  // 下一版不受影響
  EXPECT_TRUE(p::auto_install_allowed("2.1.200", now, "2.1.201", now, "2.1.200"));
  EXPECT_TRUE(p::auto_install_allowed("", 0, "2.1.200", now, ""));
  EXPECT_FALSE(p::is_bad_version("", ""));
}

TEST(SelfUpdatePolicy, StalePackagesMatchOurFullFileNameOnly) {
  const char *keep = "VipleStream-Server-2.1.200-linux-x64.deb";
  EXPECT_FALSE(p::is_stale_server_package(keep, keep));
  EXPECT_TRUE(p::is_stale_server_package("VipleStream-Server-2.1.199-linux-x64.deb", keep));
  EXPECT_TRUE(p::is_stale_server_package("VipleStream-Server-2.1.199-linux-x64.tar.zst", keep));
  EXPECT_TRUE(p::is_stale_server_package("VipleStream-Server-2.1.199-windows-x64.zip", keep));
  EXPECT_FALSE(p::is_stale_server_package("VipleStream-Server-2.1.199-windows-x64.zip.bak", keep));
  EXPECT_FALSE(p::is_stale_server_package("my-VipleStream-Server-2.1.199-windows-x64.zip", keep));
  EXPECT_FALSE(p::is_stale_server_package("VipleStream-Server-backup-windows-x64.zip", keep));
  EXPECT_FALSE(p::is_stale_server_package("VipleStream-Server--linux-x64.deb", keep));
  EXPECT_FALSE(p::is_stale_server_package("self_update.sh", keep));
  EXPECT_FALSE(p::is_stale_server_package("", keep));
}

TEST(SelfUpdatePolicySystemd, UnitFromCgroup) {
  const auto svc = p::systemd_unit_from_cgroup("0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-app.viplestream.server.service\n");
  EXPECT_EQ(svc.name, "app-app.viplestream.server.service");
  EXPECT_TRUE(svc.user);
  const auto sys = p::systemd_unit_from_cgroup("0::/system.slice/viplestream.service\n");
  EXPECT_EQ(sys.name, "viplestream.service");
  EXPECT_FALSE(sys.user);
  // 終端機、桌面選單開的：最後一段是 scope，就算上層有 user@1000.service
  EXPECT_TRUE(p::systemd_unit_from_cgroup("0::/user.slice/user-1000.slice/user@1000.service/app.slice/vte-spawn-1.scope\n").name.empty());
  EXPECT_TRUE(p::systemd_unit_from_cgroup("0::/user.slice/user-1000.slice/session-3.scope\n").name.empty());
  // v1／混合模式
  EXPECT_EQ(p::systemd_unit_from_cgroup("12:cpu:/x.service\n1:name=systemd:/system.slice/a.service\n").name, "a.service");
  // 桌面替每個程式開的臨時單元：名稱認得出來，會不會重啟由下一步判斷
  EXPECT_EQ(p::systemd_unit_from_cgroup("0::/user.slice/user@1000.service/app.slice/app-x\\x2dy@ab12.service").name, "app-x\\x2dy@ab12.service");
  EXPECT_TRUE(p::systemd_unit_from_cgroup("0::/a'b.service\n").name.empty());
  EXPECT_TRUE(p::systemd_unit_from_cgroup("0::/\n").name.empty());
  EXPECT_TRUE(p::systemd_unit_from_cgroup("").name.empty());
}

TEST(SelfUpdatePolicySystemd, OnlyTheRestartedMainProcessMayJustExit) {
  EXPECT_TRUE(p::systemd_restarts_main_pid("MainPID=42\nRestart=always\n", 42));
  EXPECT_TRUE(p::systemd_restarts_main_pid("Restart=on-success\nMainPID=42", 42));
  EXPECT_FALSE(p::systemd_restarts_main_pid("MainPID=41\nRestart=always\n", 42));  // 繼承環境變數的子行程
  EXPECT_FALSE(p::systemd_restarts_main_pid("MainPID=42\nRestart=no\n", 42));      // 桌面的臨時單元
  EXPECT_FALSE(p::systemd_restarts_main_pid("MainPID=42\nRestart=on-failure\n", 42));
  EXPECT_FALSE(p::systemd_restarts_main_pid("", 42));
  EXPECT_FALSE(p::systemd_restarts_main_pid("MainPID=x\nRestart=always\n", 42));
  EXPECT_FALSE(p::systemd_restarts_main_pid("MainPID=0\nRestart=always\n", 0));
}

TEST(SelfUpdatePolicy, WindowsUpdaterExitText) {
  EXPECT_NE(p::windows_updater_exit_text(9).find("already in progress"), std::string_view::npos);
  EXPECT_NE(p::windows_updater_exit_text(10).find("does not start"), std::string_view::npos);
  for (const unsigned long code : {0UL, 1UL, 2UL, 3UL, 4UL, 5UL, 6UL, 7UL, 8UL, 11UL, 0xC0000409UL}) {
    EXPECT_TRUE(p::windows_updater_exit_text(code).empty()) << code;
  }
}

TEST(SelfUpdatePolicy, SwapRecordNeedsRestore) {
  const std::string begin = "V1\t20261223\t\nF\tC:\\a\\S\t1|2\nR\tC:\\a\\S\tC:\\a\\S.old\n";
  EXPECT_FALSE(p::swap_record_needs_restore(""));
  EXPECT_TRUE(p::swap_record_needs_restore(begin));  // 路徑裡的 S 不是標記
  EXPECT_FALSE(p::swap_record_needs_restore(begin + "S\t\t\n"));
  EXPECT_TRUE(p::swap_record_needs_restore(begin + "S\t\t\n\nU\t\t\n"));
  EXPECT_TRUE(p::swap_record_needs_restore(begin + "\nU\t\t\n\nG\tC:\\a\\x.exe\t1|2\n"));
  // 啟動新版的那一行不影響要不要還原
  EXPECT_TRUE(p::swap_record_needs_restore(begin + "T\t2.1.200\t2.1.200\n"));
  EXPECT_FALSE(p::swap_record_needs_restore(begin + "T\t2.1.200\t2.1.200\nS\t\t\n"));
}

TEST(SelfUpdatePolicy, SwapRecordConfirmedOnlyByTheVersionItStarted) {
  const std::string begin = "V1\t20261223\t\nF\tC:\\a\\T\t1|2\nR\tC:\\a\\T\tC:\\a\\T.old\n";
  const std::string started = begin + "T\t2.1.200\t2.1.200\n";
  EXPECT_TRUE(p::swap_record_confirmed_by(started, "2.1.200"));
  EXPECT_FALSE(p::swap_record_confirmed_by(started, "2.1.20"));
  EXPECT_FALSE(p::swap_record_confirmed_by(started, "2.1.199"));  // 還在跑舊版
  EXPECT_FALSE(p::swap_record_confirmed_by(started, ""));
  // 看的是新版自己報的版號，不是檔名上的
  EXPECT_TRUE(p::swap_record_confirmed_by(begin + "T\t\t2.1.200\n", "2.1.200"));
  EXPECT_FALSE(p::swap_record_confirmed_by(begin + "T\t2.1.200\t\n", "2.1.200"));
  // 檔案換到一半就中斷：新舊混雜，記錄還要用來還原
  EXPECT_FALSE(p::swap_record_confirmed_by(begin, "2.1.200"));
  EXPECT_FALSE(p::swap_record_confirmed_by(begin + "T\t2.1.200\t2.1.200", "2.1.200"));
  // 決定要換回去、還沒做完
  EXPECT_FALSE(p::swap_record_confirmed_by(started + "\nU\t\t\n", "2.1.200"));
  EXPECT_FALSE(p::swap_record_confirmed_by(started + "\nU\t\t\n\nG\tC:\\a\\x.exe\t1|2\n", "2.1.200"));
  // 已經結掉了、沒有記錄
  EXPECT_FALSE(p::swap_record_confirmed_by(started + "S\t\t\n", "2.1.200"));
  EXPECT_FALSE(p::swap_record_confirmed_by("", "2.1.200"));
}

TEST(SelfUpdatePolicyLinuxHelperExit, ClassifiesEveryDocumentedCode) {
  EXPECT_EQ(p::linux_helper_exit(0), p::linux_helper_exit_e::ok);
  EXPECT_EQ(p::linux_helper_exit(2), p::linux_helper_exit_e::failed);
  EXPECT_EQ(p::linux_helper_exit(3), p::linux_helper_exit_e::interrupted);
  EXPECT_EQ(p::linux_helper_exit(4), p::linux_helper_exit_e::rejected);
  EXPECT_EQ(p::linux_helper_exit(5), p::linux_helper_exit_e::installed_not_starting);
  EXPECT_EQ(p::linux_helper_exit(6), p::linux_helper_exit_e::rolled_back_not_stable);
  EXPECT_EQ(p::linux_helper_exit(7), p::linux_helper_exit_e::cannot_install);
  for (const int code : {1, -1, 8, 126, 127, 137}) {
    EXPECT_EQ(p::linux_helper_exit(code), p::linux_helper_exit_e::unknown) << code;
  }
}

TEST(SelfUpdatePolicyLinuxHelperExit, ManagedHelperFailureLeavesPreRestartErrorsToServer) {
  // helper 自己寫結果的：0（成功）、-2（交接）、6（重啟失敗且舊版本來不穩）
  EXPECT_FALSE(p::managed_helper_failure_needs_result(0));
  EXPECT_FALSE(p::managed_helper_failure_needs_result(p::managed_helper_handed_off));
  EXPECT_FALSE(p::managed_helper_failure_needs_result(6));
  // 重啟前就失敗：helper 不寫 self_update.result，server 要補寫
  for (const int code : {1, 2, 3, 4, 5, 7, 8, 126, 127, -1}) {
    EXPECT_TRUE(p::managed_helper_failure_needs_result(code)) << code;
  }
}

TEST(SelfUpdatePolicyBadVersion, ParsesOldAndNewRecords) {
  // 舊格式兩欄：沒有原因，當成 start（裝了起不來）
  {
    const auto r = p::parse_bad_version_record("2.1.200 1800000000");
    EXPECT_EQ(r.version, "2.1.200");
    EXPECT_EQ(r.reason, p::bad_reason_e::start);
  }
  {
    const auto r = p::parse_bad_version_record("  2.1.200\t1800000000\r\n");
    EXPECT_EQ(r.version, "2.1.200");
    EXPECT_EQ(r.reason, p::bad_reason_e::start);
  }
  {
    const auto r = p::parse_bad_version_record("2.1.201 1800000001 install\n");
    EXPECT_EQ(r.version, "2.1.201");
    EXPECT_EQ(r.reason, p::bad_reason_e::install);
  }
  {
    const auto r = p::parse_bad_version_record("2.1.202 1800000002 start");
    EXPECT_EQ(r.version, "2.1.202");
    EXPECT_EQ(r.reason, p::bad_reason_e::start);
  }
  {
    // 不認得的原因退回 start；只讀第一欄版號
    const auto r = p::parse_bad_version_record("2.1.203 1800000003 future-reason");
    EXPECT_EQ(r.version, "2.1.203");
    EXPECT_EQ(r.reason, p::bad_reason_e::start);
  }
  EXPECT_TRUE(p::parse_bad_version_record("").version.empty());
  EXPECT_TRUE(p::parse_bad_version_record("   \n").version.empty());
  EXPECT_EQ(p::parse_bad_version_record("").reason, p::bad_reason_e::start);
}

TEST(SelfUpdatePolicyBadVersion, FormatsAndRoundTrips) {
  const std::string start_line = p::format_bad_version_record("2.1.200", p::bad_reason_e::start, 1800000000);
  EXPECT_EQ(start_line, "2.1.200 1800000000 start");
  const auto start = p::parse_bad_version_record(start_line);
  EXPECT_EQ(start.version, "2.1.200");
  EXPECT_EQ(start.reason, p::bad_reason_e::start);

  const std::string install_line = p::format_bad_version_record("2.1.201", p::bad_reason_e::install, 1800000001);
  EXPECT_EQ(install_line, "2.1.201 1800000001 install");
  const auto install = p::parse_bad_version_record(install_line);
  EXPECT_EQ(install.version, "2.1.201");
  EXPECT_EQ(install.reason, p::bad_reason_e::install);

  // 版號含空白只取第一段，避免多欄；空版號不輸出
  EXPECT_EQ(p::format_bad_version_record("2.1.202 extra", p::bad_reason_e::install, 5), "2.1.202 5 install");
  EXPECT_TRUE(p::format_bad_version_record("", p::bad_reason_e::start, 5).empty());
  EXPECT_TRUE(p::format_bad_version_record(" \t", p::bad_reason_e::start, 5).empty());
}

TEST(SelfUpdatePolicy, LastNonemptyLineKeepsFailureReason) {
  EXPECT_EQ(p::last_nonempty_line("first\nsecond\n"), "second");
  EXPECT_EQ(p::last_nonempty_line("only"), "only");
  EXPECT_EQ(p::last_nonempty_line("a\r\n  b with spaces  \r\n\r\n\n"), "b with spaces");
  EXPECT_EQ(p::last_nonempty_line("   \n\t\n"), "");
  EXPECT_EQ(p::last_nonempty_line(""), "");

  const std::string long_line = std::string(40, 'x');
  EXPECT_EQ(p::last_nonempty_line("x\n" + long_line + "\n", 10), "xxxxxxx...");
  EXPECT_EQ(p::last_nonempty_line(long_line, 3), "xxx");
  EXPECT_EQ(p::last_nonempty_line("line", 0), "");
  EXPECT_EQ(p::last_nonempty_line("x\n" + long_line, 40), long_line);
}
