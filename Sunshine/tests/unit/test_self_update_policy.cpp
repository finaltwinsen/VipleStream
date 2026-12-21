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

  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old"));
  EXPECT_FALSE(p::is_vr_old_backup_name("viple_openxr.dll.old-"));
  EXPECT_FALSE(p::is_vr_old_backup_name(".old-123"));
  EXPECT_FALSE(p::is_vr_old_backup_name("vr/.old-123"));
  EXPECT_FALSE(p::is_vr_old_backup_name(""));
}

TEST(SelfUpdatePolicyVrLockHelpers, NormalizesProcessAndModuleNames) {
  EXPECT_EQ(p::normalize_process_stem("C:\\Program Files (x86)\\Steam\\Steam.EXE"), "steam");
  EXPECT_EQ(p::normalize_process_stem("  steamwebhelper.exe\r\n"), "steamwebhelper");
  EXPECT_EQ(p::normalize_process_stem("vrserver"), "vrserver");
  EXPECT_EQ(p::normalize_process_stem("/usr/bin/vrmonitor"), "vrmonitor");

  EXPECT_TRUE(p::is_steam_client_process("steam.exe"));
  EXPECT_TRUE(p::is_steam_client_process("STEAM.EXE"));
  EXPECT_TRUE(p::is_steam_client_process("steam"));
  EXPECT_TRUE(p::is_steam_client_process("C:\\Program Files (x86)\\Steam\\steamwebhelper.exe"));
  EXPECT_FALSE(p::is_steam_client_process("steamservice.exe"));
  EXPECT_FALSE(p::is_steam_client_process("vrserver.exe"));
  EXPECT_FALSE(p::is_steam_client_process("steam_game.exe"));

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
  // 未被鎖：正常整目錄替換
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = false;
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::replace_normal);
    EXPECT_FALSE(d.held_by_steam_only);
  }

  // 被鎖、只有 steam.exe（或 steam.exe + steamwebhelper.exe）：就地替換
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.module_list_available = true;
    in.module_holders = {{"steam.exe", 1234}, {"steamwebhelper.exe", 2345}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::replace_in_place);
    EXPECT_TRUE(d.held_by_steam_only);
  }

  // 被鎖、SteamVR 在跑（即使同時有 steam.exe）：中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.module_list_available = true;
    in.running_steamvr = {"vrserver.exe", "vrcompositor.exe", "vrmonitor.exe"};
    in.module_holders = {{"steam.exe", 1234}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("vr files in use"), std::string::npos);
    EXPECT_NE(d.reason.find("vrserver"), std::string::npos);
  }

  // 被鎖、有 VR 遊戲或不明行程載入（單獨或與 steam.exe 並存）：中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.module_list_available = true;
    in.module_holders = {{"steam.exe", 1234}, {"pong_waves_vr.exe", 5678}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_FALSE(d.held_by_steam_only);
    EXPECT_NE(d.reason.find("pong_waves_vr.exe"), std::string::npos);
    EXPECT_NE(d.reason.find("5678"), std::string::npos);
  }
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.module_list_available = true;
    in.module_holders = {{"", 999}};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_NE(d.reason.find("unknown"), std::string::npos);
  }

  // 被鎖、拿不到模組清單且無 SteamVR：保守放行就地替換
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.module_list_available = false;
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::replace_in_place);
    EXPECT_FALSE(d.held_by_steam_only);
  }

  // 被鎖、拿不到模組清單但有 vrserver／vrcompositor：中止
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.module_list_available = false;
    in.running_steamvr = {"vrcompositor"};
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::abort);
    EXPECT_NE(d.reason.find("vrcompositor"), std::string::npos);
  }

  // 被鎖、模組清單讀得到但沒找到佔用者且無 SteamVR：保守放行就地替換
  {
    p::vr_lock_inputs_t in;
    in.vr_files_locked = true;
    in.module_list_available = true;
    const auto d = p::decide_vr_lock(in);
    EXPECT_EQ(d.action, p::vr_lock_action_e::replace_in_place);
    EXPECT_FALSE(d.held_by_steam_only);
  }
}
