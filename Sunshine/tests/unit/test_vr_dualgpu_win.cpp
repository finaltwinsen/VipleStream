/**
 * @file tests/unit/test_vr_dualgpu_win.cpp
 * @brief Test 異色瞳 Windows M2（§VR-WIN-DUAL）的純邏輯：src/vr/vr_dualgpu_win.h（開發覆寫檔、覆寫雙卡條件、一卡一眼的編碼格式）、
 *        src/vr/vr_dualgpu_decision.h 在 Windows 主機的判斷，以及 src/vr/vr_win_runtime_policy.h 對一卡一眼場次的判斷。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <filesystem>
#include <set>
#include <string>

// local imports
#include <src/vr/vr_dualgpu_decision.h>
#include <src/vr/vr_dualgpu_profiles.h>
#include <src/vr/vr_dualgpu_win.h>
#include <src/vr/vr_win_runtime_policy.h>

namespace dg = vr::dualgpu;
namespace dw = vr::dualgpu::win;
namespace wr = vr::win_runtime;

namespace {
  dg::gpu_info_t gpu(const char *name, uint64_t gib, uint32_t cores, uint32_t mhz) {
    dg::gpu_info_t g;
    g.name = name;
    g.vram_bytes = gib << 30;
    g.cores = cores;
    g.max_clock_mhz = mhz;
    return g;
  }

  /// host 的實際組合：RTX 5060 Ti＋GTX 1660 Ti（核心數、最高時脈照 NVML 會回報的量級）
  const dg::gpu_info_t k5060 = gpu("NVIDIA GeForce RTX 5060 Ti", 16, 4608, 3090);
  const dg::gpu_info_t k1660 = gpu("NVIDIA GeForce GTX 1660 Ti", 6, 1536, 2100);

  /// Windows 主機、runtime 路徑收得了一卡一眼、白名單遊戲；雙卡那兩項由各測試填
  dg::decision_inputs_t windows_ready(uint32_t appid) {
    dg::decision_inputs_t in;
    in.client_dual = true;
    in.pcvr = true;
    in.hevc = true;
    in.linux_host = false;
    in.windows_runtime_host = true;
    in.auto_enabled = true;
    in.steam_appid = appid;
    in.listed = dg::find(appid) != nullptr;
    return in;
  }

  wr::decision_inputs_t runtime_ok() {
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

// ── 開發覆寫檔 ────────────────────────────────────────────────────────

TEST(VrDualGpuWin, ParseOverrideEmptyFile) {
  const auto o = dw::parse_dev_override("");
  EXPECT_TRUE(o.present);
  EXPECT_FALSE(o.force_pair);
}

TEST(VrDualGpuWin, ParseOverrideForcePair) {
  EXPECT_TRUE(dw::parse_dev_override("force_gpu_pair = 1\n").force_pair);
  EXPECT_TRUE(dw::parse_dev_override("force_gpu_pair=1").force_pair);  // 沒有換行、沒有空白
  EXPECT_TRUE(dw::parse_dev_override("  force_gpu_pair\t=  1  \r\n").force_pair);  // CRLF、前後空白
  // 跟其他鍵混在一起（read_dual_test 的鍵；layer_extra 的值本身含 '='）
  EXPECT_TRUE(dw::parse_dev_override("force = 0\r\nlayer_extra = VIPLE_MIRROR_DEV_SAME_GPU=1;X=2\r\nforce_gpu_pair = 1\r\ndump = C:\\x\r\n").force_pair);
}

TEST(VrDualGpuWin, ParseOverrideOffValues) {
  EXPECT_FALSE(dw::parse_dev_override("force_gpu_pair = 0\n").force_pair);
  EXPECT_FALSE(dw::parse_dev_override("force_gpu_pair = yes\n").force_pair);  // 只收 "1"（同 read_dual_test）
  EXPECT_FALSE(dw::parse_dev_override("force_gpu_pair = 10\n").force_pair);
  EXPECT_FALSE(dw::parse_dev_override("#force_gpu_pair = 1\n").force_pair);  // 註解
  EXPECT_FALSE(dw::parse_dev_override("force_gpu_pair 1\n").force_pair);  // 沒有 '='
  EXPECT_FALSE(dw::parse_dev_override("force = 1\n").force_pair);  // 別的鍵（client 沒協商也送兩段）不是這個
  EXPECT_FALSE(dw::parse_dev_override("xforce_gpu_pair = 1\n").force_pair);
  // 後面的行蓋過前面的（同 read_dual_test）
  EXPECT_FALSE(dw::parse_dev_override("force_gpu_pair = 1\nforce_gpu_pair = 0\n").force_pair);
}

TEST(VrDualGpuWin, DefaultOverrideIsOff) {
  const dw::dev_override_t none;  // 沒有檔
  EXPECT_FALSE(none.present);
  EXPECT_FALSE(none.force_pair);
}

// ── 覆寫雙卡條件 ──────────────────────────────────────────────────────

TEST(VrDualGpuWin, HostPairIsRefusedWithoutOverride) {
  // host 的兩張卡差太多：pair_ok 不成立（門檻 0.5 不改）
  std::string why;
  EXPECT_FALSE(dg::pair_ok(k5060, k1660, &why));
  EXPECT_NE(why.find("too different"), std::string::npos) << why;
  const auto r = dw::apply_pair_override(dw::dev_override_t {}, 2, false, why);
  EXPECT_FALSE(r.ok);
  EXPECT_FALSE(r.overridden);
  EXPECT_EQ(r.why, why);
}

TEST(VrDualGpuWin, OverrideForcesTheHostPair) {
  std::string why;
  dg::pair_ok(k5060, k1660, &why);
  const auto r = dw::apply_pair_override(dw::dev_override_t {true, true}, 2, false, why);
  EXPECT_TRUE(r.ok);
  EXPECT_TRUE(r.overridden);
  EXPECT_NE(r.why.find("force_gpu_pair"), std::string::npos) << r.why;
  EXPECT_NE(r.why.find("too different"), std::string::npos) << r.why;  // 原本的原因留在 log 裡
  EXPECT_EQ(r.why.find("only one NVIDIA GPU"), std::string::npos) << r.why;
}

TEST(VrDualGpuWin, OverrideOnOneGpuNotesTheSameGpuSetting) {
  const auto r = dw::apply_pair_override(dw::dev_override_t {true, true}, 1, false, "only 1 NVIDIA GPU");
  EXPECT_TRUE(r.ok);
  EXPECT_TRUE(r.overridden);
  EXPECT_NE(r.why.find("layer_extra"), std::string::npos) << r.why;
}

TEST(VrDualGpuWin, OverrideNeedsAnNvidiaGpu) {
  const auto r = dw::apply_pair_override(dw::dev_override_t {true, true}, 0, false, "only 0 NVIDIA GPU");
  EXPECT_FALSE(r.ok);
  EXPECT_FALSE(r.overridden);
  EXPECT_NE(r.why.find("ignored"), std::string::npos) << r.why;
}

TEST(VrDualGpuWin, OverrideLeavesAGoodPairAlone) {
  const auto r = dw::apply_pair_override(dw::dev_override_t {true, true}, 2, true, "two NVIDIA GeForce GTX 1660 Ti");
  EXPECT_TRUE(r.ok);
  EXPECT_FALSE(r.overridden);
  EXPECT_EQ(r.why, "two NVIDIA GeForce GTX 1660 Ti");
}

// ── Windows 主機的一卡一眼判斷（同一個 decide()）──────────────────────────

TEST(VrDualGpuWin, DecideOnWindowsRuntimeHost) {
  // host 原樣：雙卡不成立 → 單卡，原因照實轉出
  dg::decision_inputs_t in = windows_ready(488310);
  in.gpus_ok = dg::pair_ok(k5060, k1660, &in.gpus_why);
  auto d = dg::decide(in);
  EXPECT_FALSE(d.dual);
  EXPECT_NE(d.reason.find("too different"), std::string::npos) << d.reason;
  // 開發覆寫之後：一卡一眼
  const auto r = dw::apply_pair_override(dw::dev_override_t {true, true}, 2, in.gpus_ok, in.gpus_why);
  in.gpus_ok = r.ok;
  in.gpus_why = r.why;
  d = dg::decide(in);
  EXPECT_TRUE(d.dual) << d.reason;
  EXPECT_NE(d.reason.find("on the list"), std::string::npos) << d.reason;
}

TEST(VrDualGpuWin, DecideNeedsTheRuntimePath) {
  dg::decision_inputs_t in = windows_ready(488310);
  in.gpus_ok = true;
  in.windows_runtime_host = false;
  in.platform_why = "SteamVR is running (not switching the OpenXR/OpenVR runtime under it)";
  const auto d = dg::decide(in);
  EXPECT_FALSE(d.dual);
  EXPECT_NE(d.reason.find("vr_windows_runtime_path"), std::string::npos) << d.reason;
  EXPECT_NE(d.reason.find("SteamVR is running"), std::string::npos) << d.reason;
}

TEST(VrDualGpuWin, DecideAppliesTheLinuxRulesOnWindows) {
  // 白名單外：預設不試、開了試用才試
  dg::decision_inputs_t un = windows_ready(123456);
  un.gpus_ok = true;
  EXPECT_FALSE(dg::decide(un).dual);
  un.try_unlisted = true;
  EXPECT_TRUE(dg::decide(un).dual);
  // 失敗紀錄：一律單卡
  dg::decision_inputs_t failed = windows_ready(488310);
  failed.gpus_ok = true;
  failed.failed_before = true;
  failed.failed_reason = "second GPU failed: Xid 79 on GPU 1";
  EXPECT_FALSE(dg::decide(failed).dual);
  EXPECT_NE(dg::decide(failed).reason.find("Xid 79"), std::string::npos);
  // vr_dual_gpu = disabled
  dg::decision_inputs_t off = windows_ready(488310);
  off.gpus_ok = true;
  off.auto_enabled = false;
  EXPECT_FALSE(dg::decide(off).dual);
  // 不是 HEVC（AV1）：不會一卡一眼
  dg::decision_inputs_t av1 = windows_ready(488310);
  av1.gpus_ok = true;
  av1.hevc = false;
  EXPECT_FALSE(dg::decide(av1).dual);
  EXPECT_NE(dg::decide(av1).reason.find("HEVC"), std::string::npos);
  // 不是 Steam 遊戲
  dg::decision_inputs_t no_app = windows_ready(0);
  no_app.gpus_ok = true;
  EXPECT_FALSE(dg::decide(no_app).dual);
}

TEST(VrDualGpuWin, LinuxInputsUnchanged) {
  // Linux 主機不填新欄位：結果跟以前一樣（windows_runtime_host 預設 false 不影響 linux_host=true）
  dg::decision_inputs_t in = windows_ready(488310);
  in.linux_host = true;
  in.windows_runtime_host = false;
  in.gpus_ok = true;
  in.gpus_why = "two GeForce GTX 1660 Ti";
  EXPECT_TRUE(dg::decide(in).dual);
  // 兩個都不成立：單卡
  in.linux_host = false;
  EXPECT_FALSE(dg::decide(in).dual);
}

// ── 一卡一眼的編碼格式 ────────────────────────────────────────────────

TEST(VrDualGpuWin, HevcForDual) {
  // 只有「選了 AV1、client 也帶 HEVC、server 有 HEVC、改了就會一卡一眼」才改
  EXPECT_TRUE(dw::hevc_for_dual(true, true, true, true));
  EXPECT_FALSE(dw::hevc_for_dual(false, true, true, true));  // 本來就不是 AV1
  EXPECT_FALSE(dw::hevc_for_dual(true, false, true, true));  // client 只帶 AV1（目前的 client 一次只帶一種）
  EXPECT_FALSE(dw::hevc_for_dual(true, true, false, true));  // server 沒有 HEVC
  EXPECT_FALSE(dw::hevc_for_dual(true, true, true, false));  // 改了也不會一卡一眼：維持 AV1 單卡
}

TEST(VrDualGpuWin, RuntimePathTakesDualOnlyInHevc) {
  // HEVC 一卡一眼：收（M1 時這裡一律拒絕）
  auto in = runtime_ok();
  in.dual_eye = true;
  auto d = wr::decide(in);
  EXPECT_TRUE(d.use) << d.reason;
  // AV1 一卡一眼：拒絕（編碼卡就算有 AV1，第二張可能沒有）
  in.hevc = false;
  in.av1 = true;
  in.av1_gpu = 1;
  d = wr::decide(in);
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("needs HEVC"), std::string::npos) << d.reason;
  // 單卡 AV1 照 M1：收
  in.dual_eye = false;
  EXPECT_TRUE(wr::decide(in).use);
}

TEST(VrDualGpuWin, RuntimePathDualNeedsTheLayerFile) {
  // 隨附檔查找：一卡一眼要 layer（want_layer），單卡不必
  const std::filesystem::path exe = L"C:\\Program Files\\VipleStream-Server";
  const std::wstring v = (exe / L"vr").wstring();
  const std::set<std::wstring> files = {
    v + L"\\viple_openxr.json",
    v + L"\\viple_openxr.dll",
    v + L"\\opencomposite\\bin\\vrclient_x64.dll",
    v + L"\\dxvk\\d3d11.dll",
    v + L"\\dxvk\\dxgi.dll",
  };
  const wr::exists_fn fs = [files](const std::filesystem::path &p) {
    return files.count(p.wstring()) != 0;
  };
  EXPECT_TRUE(wr::find_assets(exe, true, false, fs).ok);
  const auto dual = wr::find_assets(exe, true, true, fs);
  EXPECT_FALSE(dual.ok);
  EXPECT_NE(dual.why.find("VkLayer_viple_dualgpu.dll"), std::string::npos) << dual.why;
  // 交給 decide()：一卡一眼場次缺 layer → 不走 runtime 路徑
  auto in = runtime_ok();
  in.dual_eye = true;
  in.assets_ok = dual.ok;
  in.assets_why = dual.why;
  const auto d = wr::decide(in);
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("VkLayer_viple_dualgpu.dll"), std::string::npos) << d.reason;
}

TEST(VrDualGpuWin, WinDxvkD3d11AutoProfileUsesAggressiveLayer) {
  // Windows DXVK D3D11 自動設定檔：resolve_game 建立、dxvk=true、api=d3d11 → 選用 kWinDxvkTrialLayer
  wr::resolved_game_t dxvk_d3d11 = wr::resolve_game(999999, L"C:\\Games\\Test", true, [](const std::filesystem::path &) {
    return vr::win_game_probe::result_t {true, "ok", "", "Game", "d3d11", true, true, false};
  });
  ASSERT_TRUE(dxvk_d3d11);
  EXPECT_TRUE(wr::is_auto_dxvk_d3d11(dxvk_d3d11));

  const auto win_sel = dg::select_layer_profile(999999, true, wr::is_auto_dxvk_d3d11(dxvk_d3d11));
  EXPECT_TRUE(win_sel.win_dxvk_d3d11_auto);
  EXPECT_EQ(win_sel.listed, nullptr);
  EXPECT_EQ(win_sel.layer_profile, dg::win_dxvk_trial_profile());
  EXPECT_NE(win_sel.layer_profile.find("VIPLE_MIRROR_BDA_DIFF=ignore\n"), std::string::npos);
  EXPECT_NE(win_sel.layer_profile.find("VIPLE_MIRROR_VRAM_SPECTATOR=1\n"), std::string::npos);
  EXPECT_NE(win_sel.layer_profile.find("VIPLE_MIRROR_VRAM_LAZY=1\n"), std::string::npos);
  EXPECT_NE(win_sel.layer_profile.find("VIPLE_MIRROR_VRAM_MINHEAP=1\n"), std::string::npos);
  EXPECT_NE(win_sel.description.find("Windows DXVK D3D11 auto profile"), std::string::npos);

  // 純 Vulkan 自動設定檔（dxvk=false, api=vulkan）：維持保守設定
  wr::resolved_game_t vulkan_game = wr::resolve_game(999998, L"C:\\Games\\VkGame", true, [](const std::filesystem::path &) {
    return vr::win_game_probe::result_t {true, "ok", "", "VkGame", "vulkan", false, true, false};
  });
  ASSERT_TRUE(vulkan_game);
  EXPECT_FALSE(wr::is_auto_dxvk_d3d11(vulkan_game));
  const auto vk_sel = dg::select_layer_profile(999998, true, wr::is_auto_dxvk_d3d11(vulkan_game));
  EXPECT_FALSE(vk_sel.win_dxvk_d3d11_auto);
  EXPECT_EQ(vk_sel.layer_profile, dg::trial_profile());
  EXPECT_EQ(vk_sel.layer_profile.find("VIPLE_MIRROR_BDA_DIFF=ignore"), std::string::npos);
  EXPECT_NE(vk_sel.layer_profile.find("VIPLE_MIRROR_VRAM_SPECTATOR=0\n"), std::string::npos);
  EXPECT_NE(vk_sel.layer_profile.find("VIPLE_MIRROR_VRAM_LAZY=0\n"), std::string::npos);
  EXPECT_NE(vk_sel.layer_profile.find("VIPLE_MIRROR_VRAM_MINHEAP=1\n"), std::string::npos);
  EXPECT_NE(vk_sel.description.find("conservative"), std::string::npos);

  // unknown API（dxvk=true, api=unknown）：維持保守設定
  wr::resolved_game_t unknown_api = wr::resolve_game(999997, L"C:\\Games\\UnkGame", true, [](const std::filesystem::path &) {
    return vr::win_game_probe::result_t {true, "ok", "", "UnkGame", "unknown", true, true, false};
  });
  ASSERT_TRUE(unknown_api);
  EXPECT_FALSE(wr::is_auto_dxvk_d3d11(unknown_api));

  // Linux 白名單外遊戲（win_dxvk_d3d11_auto=false）：維持保守設定
  const auto linux_sel = dg::select_layer_profile(999999, true, false);
  EXPECT_FALSE(linux_sel.win_dxvk_d3d11_auto);
  EXPECT_EQ(linux_sel.layer_profile, dg::trial_profile());
  EXPECT_NE(linux_sel.description.find("conservative"), std::string::npos);

  // 人工表 kGames 不算自動設定檔
  const auto ett = wr::resolve_game(488310, {}, true);
  ASSERT_TRUE(ett);
  EXPECT_FALSE(wr::is_auto_dxvk_d3d11(ett));

  // 白名單內的遊戲仍走白名單設定，不被自動設定檔覆寫
  const auto listed_sel = dg::select_layer_profile(810500, true, true);
  EXPECT_NE(listed_sel.listed, nullptr);
  EXPECT_FALSE(listed_sel.win_dxvk_d3d11_auto);
  EXPECT_EQ(listed_sel.layer_profile, dg::layer_profile(810500));
}

// ── 三種模式 × Linux／Windows × 白名單／非白名單 × GPU 配對 ──────────────

TEST(VrDualGpuModes, ThreeModesMatrixLinuxAndWindows) {
  const dg::gpu_info_t k1660b = gpu("NVIDIA GeForce GTX 1660 Ti", 6, 1536, 2100);
  std::string good_why;
  ASSERT_TRUE(dg::pair_ok(k1660, k1660b, &good_why));
  std::string mismatch_why;
  ASSERT_FALSE(dg::pair_ok(k5060, k1660, &mismatch_why));

  enum class gpu_case_e { suitable_pair, mismatched_pair, single_nvidia };

  auto eval = [&](bool is_linux, dg::client_mode_e mode, bool listed, gpu_case_e gpu_case, bool server_auto_enabled = true,
                  wr::mode_e win_rt_mode = wr::mode_e::automatic) {
    dg::decision_inputs_t in;
    in.client_dual = true;
    in.client_mode = mode;
    in.pcvr = true;
    in.hevc = true;
    in.auto_enabled = server_auto_enabled;
    in.steam_appid = listed ? 488310u : 999999u;
    in.listed = listed;
    if (is_linux) {
      in.linux_host = true;
    } else {
      // Windows：runtime_decide（auto／enabled 下都先檢查可不可用；disabled 下不可用）
      wr::decision_inputs_t wi = runtime_ok();
      wi.mode_enabled = (win_rt_mode != wr::mode_e::disabled);
      wi.steam_appid = in.steam_appid;
      wi.dual_eye = true;
      wr::game_t dummy_unlisted {999999, "Unlisted", true, false, "", "game"};
      wi.game = listed ? wr::find_game(488310) : (wr::allow_auto_profile(false, false, mode == dg::client_mode_e::on) ? &dummy_unlisted : nullptr);
      const auto wd = wr::decide(wi);
      in.windows_runtime_host = wd.use;
      in.platform_why = wd.reason;
    }

    const bool nvml_ok = true;
    const size_t n_gpus = (gpu_case == gpu_case_e::single_nvidia) ? 1u : 2u;
    bool probe_ok = (gpu_case == gpu_case_e::suitable_pair);
    std::string probe_why = (gpu_case == gpu_case_e::suitable_pair) ? good_why :
                            (gpu_case == gpu_case_e::mismatched_pair) ? mismatch_why : "only 1 NVIDIA GPU";
    if (mode == dg::client_mode_e::on) {
      const auto rel = dg::relax_pair_for_on(nvml_ok, n_gpus, probe_ok, probe_why);
      probe_ok = rel.ok;
      probe_why = rel.why;
    }
    in.gpus_ok = probe_ok;
    in.gpus_why = probe_why;
    return dg::decide(in);
  };

  for (const bool is_linux : {true, false}) {
    // off：任何條件都不走一卡一眼，理由明確
    for (const bool listed : {true, false}) {
      for (const auto gc : {gpu_case_e::suitable_pair, gpu_case_e::mismatched_pair, gpu_case_e::single_nvidia}) {
        const auto d = eval(is_linux, dg::client_mode_e::off, listed, gc);
        EXPECT_FALSE(d.dual) << is_linux << " " << listed;
        EXPECT_EQ(d.reason, "client turned dual-GPU VR off");
      }
    }

    // auto：只有白名單＋合適配對才開
    EXPECT_TRUE(eval(is_linux, dg::client_mode_e::automatic, true, gpu_case_e::suitable_pair).dual);
    EXPECT_FALSE(eval(is_linux, dg::client_mode_e::automatic, false, gpu_case_e::suitable_pair).dual);
    EXPECT_FALSE(eval(is_linux, dg::client_mode_e::automatic, true, gpu_case_e::mismatched_pair).dual);
    EXPECT_FALSE(eval(is_linux, dg::client_mode_e::automatic, true, gpu_case_e::single_nvidia).dual);

    // on：白名單外與不合適配對（兩張 NVIDIA 但比例不符）都允許，但只有一張 NVIDIA（例：內顯＋獨顯）仍拒絕
    EXPECT_TRUE(eval(is_linux, dg::client_mode_e::on, true, gpu_case_e::suitable_pair).dual);
    EXPECT_TRUE(eval(is_linux, dg::client_mode_e::on, false, gpu_case_e::suitable_pair).dual);
    EXPECT_TRUE(eval(is_linux, dg::client_mode_e::on, true, gpu_case_e::mismatched_pair).dual);
    EXPECT_TRUE(eval(is_linux, dg::client_mode_e::on, false, gpu_case_e::mismatched_pair).dual);
    EXPECT_FALSE(eval(is_linux, dg::client_mode_e::on, true, gpu_case_e::single_nvidia).dual);
    EXPECT_FALSE(eval(is_linux, dg::client_mode_e::on, false, gpu_case_e::single_nvidia).dual);

    // server vr_dual_gpu = disabled 蓋過 client on
    const auto srv_off = eval(is_linux, dg::client_mode_e::on, true, gpu_case_e::suitable_pair, false);
    EXPECT_FALSE(srv_off.dual);
    EXPECT_EQ(srv_off.reason, "vr_dual_gpu is disabled");
  }

  // Windows vr_windows_runtime_path = disabled 時，client on 也沒有一卡一眼
  const auto win_rt_off = eval(false, dg::client_mode_e::on, true, gpu_case_e::suitable_pair, true, wr::mode_e::disabled);
  EXPECT_FALSE(win_rt_off.dual);
  EXPECT_NE(win_rt_off.reason.find("disabled"), std::string::npos);

  // Windows vr_windows_runtime_path = auto 只在一卡一眼時成立，單卡照舊走 SteamVR
  EXPECT_TRUE(wr::should_use_runtime(wr::mode_e::automatic,
                                     eval(false, dg::client_mode_e::on, false, gpu_case_e::mismatched_pair).dual, true, true, false));
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::automatic,
                                      eval(false, dg::client_mode_e::automatic, false, gpu_case_e::suitable_pair).dual, true, true, false));
  EXPECT_FALSE(wr::should_use_runtime(wr::mode_e::automatic,
                                      eval(false, dg::client_mode_e::off, true, gpu_case_e::suitable_pair).dual, true, true, false));
}
