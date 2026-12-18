/**
 * @file tests/unit/test_vr_dxvk_share.cpp
 * @brief §VR-DXVK：DXVK 開不了共用貼圖（d3d11_share）的解析、判定、記在哪一步、換了 DXVK 紀錄失效；
 *        另外 §DUAL-BFAIL 的 stopcmd 注入與 DegradeReason 7／8／9 的紀錄分類。
 */
#include <gtest/gtest.h>
#include <src/vr/vr_compat.h>
#include <src/vr/vr_compat_health.h>
#include <src/vr/vr_compat_store.h>
#include <src/vr/vr_dualgpu_state.h>

namespace vc = vr::compat;

namespace {
  // 正樣本：CarX（12-10 host）的 d3d11.log 幾行（只留訊息本身，沒有路徑與使用者名稱）
  constexpr const char *kCarxLines =
    "info:  Game: Drift Racing Online.exe\r\n"
    "info:  DXVK: v3.1.1\r\n"
    "warn:  D3D11: Failed to write shared resource info for a texture\r\n"
    "warn:  D3D11: Failed to write shared resource info for a texture\r\n"
    "warn:  D3D11Device::OpenSharedResource: Failed to open resource: 0x80003102\r\n"
    "warn:  D3D11Device::OpenSharedResourceGeneric: Handle not found: 0x80003102\r\n"
    "warn:  D3D11Device::OpenSharedResource: Failed to open resource: 0xc0002b42\r\n"
    "warn:  D3D11Device::OpenSharedResourceGeneric: Handle not found: 0xc0002b42\r\n"
    "warn:  D3D11: Failed to write shared resource info for a texture\r\n";

  // 負樣本：桌球（12-08 host）的 d3d11.log 開頭幾行，整份都沒有共用貼圖的訊息
  constexpr const char *kTableTennisLines =
    "info:  Creating device:\r\n"
    "info:  NVIDIA GeForce RTX 5060 Ti:\r\n"
    "info:    Driver   : NVIDIA 610.88.0\r\n"
    "info:  Queues:\r\n"
    "info:    Graphics : (0, 0)\r\n"
    "info:    Transfer : (1, 0)\r\n"
    "info:    Sparse   : (0, 0)\r\n"
    "info:  Memory:\r\n";

  vc::game_record_t share_record(const std::string &dxvk) {
    vc::game_record_t r;
    r.buildid = "100";
    vc::note_failure(r, vc::step_e::runtime, "100", "DXVK could not share textures", "d3d11_share", "2.1.28", 1);
    r.failed[vc::step_e::runtime].dxvk = dxvk;
    return r;
  }
}  // namespace

TEST(VrDxvkShare, ParsePositiveAndNegative) {
  vc::dxvk_share_counts_t c;
  const std::string carx = kCarxLines;
  EXPECT_EQ(vc::parse_dxvk_share_log(carx, c), carx.size());
  EXPECT_EQ(c.export_failed, 3u);
  EXPECT_EQ(c.open_failed, 2u);  // 只數 Generic 那一行（每次失敗兩行，不重複算）
  EXPECT_EQ(c.opened_ok, 0u);
  EXPECT_TRUE(vc::d3d11_share_failed(c));

  vc::dxvk_share_counts_t n;
  vc::parse_dxvk_share_log(kTableTennisLines, n);
  EXPECT_EQ(n.export_failed, 0u);
  EXPECT_EQ(n.open_failed, 0u);
  EXPECT_FALSE(vc::d3d11_share_failed(n));

  // 補過的 DXVK 開成功的正面證據
  vc::dxvk_share_counts_t ok;
  vc::parse_dxvk_share_log("info:  D3D11: Opened shared texture in-process: 0x1234 1920x1080\n", ok);
  EXPECT_EQ(ok.opened_ok, 1u);
  EXPECT_FALSE(vc::d3d11_share_failed(ok));
}

TEST(VrDxvkShare, ParseIncremental) {
  // 每次讀到的可能斷在行中：只數完整的行，剩下的接到下一次
  const std::string all = kCarxLines;
  vc::dxvk_share_counts_t c;
  std::string partial;
  for (size_t i = 0; i < all.size(); i += 37) {
    std::string buf = partial + all.substr(i, 37);
    const size_t used = vc::parse_dxvk_share_log(buf, c);
    partial = buf.substr(used);
  }
  EXPECT_TRUE(partial.empty());
  EXPECT_EQ(c.export_failed, 3u);
  EXPECT_EQ(c.open_failed, 2u);
  // 沒有換行的尾巴不數
  vc::dxvk_share_counts_t t;
  EXPECT_EQ(vc::parse_dxvk_share_log("warn:  D3D11: Failed to write shared resource info", t), 0u);
  EXPECT_EQ(t.export_failed, 0u);
}

TEST(VrDxvkShare, OnlyOneKindIsNotEnough) {
  vc::dxvk_share_counts_t c;
  c.open_failed = 50;  // 只有開不了：可能是別的程式給的 handle
  EXPECT_FALSE(vc::d3d11_share_failed(c));
  c = {};
  c.export_failed = 7;
  EXPECT_FALSE(vc::d3d11_share_failed(c));
  c.open_failed = 1;
  EXPECT_TRUE(vc::d3d11_share_failed(c));
}

TEST(VrDxvkShare, Action) {
  using vc::share_action_e;
  EXPECT_EQ(vc::d3d11_share_action(false, false, false), share_action_e::none);
  EXPECT_EQ(vc::d3d11_share_action(false, true, true), share_action_e::none);
  EXPECT_EQ(vc::d3d11_share_action(true, false, false), share_action_e::end_now);  // 自動、還沒記成可用
  EXPECT_EQ(vc::d3d11_share_action(true, false, true), share_action_e::record_only);  // 自動、玩了一陣子才出現
  EXPECT_EQ(vc::d3d11_share_action(true, true, false), share_action_e::warn_only);  // 啟用：不退
  EXPECT_EQ(vc::d3d11_share_action(true, true, true), share_action_e::warn_only);
}

TEST(VrDxvkShare, ReasonAndHint) {
  vc::dxvk_share_counts_t c;
  c.export_failed = 7;
  c.open_failed = 442;
  EXPECT_EQ(vc::d3d11_share_reason(c), "DXVK could not share textures between the game's D3D11 devices (export failed 7, open failed 442): videos in the game would be blank");
  EXPECT_EQ(vc::with_d3d11_share_hint("game exited", c),
            "game exited (DXVK could not open a texture shared by another D3D11 device: export failed 7, open failed 442)");
  EXPECT_EQ(vc::with_d3d11_share_hint("game exited", {}), "game exited");
}

TEST(VrDxvkShare, DxvkIdFromSource) {
  EXPECT_EQ(vc::dxvk_id_from_source("DXVK 3.1.1 - Direct3D 11 over Vulkan\nLicense: zlib\n"), "3.1.1");
  EXPECT_EQ(vc::dxvk_id_from_source("\xEF\xBB\xBF" "DXVK 3.1.1-viple1 - Direct3D 11 over Vulkan\r\nThis is an altered version\n"), "3.1.1-viple1");
  EXPECT_EQ(vc::dxvk_id_from_source(""), "");
  EXPECT_EQ(vc::dxvk_id_from_source("DXVK"), "");
  EXPECT_EQ(vc::dxvk_id_from_source("DXVK 3.1.1/../x"), "");  // 不是版本號的字元
  EXPECT_EQ(vc::dxvk_id_from_source("DXVK " + std::string(40, '1')), "");  // 太長
}

TEST(VrDxvkShare, RecordedOnRuntimeWithoutOneGpuRelaunch) {
  const auto r = vc::route_compat_failure(vc::step_e::dual, "d3d11_share");
  EXPECT_EQ(r.record_step, vc::step_e::runtime);
  EXPECT_FALSE(r.relaunch_one_gpu);  // 單卡重開用的是同一份 DXVK
}

TEST(VrDxvkShare, RecordGoesStaleWhenDxvkChanges) {
  const vc::game_record_t rec = share_record("3.1.1");
  for (const vc::step_e s : {vc::step_e::runtime, vc::step_e::dual}) {
    vc::ladder_ctx_t ctx {&rec, "100", "2.1.28", false, "3.1.1"};
    EXPECT_TRUE(vc::step_blocked(ctx, s, nullptr)) << vc::step_name(s);  // 同一份 DXVK：兩個分支都擋（dual 是連帶 runtime）
    ctx.dxvk = "3.1.1-viple1";
    EXPECT_FALSE(vc::step_blocked(ctx, s, nullptr)) << vc::step_name(s);  // 換了 DXVK：兩個分支都不擋
    ctx.dxvk.clear();
    EXPECT_TRUE(vc::step_blocked(ctx, s, nullptr)) << vc::step_name(s);  // 現在的不知道：照紀錄原樣
  }
  // 沒帶識別的舊紀錄：現在知道就當成換過
  const vc::game_record_t old = share_record("");
  vc::ladder_ctx_t ctx {&old, "100", "2.1.28", false, "3.1.1"};
  EXPECT_FALSE(vc::step_blocked(ctx, vc::step_e::runtime, nullptr));
  // 其他檢查不看 DXVK
  vc::game_record_t shim;
  shim.buildid = "100";
  vc::note_failure(shim, vc::step_e::runtime, "100", "OpenComposite gave up", "shim", "2.1.28", 1);
  vc::ladder_ctx_t sctx {&shim, "100", "2.1.28", false, "3.1.1-viple1"};
  EXPECT_TRUE(vc::step_blocked(sctx, vc::step_e::runtime, nullptr));
  // 「啟用」：d3d11_share 不擋一卡一眼（使用者選了一律用兩張；影片顯示不出來只提示）
  vc::ladder_ctx_t on {&rec, "100", "2.1.28", true, "3.1.1"};
  EXPECT_FALSE(vc::step_blocked(on, vc::step_e::dual, nullptr));
}

TEST(VrDxvkShare, StoreRoundTrip) {
  vc::records_t recs;
  recs[1172380] = share_record("3.1.1");
  const std::string text = vc::store_json(recs).dump();
  EXPECT_NE(text.find("\"dxvk\":\"3.1.1\""), std::string::npos);
  vc::records_t back;
  ASSERT_TRUE(vc::parse_store(text, &back));
  EXPECT_EQ(back[1172380].failed[vc::step_e::runtime].dxvk, "3.1.1");
  EXPECT_EQ(back[1172380].failed[vc::step_e::runtime].check, "d3d11_share");
  // 沒有 dxvk 的紀錄不寫這個欄位（舊檔也讀得懂）
  vc::records_t plain;
  vc::note_failure(plain[1], vc::step_e::dual, "1", "x", "second_gpu", "2.1.28", 1);
  EXPECT_EQ(vc::store_json(plain).dump().find("dxvk"), std::string::npos);
}

TEST(VrDualSide, DegradeCheckSeparatesSecondGpuErrors) {
  EXPECT_EQ(vc::degrade_check(1), "dual_degraded");  // Unsupported
  EXPECT_EQ(vc::degrade_check(4), "dual_degraded");
  EXPECT_EQ(vc::degrade_check(6), "dual_degraded");
  EXPECT_EQ(vc::degrade_check(7), "second_gpu");  // SecondGpuNoMemory
  EXPECT_EQ(vc::degrade_check(8), "second_gpu");  // SecondGpuFailed
  EXPECT_EQ(vc::degrade_check(9), "second_gpu");  // SecondGpuStalled
  EXPECT_EQ(vc::degrade_check(10), "dual_degraded");
  // DevInjected（5）的原因帶「development fault injection」，不留紀錄
  EXPECT_TRUE(vc::failure_injected("layer stopped splitting the eyes: dev-injected (development fault injection)"));
}

TEST(VrDualSide, StopCmdInjection) {
  using vr::dualgpu::dev_fault_t;
  const dev_fault_t f = vr::dualgpu::parse_dev_fault("stopcmd:25");
  EXPECT_EQ(f.kind, dev_fault_t::kind_e::stopcmd);
  EXPECT_EQ(f.after_s, 25);
  EXPECT_TRUE(vr::dualgpu::dev_fault_layer_line(f).empty());  // server 自己送 StopSplit，不下發給 layer
  EXPECT_EQ(vr::dualgpu::parse_dev_fault("stopcmd").after_s, 10);
  EXPECT_EQ(vr::dualgpu::parse_dev_fault("stopcmd:x").kind, dev_fault_t::kind_e::none);
}

TEST(VrDualSide, HardFaultInjections) {  // §DUAL-VERIFY-HARD
  using vr::dualgpu::dev_fault_t;
  EXPECT_EQ(vr::dualgpu::parse_dev_fault("bblank:30").kind, dev_fault_t::kind_e::bblank);
  EXPECT_EQ(vr::dualgpu::dev_fault_layer_line(vr::dualgpu::parse_dev_fault("bblank:30")), "VIPLE_MIRROR_DEV_FAULT=bblank:30\n");
  EXPECT_EQ(vr::dualgpu::dev_fault_layer_line(vr::dualgpu::parse_dev_fault("bfreeze")), "VIPLE_MIRROR_DEV_FAULT=bfreeze:10\nVIPLE_MIRROR_VERIFY_SCHED=8000:20000:5000\n");
}
