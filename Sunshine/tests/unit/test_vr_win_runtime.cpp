/**
 * @file tests/unit/test_vr_win_runtime.cpp
 * @brief Test src/vr/vr_win_runtime_policy.h（異色瞳 Windows M1：設定鍵、遊戲表、隨附檔查找、行程歸屬、要不要走 runtime 路徑）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>

// local imports
#include <src/vr/vr_win_runtime_policy.h>

namespace wr = vr::win_runtime;
namespace fs = std::filesystem;

namespace {
  /// 假的檔案系統：只有 set 裡的路徑存在（比字串，跟 find_assets 組出來的寫法一致）
  wr::exists_fn fake_fs(const std::set<std::wstring> &files) {
    return [files](const fs::path &p) {
      return files.count(p.wstring()) != 0;
    };
  }

  const fs::path kExe = L"C:\\Program Files\\VipleStream-Server";

  std::set<std::wstring> full_set() {
    const std::wstring v = (kExe / L"vr").wstring();
    return {
      v + L"\\viple_openxr.json",
      v + L"\\viple_openxr.dll",
      v + L"\\opencomposite\\bin\\vrclient_x64.dll",
      v + L"\\dxvk\\d3d11.dll",
      v + L"\\dxvk\\dxgi.dll",
      v + L"\\VkLayer_viple_dualgpu.dll",
      (kExe / L"vr_bgra_to_nv12.ptx").wstring(),
    };
  }

  wr::decision_inputs_t good_inputs() {
    wr::decision_inputs_t in;
    in.mode_enabled = true;
    in.pcvr = true;
    in.steam_appid = 488310;
    in.game = wr::find_game(488310);
    in.hevc = true;
    in.assets_ok = true;
    in.ptx_ok = true;
    return in;
  }
}  // namespace

TEST(VrWinRuntime, ParseMode) {
  EXPECT_EQ(wr::parse_mode("auto"), std::optional<wr::mode_e>(wr::mode_e::automatic));
  EXPECT_EQ(wr::parse_mode("enabled"), std::optional<wr::mode_e>(wr::mode_e::enabled));
  EXPECT_EQ(wr::parse_mode("disabled"), std::optional<wr::mode_e>(wr::mode_e::disabled));
  EXPECT_FALSE(wr::parse_mode("Auto").has_value());
  EXPECT_FALSE(wr::parse_mode("Enabled").has_value());
  EXPECT_FALSE(wr::parse_mode("on").has_value());
  EXPECT_FALSE(wr::parse_mode("").has_value());
}

TEST(VrWinRuntime, GameTable) {
  const wr::game_t *g = wr::find_game(488310);
  ASSERT_NE(g, nullptr);
  EXPECT_TRUE(g->dxvk);
  EXPECT_FALSE(g->hide_nvidia_gpu);  // 桌球：不偽裝成 AMD，否則球桌變白
  EXPECT_EQ(wr::find_game(0), nullptr);
  EXPECT_EQ(wr::find_game(250820), nullptr);  // SteamVR 本身不在表上
}

TEST(VrWinRuntime, DxvkLogNames) {
  const wr::game_t *g = wr::find_game(488310);
  ASSERT_NE(g, nullptr);
  const auto names = wr::dxvk_log_names(*g);
  ASSERT_EQ(names.size(), 2u);
  EXPECT_EQ(names[0], L"pong_waves_vr_d3d11.log");
  EXPECT_EQ(names[1], L"pong_waves_vr_dxgi.log");
  wr::game_t no_dxvk {1, "x", false, false, "", "x"};
  EXPECT_TRUE(wr::dxvk_log_names(no_dxvk).empty());
  wr::game_t bad {1, "x", true, false, "", "..\\x"};
  EXPECT_TRUE(wr::dxvk_log_names(bad).empty());
  wr::game_t empty {1, "x", true, false, "", ""};
  EXPECT_TRUE(wr::dxvk_log_names(empty).empty());
}

TEST(VrWinRuntime, GameExeDir) {
#ifndef _WIN32
  GTEST_SKIP() << "Windows path semantics: other platforms do not treat a backslash as a separator";
#endif
  const fs::path install = L"D:\\Steam\\steamapps\\common\\Game";
  wr::game_t g {1, "x", true, false, "", "x"};
  EXPECT_EQ(wr::game_exe_dir(install, g), install);
  g.exe_subdir = "bin\\win64";
  EXPECT_EQ(wr::game_exe_dir(install, g), install / L"bin\\win64");
  g.exe_subdir = "Proj/Binaries/Win64";
  EXPECT_EQ(wr::game_exe_dir(install, g), install / L"Proj" / L"Binaries" / L"Win64");
  g.exe_subdir = ".";
  EXPECT_EQ(wr::game_exe_dir(install, g), install);
  g.exe_subdir = "..\\other";
  EXPECT_TRUE(wr::game_exe_dir(install, g).empty());
  g.exe_subdir = "C:\\Windows";
  EXPECT_TRUE(wr::game_exe_dir(install, g).empty());
  g.exe_subdir = "\\Windows";
  EXPECT_TRUE(wr::game_exe_dir(install, g).empty());
  g.exe_subdir = "";
  EXPECT_TRUE(wr::game_exe_dir(fs::path(), g).empty());
}

TEST(VrWinRuntime, FindAssetsAllPresent) {
#ifndef _WIN32
  GTEST_SKIP() << "Windows path semantics: other platforms do not treat a backslash as a separator";
#endif
  const auto r = wr::find_assets(kExe, true, true, fake_fs(full_set()));
  ASSERT_TRUE(r.ok) << r.why;
  EXPECT_EQ(r.assets.runtime_json, kExe / L"vr" / L"viple_openxr.json");
  EXPECT_EQ(r.assets.opencomposite_dir, kExe / L"vr" / L"opencomposite");
  EXPECT_EQ(r.assets.dxvk_d3d11, kExe / L"vr" / L"dxvk" / L"d3d11.dll");
  EXPECT_EQ(r.assets.layer_dll, kExe / L"vr" / L"VkLayer_viple_dualgpu.dll");
}

TEST(VrWinRuntime, FindAssetsOptionalParts) {
#ifndef _WIN32
  GTEST_SKIP() << "Windows path semantics: other platforms do not treat a backslash as a separator";
#endif
  auto files = full_set();
  files.erase((kExe / L"vr" / L"dxvk" / L"d3d11.dll").wstring());
  files.erase((kExe / L"vr" / L"VkLayer_viple_dualgpu.dll").wstring());
  // 不要 DXVK、不要 layer：缺了也算齊
  const auto r = wr::find_assets(kExe, false, false, fake_fs(files));
  ASSERT_TRUE(r.ok) << r.why;
  EXPECT_TRUE(r.assets.dxvk_d3d11.empty());
  EXPECT_TRUE(r.assets.layer_dll.empty());
  // 要 DXVK：缺 d3d11.dll
  const auto r2 = wr::find_assets(kExe, true, false, fake_fs(files));
  EXPECT_FALSE(r2.ok);
  EXPECT_NE(r2.why.find("d3d11.dll"), std::string::npos);
  EXPECT_EQ(r2.why.find("dxgi.dll"), std::string::npos);
  // 要 layer：缺 layer
  const auto r3 = wr::find_assets(kExe, false, true, fake_fs(files));
  EXPECT_FALSE(r3.ok);
  EXPECT_NE(r3.why.find("VkLayer"), std::string::npos);
}

TEST(VrWinRuntime, FindAssetsSkipsOpenCompositeForOpenXrNative) {
#ifndef _WIN32
  GTEST_SKIP() << "Windows path semantics: other platforms do not treat a backslash as a separator";
#endif
  auto files = full_set();
  files.erase((kExe / L"vr" / L"opencomposite" / L"bin" / L"vrclient_x64.dll").wstring());
  // 一般 OpenVR 遊戲缺 vrclient_x64.dll 會失敗
  const auto ovr = wr::find_assets(kExe, true, false, true, fake_fs(files));
  EXPECT_FALSE(ovr.ok);
  EXPECT_NE(ovr.why.find("vrclient_x64.dll"), std::string::npos);
  // OpenXR 原生遊戲（need_opencomposite=false）不檢查 vrclient_x64.dll，opencomposite_dir 留空
  const auto oxr = wr::find_assets(kExe, true, false, false, fake_fs(files));
  ASSERT_TRUE(oxr.ok) << oxr.why;
  EXPECT_TRUE(oxr.assets.opencomposite_dir.empty());
  EXPECT_EQ(oxr.assets.runtime_json, kExe / L"vr" / L"viple_openxr.json");
  EXPECT_EQ(oxr.assets.dxvk_d3d11, kExe / L"vr" / L"dxvk" / L"d3d11.dll");
}

TEST(VrWinRuntime, FindAssetsMissingCore) {
  const auto none = wr::find_assets(kExe, false, false, fake_fs({}));
  EXPECT_FALSE(none.ok);
  EXPECT_NE(none.why.find("viple_openxr.json"), std::string::npos);
  EXPECT_NE(none.why.find("vrclient_x64.dll"), std::string::npos);
  EXPECT_FALSE(wr::find_assets(fs::path(), false, false, fake_fs(full_set())).ok);
}

TEST(VrWinRuntime, FindPtx) {
  EXPECT_EQ(wr::find_ptx(kExe, fake_fs(full_set())), kExe / L"vr_bgra_to_nv12.ptx");
  EXPECT_EQ(wr::find_ptx(kExe, fake_fs({(kExe / L"vr" / L"vr_bgra_to_nv12.ptx").wstring()})), kExe / L"vr" / L"vr_bgra_to_nv12.ptx");
  EXPECT_TRUE(wr::find_ptx(kExe, fake_fs({})).empty());
  EXPECT_TRUE(wr::find_ptx(fs::path(), fake_fs(full_set())).empty());
}

TEST(VrWinRuntime, ImageUnder) {
  const std::wstring dir = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Eleven Table Tennis VR";
  EXPECT_TRUE(wr::image_under(dir + L"\\pong_waves_vr.exe", dir));
  EXPECT_TRUE(wr::image_under(L"c:\\program files (x86)\\steam\\steamapps\\common\\eleven table tennis vr\\x\\y.exe", dir));
  EXPECT_TRUE(wr::image_under(dir + L"\\a.exe", dir + L"\\"));
  EXPECT_FALSE(wr::image_under(dir + L" Demo\\a.exe", dir));  // 同前綴的別的資料夾
  EXPECT_FALSE(wr::image_under(dir, dir));
  EXPECT_FALSE(wr::image_under(L"C:\\Windows\\explorer.exe", dir));
  EXPECT_FALSE(wr::image_under(L"", dir));
  EXPECT_FALSE(wr::image_under(dir + L"\\a.exe", L""));
}

TEST(VrWinRuntime, SteamClientIsNotTheGame) {  // §VR-STEAM-NOT-GAME
  EXPECT_TRUE(wr::steam_client_image(L"C:\\Program Files (x86)\\Steam\\steam.exe"));
  EXPECT_TRUE(wr::steam_client_image(L"D:/Steam/bin/cef/cef.win7x64/SteamWebHelper.EXE"));
  EXPECT_TRUE(wr::steam_client_image(L"gameoverlayui64.exe"));
  EXPECT_FALSE(wr::steam_client_image(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Eleven Table Tennis VR\\pong_waves_vr.exe"));
  EXPECT_FALSE(wr::steam_client_image(L"C:\\Steam\\steamapps\\common\\X\\steam.exe\\game.exe"));  // 只看檔名，不看資料夾
  EXPECT_FALSE(wr::steam_client_image(L"C:\\x\\steamtours.exe"));
  EXPECT_FALSE(wr::steam_client_image(L"C:\\x\\notsteam.exe"));
  EXPECT_FALSE(wr::steam_client_image(L""));  // 查不到映像：照舊當成可能是遊戲
}

TEST(VrWinRuntime, ClassifyWaitFailure) {
  EXPECT_EQ(wr::classify_wait_failure(false, false), wr::wait_fail_e::host_action_required);
  EXPECT_EQ(wr::classify_wait_failure(false, true), wr::wait_fail_e::host_action_required);  // 只在最後一次掃描才出現：算 Steam 還在處理
  EXPECT_EQ(wr::classify_wait_failure(true, false), wr::wait_fail_e::game_exited);
  EXPECT_EQ(wr::classify_wait_failure(true, true), wr::wait_fail_e::runtime_not_connected);
  EXPECT_STRNE(wr::wait_failure_name(wr::wait_fail_e::game_exited), "?");
  const std::string timeout_msg = wr::wait_failure_name(wr::wait_fail_e::host_action_required);
  EXPECT_EQ(timeout_msg.find("waiting for the user"), std::string::npos);
  EXPECT_NE(timeout_msg.find("90 s"), std::string::npos);
}

TEST(VrWinRuntime, DecideOk) {
  const auto d = wr::decide(good_inputs());
  EXPECT_TRUE(d.use);
  EXPECT_EQ(d.reason, "ok");
}

TEST(VrWinRuntime, DecideRefusals) {
  struct Case {
    const char *name;
    void (*mutate)(wr::decision_inputs_t &);
    const char *needle;
  };
  const Case cases[] = {
    {"disabled", [](wr::decision_inputs_t &in) { in.mode_enabled = false; }, "disabled"},
    {"not pcvr", [](wr::decision_inputs_t &in) { in.pcvr = false; }, "PCVR"},
    {"bench", [](wr::decision_inputs_t &in) { in.bench = true; }, "network test"},
    {"no appid", [](wr::decision_inputs_t &in) { in.steam_appid = 0; in.game = nullptr; }, "no Steam appid"},
    {"direct", [](wr::decision_inputs_t &in) { in.direct_shortcut = true; }, "direct"},
    {"not listed", [](wr::decision_inputs_t &in) { in.steam_appid = 123; in.game = nullptr; }, "not in the Windows runtime game list"},
    {"h264", [](wr::decision_inputs_t &in) { in.hevc = false; }, "neither HEVC nor AV1"},
    // §VR-WIN-AV1：AV1 要編碼卡有 AV1 NVENC；沒有或查不到都照舊走 SteamVR
    {"av1 no gpu", [](wr::decision_inputs_t &in) { in.hevc = false; in.av1 = true; in.av1_gpu = 0; }, "has no AV1"},
    {"av1 unknown", [](wr::decision_inputs_t &in) { in.hevc = false; in.av1 = true; in.av1_gpu = -1; in.av1_gpu_why = "cuInit failed"; }, "cuInit failed"},
    // §VR-WIN-DUAL（M2）：一卡一眼只收 HEVC（HEVC 的一卡一眼見 test_vr_dualgpu_win.cpp）
    {"dual av1", [](wr::decision_inputs_t &in) { in.hevc = false; in.av1 = true; in.av1_gpu = 1; in.dual_eye = true; }, "needs HEVC"},
    {"assets", [](wr::decision_inputs_t &in) { in.assets_ok = false; in.assets_why = "missing vr\\viple_openxr.json"; }, "viple_openxr.json"},
    {"ptx", [](wr::decision_inputs_t &in) { in.ptx_ok = false; }, "ptx"},
    {"steamvr", [](wr::decision_inputs_t &in) { in.steamvr_running = true; }, "SteamVR is running"},
  };
  for (const Case &c : cases) {
    auto in = good_inputs();
    c.mutate(in);
    const auto d = wr::decide(in);
    EXPECT_FALSE(d.use) << c.name;
    EXPECT_NE(d.reason.find(c.needle), std::string::npos) << c.name << ": " << d.reason;
  }
}

TEST(VrWinRuntime, DecideAv1WithAv1Gpu) {
  auto in = good_inputs();
  in.hevc = false;
  in.av1 = true;
  in.av1_gpu = 1;
  const auto d = wr::decide(in);
  EXPECT_TRUE(d.use);
  EXPECT_EQ(d.reason, "ok");
}

TEST(VrWinRuntime, DecideHevcIgnoresAv1Gpu) {
  // HEVC 場次不看 AV1 能力（沒查過＝-1 也照走）
  auto in = good_inputs();
  in.av1_gpu = -1;
  EXPECT_TRUE(wr::decide(in).use);
}

TEST(VrWinRuntime, DecideDisabledWinsOverEverything) {
  // 設定鍵關著時，其他條件怎樣都不走（也不必去查檔案與行程）
  wr::decision_inputs_t in;
  in.steamvr_running = true;
  const auto d = wr::decide(in);
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("disabled"), std::string::npos);
}

TEST(VrWinRuntime, DecideAutoRejectReason) {
  auto in = good_inputs();
  in.steam_appid = 999999;
  in.game = nullptr;
  in.game_why = "D3D12";
  const auto d = wr::decide(in);
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("D3D12"), std::string::npos) << d.reason;
}

TEST(VrWinRuntime, NoGameIsRejectedByAppid) {
  // §DUAL-RULES：原本寫死拒絕的 Half-Life: Alyx 照一般遊戲探測；起不來由啟動後的偵測處理
  const auto rg = wr::resolve_game(546560, L"C:\\Steam\\Half-Life Alyx", true, [](const std::filesystem::path &) {
    return vr::win_game_probe::result_t {true, "ok", "game/bin/win64", "hlvr", "d3d11", true, true, false};
  });
  ASSERT_TRUE(rg);
  auto in = good_inputs();
  in.steam_appid = 546560;
  in.game = rg.game();
  EXPECT_TRUE(wr::decide(in).use);
}

TEST(VrWinRuntime, IdleSteamVrStartedByUsDoesNotBlockRuntime) {
  // 使用者自己的 SteamVR（未帶 VipleStream 標記）：照舊擋下，絕不關閉
  {
    auto in = good_inputs();
    in.steamvr_running = true;
    in.steamvr_started_by_us = false;
    in.steamvr_active_session = false;
    EXPECT_TRUE(wr::steamvr_blocks_runtime(in));
    const auto d = wr::decide(in);
    EXPECT_FALSE(d.use);
    EXPECT_NE(d.reason.find("SteamVR is running"), std::string::npos);
  }
  // 仍有活躍的 VipleStream SteamVR 場次：照舊擋下
  {
    auto in = good_inputs();
    in.steamvr_running = true;
    in.steamvr_started_by_us = true;
    in.steamvr_active_session = true;
    EXPECT_TRUE(wr::steamvr_blocks_runtime(in));
    const auto d = wr::decide(in);
    EXPECT_FALSE(d.use);
    EXPECT_NE(d.reason.find("active VipleStream session"), std::string::npos);
  }
  // 上一場留下的閒置 SteamVR（由 VipleStream 啟動且無活躍場次）：不擋 runtime／dual 路徑（precheck 會請它退出）
  {
    auto in = good_inputs();
    in.steamvr_running = true;
    in.steamvr_started_by_us = true;
    in.steamvr_active_session = false;
    EXPECT_FALSE(wr::steamvr_blocks_runtime(in));
    EXPECT_TRUE(wr::decide(in).use);
    in.dual_eye = true;
    EXPECT_TRUE(wr::decide(in).use);
  }
  // SteamVR 沒在跑：無論其他旗標為何都不擋
  {
    auto in = good_inputs();
    in.steamvr_running = false;
    in.steamvr_started_by_us = true;
    in.steamvr_active_session = true;
    EXPECT_FALSE(wr::steamvr_blocks_runtime(in));
    EXPECT_TRUE(wr::decide(in).use);
  }
}

TEST(VrWinRuntime, DecideStopSteamvr) {
  wr::stop_steamvr_inputs_t base;
  base.steamvr_running = true;
  base.runtime_needed = true;

  // vrForce=1：沒有其他 VR 場次就可以收掉（不需要 leftover watch）
  {
    auto in = base;
    in.force = true;
    const auto d = wr::decide_stop_steamvr(in);
    EXPECT_TRUE(d.stop);
    EXPECT_STREQ(d.reason, "force");
    // 有另一個 client 的 VR 場次在跑：不收
    in.other_vr_session = true;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
  }
  // 沒帶 vrForce、也沒有 leftover watch：維持現在的行為
  EXPECT_FALSE(wr::decide_stop_steamvr(base).stop);

  // leftover watch 還在進行、SteamVR 是 watch 開始之後才啟動、沒有實體頭盔在用：可以收掉
  {
    auto in = base;
    in.leftover_watch = true;
    in.steamvr_after_watch = true;
    const auto d = wr::decide_stop_steamvr(in);
    EXPECT_TRUE(d.stop);
    EXPECT_STREQ(d.reason, "leftover");
    // 沒有 watch：不收
    in.leftover_watch = false;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
    // SteamVR 先於 watch 啟動（使用者自己開的）：不收
    in.leftover_watch = true;
    in.steamvr_after_watch = false;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
    // 有實體頭盔在用 SteamVR：不收
    in.steamvr_after_watch = true;
    in.physical_headset = true;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
    // 有其他場次：不收
    in.physical_headset = false;
    in.other_vr_session = true;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
  }

  // 原本就走 SteamVR（沒有 runtime 可用）或 SteamVR 根本沒在跑：不收，即使帶 vrForce 或有 leftover
  {
    auto in = base;
    in.runtime_needed = false;
    in.force = true;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
    in = base;
    in.leftover_watch = true;
    in.steamvr_after_watch = true;
    in.runtime_needed = false;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
    in = base;
    in.steamvr_running = false;
    in.force = true;
    EXPECT_FALSE(wr::decide_stop_steamvr(in).stop);
  }

  // vrForce 仍可收掉（帶實體頭盔但沒有其他 VR 場次：規格把實體頭盔條件放在 leftover 分支）
  {
    auto in = base;
    in.force = true;
    in.physical_headset = true;
    const auto d = wr::decide_stop_steamvr(in);
    EXPECT_TRUE(d.stop);
    EXPECT_STREQ(d.reason, "force");
  }
}

TEST(VrWinRuntime, AutoModeOnlyUsesRuntimeForDualGpu) {
  // runtime_step_avail：auto 時不單獨選為第一階；enabled 看 single_rt；disabled 不可用
  const wr::decision_t single_ok {true, "ok"};
  const wr::decision_t single_no {false, "no assets"};
  EXPECT_FALSE(wr::runtime_step_avail(wr::mode_e::automatic, single_ok).use);
  EXPECT_FALSE(wr::runtime_step_avail(wr::mode_e::disabled, single_ok).use);
  EXPECT_TRUE(wr::runtime_step_avail(wr::mode_e::enabled, single_ok).use);
  EXPECT_FALSE(wr::runtime_step_avail(wr::mode_e::enabled, single_no).use);

  // should_use_runtime：auto 只在這一場走一卡一眼時才成立（單卡照舊走 SteamVR）
  EXPECT_TRUE(wr::should_use_runtime(wr::mode_e::automatic, true, true, true, false, false));
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::automatic, false, true, true, false, false));
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::automatic, true, false, true, false, false));
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::automatic, true, true, true, true, false));  // vr_dual_eye 開發開關不走 auto runtime

  // enabled：單卡、雙卡都可用，但階梯退到 SteamVR 時不用
  EXPECT_TRUE(wr::should_use_runtime(wr::mode_e::enabled, false, false, true, false, false));
  EXPECT_TRUE(wr::should_use_runtime(wr::mode_e::enabled, true, true, true, false, false));
  EXPECT_TRUE(wr::should_use_runtime(wr::mode_e::enabled, true, true, false, false, false));  // 一卡一眼不看單卡那一步（§AUTO-ALL：「自動」＋沒有已知設定的遊戲）
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::enabled, false, false, true, false, true));

  // disabled：永不用
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::disabled, true, true, true, false, false));
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::disabled, false, true, true, false, false));
}

TEST(VrWinRuntime, ParsePkgVersion) {
  {
    const auto v = wr::parse_pkg_version("2.1.1-h0123abcd\n");
    EXPECT_TRUE(v.valid);
    EXPECT_FALSE(v.incomplete);
    EXPECT_EQ(v.version, "2.1.1");
    EXPECT_EQ(v.hash8, "0123abcd");
  }
  {
    const auto v = wr::parse_pkg_version("2.0.560-incomplete\r\n");
    EXPECT_TRUE(v.valid);
    EXPECT_TRUE(v.incomplete);
    EXPECT_EQ(v.version, "2.0.560");
    EXPECT_TRUE(v.hash8.empty());
  }
  EXPECT_FALSE(wr::parse_pkg_version("").valid);
  EXPECT_FALSE(wr::parse_pkg_version("2.1.1").valid);
  EXPECT_FALSE(wr::parse_pkg_version("2.1-h0123abcd").valid);
  EXPECT_FALSE(wr::parse_pkg_version("2.1.1-h0123abc").valid);
  EXPECT_FALSE(wr::parse_pkg_version("2.1.1-h0123ABCD").valid);
  EXPECT_FALSE(wr::parse_pkg_version("2.1.1-h0123abcdx").valid);
  EXPECT_FALSE(wr::parse_pkg_version("2.1.x-h0123abcd").valid);
}

TEST(VrWinRuntime, VerifyVrPackage) {
  const std::string h_rt(64, 'a');
  const std::string h_dx(64, 'b');
  const std::string h_manifest = "deadbeef" + std::string(56, '0');
  const std::string manifest_body =
    h_rt + "  vr/viple_openxr.dll\n" +
    h_dx + "  vr/dxvk/d3d11.dll\n";

  std::map<std::wstring, std::string> texts {
    {(kExe / L"vr" / L"viple-vr.version").wstring(), "2.1.1-hdeadbeef\n"},
    {(kExe / L"vr" / L"viple-vr.sha256").wstring(), manifest_body},
  };
  std::map<std::wstring, std::string> hashes {
    {(kExe / L"vr" / L"viple-vr.sha256").wstring(), h_manifest},
    {(kExe / L"vr" / L"viple_openxr.dll").wstring(), h_rt},
    {(kExe / L"vr" / L"dxvk" / L"d3d11.dll").wstring(), h_dx},
  };

  auto read_fn = [&](const fs::path &p) -> std::optional<std::string> {
    if (const auto it = texts.find(p.wstring()); it != texts.end()) {
      return it->second;
    }
    return std::nullopt;
  };
  auto sha_fn = [&](const fs::path &p) -> std::string {
    if (const auto it = hashes.find(p.wstring()); it != hashes.end()) {
      return it->second;
    }
    return {};
  };

  // 1. 全部相符
  {
    const auto r = wr::verify_vr_package(kExe, "2.1.1", read_fn, sha_fn);
    EXPECT_TRUE(r.ok) << r.why;
    EXPECT_FALSE(r.incomplete);
    EXPECT_EQ(r.file_count, 2u);
    EXPECT_TRUE(r.differs.empty());
  }

  // 2. 個別檔案雜湊不符 → 仍 ok（僅記 log）
  {
    hashes[(kExe / L"vr" / L"viple_openxr.dll").wstring()] = std::string(64, 'f');
    const auto r = wr::verify_vr_package(kExe, "2.1.1", read_fn, sha_fn);
    EXPECT_TRUE(r.ok);
    ASSERT_EQ(r.differs.size(), 1u);
    EXPECT_EQ(r.differs[0], "vr/viple_openxr.dll");
    hashes[(kExe / L"vr" / L"viple_openxr.dll").wstring()] = h_rt;
  }

  // 3. 清單雜湊與 version 的 h8 不符 → 仍 ok（僅記 log）
  {
    hashes[(kExe / L"vr" / L"viple-vr.sha256").wstring()] = "12345678" + std::string(56, '0');
    const auto r = wr::verify_vr_package(kExe, "2.1.1", read_fn, sha_fn);
    EXPECT_TRUE(r.ok);
    ASSERT_EQ(r.differs.size(), 1u);
    EXPECT_EQ(r.differs[0], "vr/viple-vr.sha256");
    hashes[(kExe / L"vr" / L"viple-vr.sha256").wstring()] = h_manifest;
  }

  // 4. -incomplete 且主版號相符 → ok=true, incomplete=true
  {
    texts[(kExe / L"vr" / L"viple-vr.version").wstring()] = "2.1.1-incomplete\n";
    const auto r = wr::verify_vr_package(kExe, "2.1.1", read_fn, sha_fn);
    EXPECT_TRUE(r.ok);
    EXPECT_TRUE(r.incomplete);
  }

  // 5. 版號不符 → 拒絕
  {
    texts[(kExe / L"vr" / L"viple-vr.version").wstring()] = "2.0.999-hdeadbeef\n";
    const auto r = wr::verify_vr_package(kExe, "2.1.1", read_fn, sha_fn);
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.why.find("mismatch"), std::string::npos);
  }

  // 6. 格式錯誤 → 拒絕
  {
    texts[(kExe / L"vr" / L"viple-vr.version").wstring()] = "bad-version\n";
    const auto r = wr::verify_vr_package(kExe, "2.1.1", read_fn, sha_fn);
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.why.find("invalid"), std::string::npos);
  }

  // 7. 缺 viple-vr.version → 拒絕
  {
    texts.erase((kExe / L"vr" / L"viple-vr.version").wstring());
    const auto r = wr::verify_vr_package(kExe, "2.1.1", read_fn, sha_fn);
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.why.find("missing"), std::string::npos);
  }
}

TEST(VrWinRuntime, SteamVrLaunchUrl) {
  const std::map<std::string, std::string> vr_ids {
    {"488310", "VR"},
    {"1341490", "openxr"},
  };
  EXPECT_EQ(wr::steam_vr_launch_url(488310, vr_ids), "steam://launch/488310/VR");
  EXPECT_EQ(wr::steam_vr_launch_url(1341490, vr_ids), "steam://launch/1341490/openxr");
  EXPECT_EQ(wr::steam_vr_launch_url(999999, vr_ids), "steam://launch/999999/VR");
}
