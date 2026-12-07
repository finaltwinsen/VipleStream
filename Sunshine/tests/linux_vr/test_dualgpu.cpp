/**
 * @file tests/linux_vr/test_dualgpu.cpp
 * @brief §VR-DUALGPU：一卡一眼的雙卡條件與整體判斷（純函式）；NVML 探測只做煙霧測試（結果依機器而定）。
 */
#include "src/platform/linux/vr_gpu_probe.h"
#include "src/vr/vr_dualgpu_decision.h"
#include "src/vr/vr_dualgpu_profiles.h"
#include "src/vr/vr_dualgpu_state.h"
#include "tools/linux_vr/common/viple_vr_ipc.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <unistd.h>

using namespace vr::dualgpu;

namespace {
  gpu_info_t gpu(const char *name, unsigned gib, unsigned cores, unsigned mhz) {
    gpu_info_t g;
    g.name = name;
    g.vram_bytes = (uint64_t) gib << 30;
    g.cores = cores;
    g.max_clock_mhz = mhz;
    return g;
  }

  decision_inputs_t ready(uint32_t appid) {
    decision_inputs_t in;
    in.client_dual = true;
    in.pcvr = true;
    in.hevc = true;
    in.linux_host = true;
    in.auto_enabled = true;
    in.gpus_ok = true;
    in.gpus_why = "two GeForce GTX 1660 Ti";
    in.steam_appid = appid;
    in.listed = find(appid) != nullptr;
    return in;
  }
}  // namespace

TEST(DualGpu, PairRules) {
  std::string why;
  // 同型號
  EXPECT_TRUE(pair_ok(gpu("NVIDIA GeForce GTX 1660 Ti", 6, 0, 0), gpu("NVIDIA GeForce GTX 1660 Ti", 6, 0, 0), &why)) << why;
  // 顯示記憶體不到 4 GiB
  EXPECT_FALSE(pair_ok(gpu("A", 3, 1536, 1800), gpu("A", 3, 1536, 1800), &why));
  // 不同型號、效能相近（比值 ≥ 0.5）
  EXPECT_TRUE(pair_ok(gpu("RTX 4060", 8, 3072, 2460), gpu("RTX 3060", 12, 3584, 1777), &why)) << why;
  // 差太多（5060 Ti 對 1660 Ti 約 0.3）
  EXPECT_FALSE(pair_ok(gpu("RTX 5060 Ti", 16, 4608, 2572), gpu("GTX 1660 Ti", 6, 1536, 1770), &why));
  EXPECT_NE(why.find("too different"), std::string::npos);
  // 不同型號但驅動不回報核心數：保守地不成立
  EXPECT_FALSE(pair_ok(gpu("X", 8, 0, 2000), gpu("Y", 8, 0, 2000), &why));
}

TEST(DualGpu, Decision) {
  // 三個條件都成立
  EXPECT_TRUE(decide(ready(488310)).dual);
  // 白名單外：預設不試、開了試用才試
  decision_inputs_t un = ready(123456);
  EXPECT_FALSE(decide(un).dual);
  un.try_unlisted = true;
  EXPECT_TRUE(decide(un).dual);
  // 不是 Steam 遊戲
  EXPECT_FALSE(decide(ready(0)).dual);
  // 設定關掉
  decision_inputs_t off = ready(488310);
  off.auto_enabled = false;
  EXPECT_FALSE(decide(off).dual);
  // 雙卡不成立：原因照實轉出
  decision_inputs_t one = ready(488310);
  one.gpus_ok = false;
  one.gpus_why = "only 1 NVIDIA GPU";
  EXPECT_FALSE(decide(one).dual);
  EXPECT_EQ(decide(one).reason, "only 1 NVIDIA GPU");
  // client 不支援、不是 PCVR、不是 HEVC：一律單路，開發開關也救不了
  for (int k = 0; k < 3; ++k) {
    decision_inputs_t in = ready(488310);
    in.dev_switch = true;
    if (k == 0) in.client_dual = false;
    if (k == 1) in.pcvr = false;
    if (k == 2) in.hevc = false;
    EXPECT_FALSE(decide(in).dual) << k;
  }
  // 開發開關：其他條件不看（Windows 驗 client 的兩路解碼）
  decision_inputs_t dev = ready(0);
  dev.linux_host = false;
  dev.gpus_ok = false;
  dev.dev_switch = true;
  EXPECT_TRUE(decide(dev).dual);
  // Windows 主機自動判斷：還沒做
  decision_inputs_t win = ready(488310);
  win.linux_host = false;
  EXPECT_FALSE(decide(win).dual);
}

TEST(DualGpu, TrialProfileIsConservative) {
  std::string v;
  const std::string t = trial_profile();
  EXPECT_TRUE(viple_vr_ipc::profile_get(t, "VIPLE_MIRROR_SPLIT", &v));
  EXPECT_FALSE(viple_vr_ipc::profile_get(t, "VIPLE_MIRROR_BDA_DIFF", &v));  // 位址要一致（嚴格）
  EXPECT_TRUE(viple_vr_ipc::profile_get(t, "VIPLE_MIRROR_VRAM_LAZY", &v));
  EXPECT_EQ(v, "0");
}

TEST(DualGpu, ProbeSmoke) {
  const platf::linux_vr::dual_gpu_probe_t p = platf::linux_vr::probe_dual_gpu();
  std::cout << "nvml=" << p.nvml << " gpus=" << p.gpus.size() << " ok=" << p.ok << " why=" << p.why << "\n";
  for (const auto &g : p.gpus) {
    std::cout << "  " << g.name << " " << (g.vram_bytes >> 20) << " MiB cores=" << g.cores << " clock=" << g.max_clock_mhz << "\n";
  }
  // 第二次在 30 秒內走快取
  EXPECT_EQ(platf::linux_vr::probe_dual_gpu().gpus.size(), p.gpus.size());
}

// ── §VR-DUALGPU B5：失敗紀錄、故障注入、後備判斷 ────────────────────────────

TEST(DualGpu, FailedBeforeForcesSingle) {
  decision_inputs_t in = ready(488310);
  ASSERT_TRUE(decide(in).dual);
  in.failed_before = true;
  in.failed_reason = "Xid 79 on GPU 1, server 2.0.464";
  const decision_t d = decide(in);
  EXPECT_FALSE(d.dual);
  EXPECT_NE(d.reason.find("failed for this game before"), std::string::npos);
  EXPECT_NE(d.reason.find("Xid 79"), std::string::npos);
  // 試用的遊戲一樣
  decision_inputs_t t = ready(123456);
  t.try_unlisted = true;
  ASSERT_TRUE(decide(t).dual);
  t.failed_before = true;
  EXPECT_FALSE(decide(t).dual);
  // 開發開關照舊直接成立（Windows 驗 client 用）
  in.dev_switch = true;
  EXPECT_TRUE(decide(in).dual);
}

TEST(DualGpuState, ParseAndRecord) {
  failures_t s;
  std::string err;
  EXPECT_FALSE(parse_state("not json", &s, &err));
  EXPECT_FALSE(parse_state("[1,2]", &s, &err));
  ASSERT_TRUE(parse_state(R"({"488310":{"result":"failed","reason":"x","server_version":"2.0.464","time":5,"count":2},)"
                          R"("abc":{"reason":"bad key"},"0":{"reason":"zero"},"7":"not an object"})",
                          &s, &err));
  ASSERT_EQ(s.size(), 1u);
  EXPECT_EQ(s[488310].reason, "x");
  EXPECT_EQ(s[488310].count, 2u);
  EXPECT_EQ(s[488310].time, 5);
  record_failure(s, 488310, "y", "2.0.465", 9);
  record_failure(s, 494150, "z", "2.0.465", 10);
  EXPECT_EQ(s[488310].count, 3u);
  EXPECT_EQ(s[488310].reason, "y");
  EXPECT_EQ(s[488310].server_version, "2.0.465");
  EXPECT_EQ(s[494150].count, 1u);
  // 寫出再讀回一樣
  failures_t back;
  ASSERT_TRUE(parse_state(state_json(s).dump(), &back));
  ASSERT_EQ(back.size(), 2u);
  EXPECT_EQ(back[488310].count, 3u);
  EXPECT_EQ(back[494150].reason, "z");
  EXPECT_EQ(back[494150].result, "failed");
}

TEST(DualGpuState, FileStoreFindClear) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("viple-dualgpu-state-" + std::to_string(getpid()));
  std::filesystem::remove_all(dir);
  const std::filesystem::path p = dir / kStateFile;
  EXPECT_FALSE(find_failure(p, 488310));  // 檔案不存在＝沒有紀錄
  EXPECT_EQ(clear_failures(p, 0), 0);
  std::string err;
  ASSERT_TRUE(store_failure(p, 488310, "layer stopped splitting the eyes", "2.0.464", 100, &err)) << err;
  ASSERT_TRUE(store_failure(p, 488310, "second GPU failed: Xid 79", "2.0.464", 200, &err)) << err;
  ASSERT_TRUE(store_failure(p, 494150, "r", "2.0.464", 300, &err)) << err;
  EXPECT_FALSE(store_failure(p, 0, "r", "v", 1, &err));
  failure_t f;
  ASSERT_TRUE(find_failure(p, 488310, &f));
  EXPECT_EQ(f.count, 2u);
  EXPECT_EQ(f.time, 200);
  EXPECT_EQ(f.reason, "second GPU failed: Xid 79");
  EXPECT_FALSE(find_failure(p, 0));
  EXPECT_EQ(all_failures(p).size(), 2u);
  EXPECT_EQ(clear_failures(p, 999), 0);
  EXPECT_EQ(clear_failures(p, 494150), 1);
  EXPECT_FALSE(find_failure(p, 494150));
  EXPECT_TRUE(find_failure(p, 488310));
  EXPECT_EQ(clear_failures(p, 0), 1);
  EXPECT_TRUE(all_failures(p).empty());
  // 壞掉的檔案：記新的失敗時從頭來
  {
    std::ofstream o(p, std::ios::trunc);
    o << "{broken";
  }
  EXPECT_FALSE(find_failure(p, 488310));
  ASSERT_TRUE(store_failure(p, 488310, "again", "2.0.464", 400, &err)) << err;
  ASSERT_TRUE(find_failure(p, 488310, &f));
  EXPECT_EQ(f.count, 1u);
  std::filesystem::remove_all(dir);
}

TEST(DualGpuState, DevFault) {
  EXPECT_EQ(parse_dev_fault("").kind, dev_fault_t::kind_e::none);
  EXPECT_EQ(parse_dev_fault("nonsense:5").kind, dev_fault_t::kind_e::none);
  EXPECT_EQ(parse_dev_fault("degrade:x").kind, dev_fault_t::kind_e::none);
  EXPECT_EQ(parse_dev_fault("gpu:-1").kind, dev_fault_t::kind_e::none);
  const dev_fault_t d = parse_dev_fault("degrade:20");
  EXPECT_EQ(d.kind, dev_fault_t::kind_e::degrade);
  EXPECT_EQ(d.after_s, 20);
  EXPECT_EQ(dev_fault_layer_line(d), "VIPLE_MIRROR_DEV_FAULT=degrade:20\n");
  const dev_fault_t st = parse_dev_fault("stall");
  EXPECT_EQ(st.kind, dev_fault_t::kind_e::stall);
  EXPECT_EQ(st.after_s, 10);
  EXPECT_EQ(dev_fault_layer_line(st), "VIPLE_MIRROR_DEV_FAULT=stall:10\n");
  const dev_fault_t g = parse_dev_fault("gpu:30");
  EXPECT_EQ(g.kind, dev_fault_t::kind_e::gpu);
  EXPECT_TRUE(dev_fault_layer_line(g).empty());  // server 自己模擬，不下發給 layer
  // 加上注入之後設定仍在上限之內
  EXPECT_LE((layer_profile(488310) + dev_fault_layer_line(d)).size(), (size_t) viple_vr_ipc::kLayerProfileMax);
}

TEST(DualGpuState, CaptureStall) {
  EXPECT_FALSE(capture_stalled(true, -1, -1, 10));  // 還沒收到過
  EXPECT_FALSE(capture_stalled(true, 1999, 60000, 10));
  EXPECT_TRUE(capture_stalled(true, 2000, 60000, 10));
  EXPECT_TRUE(capture_stalled(true, 2000, 8000, 499));
  EXPECT_FALSE(capture_stalled(true, 3000, 1000, 10));  // 剛接上的載入畫面停送（12-07 實機的誤判）
  EXPECT_FALSE(capture_stalled(false, 5000, 60000, 10));  // 遊戲不在＝正常收場，不是第二張卡的錯
  // 兩眼一起停＝遊戲中途的載入畫面：30 秒內不算
  EXPECT_FALSE(capture_stalled(true, 5000, 60000, 4990));
  EXPECT_FALSE(capture_stalled(true, 29999, 60000, 29990));
  EXPECT_FALSE(capture_stalled(true, 5000, 60000, -1));
  // 兩眼都停 30 秒＝第二張卡卡死、遊戲整個等在它身上
  EXPECT_TRUE(capture_stalled(true, 30000, 60000, 29990));
}

TEST(DualGpu, XidWatchSmoke) {
  platf::linux_vr::xid_watch_t w;
  std::string why;
  const bool on = w.start(2, &why);
  std::cout << "xid watch " << (on ? "on: " : "off: ") << why << "\n";
  platf::linux_vr::xid_event_t e;
  EXPECT_FALSE(w.poll(&e));  // 測試期間不該有 Xid
  w.stop();
  EXPECT_FALSE(w.poll(&e));
}
