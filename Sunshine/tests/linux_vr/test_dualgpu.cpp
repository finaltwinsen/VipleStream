/**
 * @file tests/linux_vr/test_dualgpu.cpp
 * @brief §VR-DUALGPU：一卡一眼的雙卡條件與整體判斷（純函式）；NVML 探測只做煙霧測試（結果依機器而定）。
 */
#include "src/platform/linux/vr_dual_mode.h"
#include "src/platform/linux/vr_gpu_probe.h"
#include "src/vr/vr_dualgpu_decision.h"
#include "src/vr/vr_dualgpu_profiles.h"
#include "src/vr/vr_dualgpu_state.h"
#include "tools/linux_vr/common/viple_vr_ipc.h"
#include "tools/linux_vr/dualgpu/viple_layer_ring_policy.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <unistd.h>
#include <vector>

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
    in.platform_ok = true;
    in.gpus_usable = in.gpus_suitable = true;
    in.gpus_why = "two GeForce GTX 1660 Ti";
    in.steam_appid = appid;
    in.known_game = find(appid) != nullptr;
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
  // 規則矩陣在 tests/unit/test_vr_dualgpu_exclude.cpp；這裡只核對這支小專案編到的那一份
  EXPECT_TRUE(decide(ready(488310)).dual);
  // 「自動」、沒有已知設定：看 auto_all_games；「啟用」都用
  decision_inputs_t un = ready(123456);
  EXPECT_FALSE(decide(un).dual);
  un.auto_all_games = true;
  EXPECT_TRUE(decide(un).dual);
  un.auto_all_games = false;
  un.client_mode = client_mode_e::on;
  EXPECT_TRUE(decide(un).dual);
  // 顯示卡不能用：原因照實轉出
  decision_inputs_t one = ready(488310);
  one.gpus_usable = one.gpus_suitable = false;
  one.gpus_why = "only 1 NVIDIA GPU";
  EXPECT_FALSE(decide(one).dual);
  EXPECT_EQ(decide(one).code, VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU);
  EXPECT_EQ(decide(one).reason_text, "only 1 NVIDIA GPU");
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
  decision_inputs_t dev;
  dev.client_dual = dev.pcvr = dev.hevc = dev.dev_switch = true;
  EXPECT_TRUE(decide(dev).dual);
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
  std::cout << "nvml=" << p.nvml << " gpus=" << p.gpus.size() << " ok=" << p.ok << " usable=" << p.pair.usable << " why=" << p.why << "\n";
  EXPECT_EQ(p.ok, p.pair.suitable);
  EXPECT_FALSE(p.pair.suitable && !p.pair.usable);
  for (const auto &g : p.gpus) {
    std::cout << "  " << g.name << " " << (g.vram_bytes >> 20) << " MiB cores=" << g.cores << " clock=" << g.max_clock_mhz
              << " hevc=" << (g.hevc_encoder == hevc_enc_e::yes ? "yes" : g.hevc_encoder == hevc_enc_e::no ? "no" : "unknown") << "\n";
  }
  // 第二次在 30 秒內走快取
  EXPECT_EQ(platf::linux_vr::probe_dual_gpu().gpus.size(), p.gpus.size());
}

// ── §VR-DUALGPU B5：失敗紀錄、故障注入、後備判斷 ────────────────────────────

TEST(DualGpu, FailedBeforeForcesSingle) {
  decision_inputs_t in = ready(488310);
  ASSERT_TRUE(decide(in).dual);
  in.failed_before = true;
  in.failed_reason = "dual failed before on build 100: Xid 79 on GPU 1";
  const decision_t d = decide(in);
  EXPECT_FALSE(d.dual);
  EXPECT_EQ(d.code, VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE);
  EXPECT_NE(d.reason_text.find("Xid 79"), std::string::npos);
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
  // §DUAL-VERIFY：兩種「畫錯」的注入都由 layer 做
  EXPECT_EQ(parse_dev_fault("badeye:20").kind, dev_fault_t::kind_e::badeye);
  EXPECT_EQ(dev_fault_layer_line(parse_dev_fault("badeye:20")), "VIPLE_MIRROR_DEV_FAULT=badeye:20\n");
  EXPECT_EQ(parse_dev_fault("stale").kind, dev_fault_t::kind_e::stale);
  EXPECT_EQ(dev_fault_layer_line(parse_dev_fault("stale")), "VIPLE_MIRROR_DEV_FAULT=stale:10\n");
  const dev_fault_t g = parse_dev_fault("gpu:30");
  EXPECT_EQ(g.kind, dev_fault_t::kind_e::gpu);
  EXPECT_TRUE(dev_fault_layer_line(g).empty());  // server 自己模擬，不下發給 layer
  // 加上注入之後設定仍在上限之內
  EXPECT_LE((layer_profile(488310) + dev_fault_layer_line(d)).size(), (size_t) viple_vr_ipc::kLayerProfileMax);
}

// §DUAL-RING-EARLY：每眼尺寸附在設定後面；layer 用同一個解析（parse_eye_px）
TEST(DualGpuState, EyePxLayerLine) {
  using vr::dualgpu::eye_px_layer_line;
  const std::string base = "VIPLE_MIRROR_MP=1\n";
  EXPECT_EQ(eye_px_layer_line(base, 2160, 2160, 1000), "VIPLE_MIRROR_EYE_PX=2160x2160\n");
  EXPECT_TRUE(eye_px_layer_line("", 2160, 2160, 1000).empty());  // 不掛 layer
  EXPECT_TRUE(eye_px_layer_line(base, 0, 2160, 1000).empty());
  EXPECT_TRUE(eye_px_layer_line(base, 2160, 9000, 1000).empty());
  // 加上去會超過上限：寧可不附，整份設定才送得出去
  const std::string big(990, 'x');
  EXPECT_TRUE(eye_px_layer_line(big, 2160, 2160, 1000).empty());
  uint32_t w = 0, h = 0;
  EXPECT_TRUE(parse_eye_px("2160x2160", &w, &h));
  EXPECT_EQ(w, 2160u);
  EXPECT_EQ(h, 2160u);
  EXPECT_TRUE(parse_eye_px("1832X1920", &w, &h));
  EXPECT_EQ(w, 1832u);
  EXPECT_EQ(h, 1920u);
  for (const char *bad : {"", "2160", "2160x", "x2160", "2160x2160x1", "21a0x2160", "100x2160", "2160x9000", "123456x2160", " 2160x2160"})
    EXPECT_FALSE(parse_eye_px(bad, &w, &h)) << bad;
  EXPECT_FALSE(parse_eye_px(nullptr, &w, &h));
  // 兩種格式各 3 張加 64 MB 佔位要放得進 layer 自己留的量
  EXPECT_TRUE(pre_ring_fits(2160, 2160, 256ull << 20));
  EXPECT_TRUE(pre_ring_fits(2592, 2592, 256ull << 20));
  EXPECT_FALSE(pre_ring_fits(3072, 3072, 256ull << 20));
  EXPECT_TRUE(pre_ring_fits(3840, 3840, 512ull << 20));
  EXPECT_FALSE(pre_ring_fits(2160, 2160, 0));
  // 換尺寸配不到：30 秒起加倍，最長 10 分鐘
  EXPECT_EQ(ring_rebuild_backoff_ns(1), 30000000000ull);
  EXPECT_EQ(ring_rebuild_backoff_ns(2), 60000000000ull);
  EXPECT_EQ(ring_rebuild_backoff_ns(5), 480000000000ull);
  EXPECT_EQ(ring_rebuild_backoff_ns(6), 600000000000ull);
  EXPECT_EQ(ring_rebuild_backoff_ns(60), 600000000000ull);
}

// §DUAL-ONCE：只寫深度的（陰影圖）與小張的（查表貼圖）可能只畫一次，兩張卡都要畫
TEST(DualGpuState, OnceOnlyPassLike) {
  EXPECT_TRUE(once_only_pass_like(false, 4096, 4096));  // 快取的陰影圖
  EXPECT_TRUE(once_only_pass_like(true, 512, 512));  // 查表貼圖
  EXPECT_TRUE(once_only_pass_like(true, 1024, 1024));
  EXPECT_FALSE(once_only_pass_like(true, 1920, 1100));  // 旁觀鏡頭
  EXPECT_FALSE(once_only_pass_like(true, 3888, 1944));  // 眼睛
  EXPECT_FALSE(once_only_pass_like(true, 2048, 512));
  EXPECT_TRUE(vk_format_is_depth_stencil(124));
  EXPECT_TRUE(vk_format_is_depth_stencil(130));
  EXPECT_FALSE(vk_format_is_depth_stencil(44));
  EXPECT_FALSE(vk_format_is_depth_stencil(97));
}

TEST(DualGpuState, CaptureStall) {
  EXPECT_FALSE(capture_stalled(true, -1, -1, 10));  // 還沒收到過
  EXPECT_FALSE(capture_stalled(true, 1999, 60000, 10));
  EXPECT_TRUE(capture_stalled(true, 2000, 60000, 10));
  EXPECT_TRUE(capture_stalled(true, 2000, 8000, 499));
  EXPECT_FALSE(capture_stalled(true, 3000, 1000, 10));  // 剛接上的載入畫面停送（12-07 實機的誤判）
  EXPECT_FALSE(capture_stalled(false, 5000, 60000, 10));  // 遊戲不在＝正常收場，不是第二張卡的錯
  // 兩眼一起停不在這裡判（vr_compat_health.h 的 judge_frames_stalled，120 秒）：多久都不算第二張卡出錯
  for (const int64_t age : {5000, 30000, 119999, 600000}) {
    EXPECT_FALSE(capture_stalled(true, age, 60000, age - 10)) << age;
    EXPECT_FALSE(capture_stalled(true, age, 60000, -1)) << age;
  }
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

namespace {
  struct MpRingSim {
    uint32_t ring_w = 2160;
    uint32_t ring_h = 2160;
    uint32_t ring_fmt = 44;  // VK_FORMAT_B8G8R8A8_UNORM
    uint32_t pend_w = 0;
    uint32_t pend_h = 0;
    uint32_t pend_fmt = 0;
    uint32_t stable = 0;
    uint32_t rebuilds = 0;
    uint64_t last_rebuild_ns = 0;
    uint64_t now_ns = 100000000000ull;

    MpRingAction step(uint32_t rect_w, uint32_t rect_h, uint32_t fmt, bool blit_ok, uint64_t dt_ns = 11111111ull) {
      now_ns += dt_ns;
      if (ring_w == rect_w && ring_h == rect_h && ring_fmt == fmt) {
        pend_w = pend_h = pend_fmt = stable = 0;
      } else {
        if (pend_w == rect_w && pend_h == rect_h && pend_fmt == fmt) {
          ++stable;
        } else {
          pend_w = rect_w;
          pend_h = rect_h;
          pend_fmt = fmt;
          stable = 1;
        }
      }
      const uint64_t ns_since = last_rebuild_ns ? (now_ns - last_rebuild_ns) : 0;
      const MpRingAction act = mp_ring_action(ring_w, ring_h, ring_fmt, rect_w, rect_h, fmt, stable, rebuilds, ns_since, blit_ok);
      if (act == MpRingAction::Rebuild) {
        ring_w = rect_w;
        ring_h = rect_h;
        ring_fmt = fmt;
        pend_w = pend_h = pend_fmt = stable = 0;
        ++rebuilds;
        last_rebuild_ns = now_ns;
      }
      return act;
    }
  };
}  // namespace

TEST(DualGpu, MpRingPolicyBasics) {
  EXPECT_EQ(mp_ring_action(0, 0, 0, 2160, 2160, 44, 1, 0, 0, true), MpRingAction::Rebuild);
  EXPECT_EQ(mp_ring_action(2160, 2160, 44, 0, 2160, 44, 1, 0, 0, true), MpRingAction::Skip);
  EXPECT_EQ(mp_ring_action(2160, 2160, 44, 2160, 2160, 44, 0, 0, 0, false), MpRingAction::Copy);
}

TEST(DualGpu, MpRingOneTimeResizeRebuildsAtFrame30) {
  MpRingSim sim;
  EXPECT_EQ(sim.step(2160, 2160, 44, true), MpRingAction::Copy);
  for (int i = 1; i <= 29; ++i) {
    EXPECT_EQ(sim.step(2592, 2592, 44, true), MpRingAction::BlitScale) << "frame " << i;
  }
  EXPECT_EQ(sim.rebuilds, 0u);
  EXPECT_EQ(sim.step(2592, 2592, 44, true), MpRingAction::Rebuild);
  EXPECT_EQ(sim.rebuilds, 1u);
  EXPECT_EQ(sim.ring_w, 2592u);
  EXPECT_EQ(sim.ring_h, 2592u);
  EXPECT_EQ(sim.step(2592, 2592, 44, true), MpRingAction::Copy);
}

TEST(DualGpu, MpRingDynamicJitterEvery5FramesScalesForever) {
  MpRingSim sim;
  int copies = 0, blits = 0;
  for (int f = 0; f < 300; ++f) {
    const uint32_t side = (f / 5) % 2 == 0 ? 1944u : 1816u;
    const MpRingAction act = sim.step(side, side, 44, true);
    ASSERT_NE(act, MpRingAction::Rebuild) << "frame " << f;
    ASSERT_NE(act, MpRingAction::Skip) << "frame " << f;
    if (act == MpRingAction::Copy) ++copies;
    else if (act == MpRingAction::BlitScale) ++blits;
  }
  EXPECT_EQ(copies, 0);
  EXPECT_EQ(blits, 300);
  EXPECT_EQ(sim.rebuilds, 0u);
}

TEST(DualGpu, MpRingRebuildRateLimitAndNoPermanentCap) {
  MpRingSim sim;
  // 前 2 次重建（各自穩定 30 幀）立即允許，不受 10 秒限制
  for (int i = 0; i < 29; ++i) EXPECT_EQ(sim.step(2000, 2000, 44, true, 10000000ull), MpRingAction::BlitScale);
  EXPECT_EQ(sim.step(2000, 2000, 44, true, 10000000ull), MpRingAction::Rebuild);
  EXPECT_EQ(sim.rebuilds, 1u);

  for (int i = 0; i < 29; ++i) EXPECT_EQ(sim.step(2200, 2200, 44, true, 10000000ull), MpRingAction::BlitScale);
  EXPECT_EQ(sim.step(2200, 2200, 44, true, 10000000ull), MpRingAction::Rebuild);
  EXPECT_EQ(sim.rebuilds, 2u);

  // 第 3 次之後需距上次重建至少 10 秒；10 秒內即使穩定超過 30 幀仍先縮放
  for (int i = 0; i < 40; ++i) {
    EXPECT_EQ(sim.step(2400, 2400, 44, true, 100000000ull), MpRingAction::BlitScale);  // 4 秒
  }
  EXPECT_EQ(sim.rebuilds, 2u);
  // 滿 10 秒後立刻重建，且之後（包含超過 8 次）永遠不會永久停止
  EXPECT_EQ(sim.step(2400, 2400, 44, true, 6000000000ull), MpRingAction::Rebuild);
  EXPECT_EQ(sim.rebuilds, 3u);

  for (uint32_t k = 4; k <= 12; ++k) {
    const uint32_t sz = 2000u + k * 16u;
    for (int i = 0; i < 29; ++i) EXPECT_EQ(sim.step(sz, sz, 44, true, 100000000ull), MpRingAction::BlitScale);
    EXPECT_EQ(sim.step(sz, sz, 44, true, 10000000000ull), MpRingAction::Rebuild);
    EXPECT_EQ(sim.rebuilds, k);
  }
}

TEST(DualGpu, MpRingFormatMismatchWithoutBlitSkipsUntilStableRebuild) {
  MpRingSim sim;
  // 格式不同（44 -> 37）且不支援 blit：前 29 幀跳過、不崩不永久停，第 30 幀重建成新格式後恢復 Copy
  for (int i = 1; i <= 29; ++i) {
    EXPECT_EQ(sim.step(2160, 2160, 37, false), MpRingAction::Skip) << "frame " << i;
  }
  EXPECT_EQ(sim.step(2160, 2160, 37, false), MpRingAction::Rebuild);
  EXPECT_EQ(sim.ring_fmt, 37u);
  EXPECT_EQ(sim.step(2160, 2160, 37, false), MpRingAction::Copy);

  // 格式不同但支援 blit 時，前 29 幀先走 BlitScale，第 30 幀重建
  for (int i = 1; i <= 29; ++i) {
    EXPECT_EQ(sim.step(2160, 2160, 44, true), MpRingAction::BlitScale) << "frame " << i;
  }
  EXPECT_EQ(sim.step(2160, 2160, 44, true), MpRingAction::Rebuild);
  EXPECT_EQ(sim.ring_fmt, 44u);
}

TEST(DualGpu, MpScaleTmpFormatPolicy) {
  // sRGB 來源 → B8G8R8A8_UNORM 環（44）：暫存圖為 B8G8R8A8_SRGB（50）
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatB8G8R8A8Srgb, kVkFormatB8G8R8A8Unorm), kVkFormatB8G8R8A8Srgb);
  // sRGB 來源 → R8G8B8A8_UNORM 環（37）：暫存圖為 R8G8B8A8_SRGB（43）
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatR8G8B8A8Srgb, kVkFormatR8G8B8A8Unorm), kVkFormatR8G8B8A8Srgb);
  // 通道順序不同的 sRGB 來源：暫存圖必須對齊擷取環的通道順序，交由 blit 轉換通道、copy 維持同序
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatR8G8B8A8Srgb, kVkFormatB8G8R8A8Unorm), kVkFormatB8G8R8A8Srgb);
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatB8G8R8A8Srgb, kVkFormatR8G8B8A8Unorm), kVkFormatR8G8B8A8Srgb);
  // UNORM 來源直接 blit 進 UNORM 環，不需要暫存圖
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatB8G8R8A8Unorm, kVkFormatB8G8R8A8Unorm), kVkFormatUndefined);
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatR8G8B8A8Unorm, kVkFormatR8G8B8A8Unorm), kVkFormatUndefined);
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatR8G8B8A8Unorm, kVkFormatB8G8R8A8Unorm), kVkFormatUndefined);
  // 非 8 位元格式或非 UNORM 環皆不使用暫存圖
  EXPECT_EQ(mp_scale_tmp_format(97u /* R16G16B16A16_SFLOAT */, kVkFormatR8G8B8A8Unorm), kVkFormatUndefined);
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatB8G8R8A8Srgb, kVkFormatB8G8R8A8Srgb), kVkFormatUndefined);
  EXPECT_EQ(mp_scale_tmp_format(kVkFormatB8G8R8A8Srgb, kVkFormatUndefined), kVkFormatUndefined);
}

TEST(DualGpu, MpRectJitterPolicy) {
  for (uint64_t f = 0; f < 7; ++f) EXPECT_EQ(mp_rect_jitter_pct(f), 100);
  for (uint64_t f = 7; f < 14; ++f) EXPECT_EQ(mp_rect_jitter_pct(f), 94);
  for (uint64_t f = 14; f < 21; ++f) EXPECT_EQ(mp_rect_jitter_pct(f), 88);
  EXPECT_EQ(mp_rect_jitter_pct(21), 100);

  int32_t w = 2161, h = 2160;
  mp_apply_rect_jitter(w, h, 100);
  EXPECT_EQ(w, 2161);
  EXPECT_EQ(h, 2160);

  mp_apply_rect_jitter(w, h, 94);
  // 2161 * 94 / 100 = 2031 -> 偶數 2030；2160 * 94 / 100 = 2030 -> 2030
  EXPECT_EQ(w, 2030);
  EXPECT_EQ(h, 2030);

  w = 2;
  h = 1;
  mp_apply_rect_jitter(w, h, 88);
  EXPECT_EQ(w, 2);
  EXPECT_EQ(h, 1);
}

TEST(DualGpu, MpRectJitterMode2AndPeriod) {
  EXPECT_EQ(mp_rect_jitter_period(nullptr), 0u);
  EXPECT_EQ(mp_rect_jitter_period(""), 0u);
  EXPECT_EQ(mp_rect_jitter_period("0"), 0u);
  EXPECT_EQ(mp_rect_jitter_period("1"), kMpRectJitterPeriod1);
  EXPECT_EQ(mp_rect_jitter_period("3"), kMpRectJitterPeriod1);
  EXPECT_EQ(mp_rect_jitter_period("true"), kMpRectJitterPeriod1);
  EXPECT_EQ(mp_rect_jitter_period("20"), kMpRectJitterPeriod1);
  EXPECT_EQ(mp_rect_jitter_period("2"), kMpRectJitterPeriod2);

  for (uint64_t f = 0; f < 45; ++f) EXPECT_EQ(mp_rect_jitter_pct(f, kMpRectJitterPeriod2), 100);
  for (uint64_t f = 45; f < 90; ++f) EXPECT_EQ(mp_rect_jitter_pct(f, kMpRectJitterPeriod2), 94);
  for (uint64_t f = 90; f < 135; ++f) EXPECT_EQ(mp_rect_jitter_pct(f, kMpRectJitterPeriod2), 88);
  EXPECT_EQ(mp_rect_jitter_pct(135, kMpRectJitterPeriod2), 100);
  EXPECT_EQ(mp_rect_jitter_pct(7, 0), 94);  // 0 回退為預設週期 7
}

TEST(DualGpu, MpScaleLogJitterMode1For30s) {
  MpScaleLog log;
  int enters = 0, leaves = 0, summaries = 0;
  constexpr uint64_t kT0 = 100000000000ull;
  for (uint64_t f = 0; f < 120u * 30u; ++f) {
    const uint64_t now = kT0 + (f * 1000000000ull) / 120u;
    const int pct = mp_rect_jitter_pct(f, kMpRectJitterPeriod1);
    int32_t w = 2160, h = 2160;
    mp_apply_rect_jitter(w, h, pct);
    const MpRingAction act = (pct == 100) ? MpRingAction::Copy : MpRingAction::BlitScale;
    const MpScaleLogResult r = log.on_frame(act, static_cast<uint32_t>(w), static_cast<uint32_t>(h), now);
    if (r.log_enter) ++enters;
    if (r.log_leave) ++leaves;
    if (r.log_summary) {
      ++summaries;
      EXPECT_GE(r.summary.window_ns, kMpScaleLogIntervalNs);
      EXPECT_GT(r.summary.scale_frames, 0u);
      EXPECT_GT(r.summary.copy_frames, 0u);
      EXPECT_EQ(r.summary.min_w, 1900u);
      EXPECT_EQ(r.summary.max_w, 2160u);
    }
  }
  EXPECT_EQ(enters, 1);
  EXPECT_EQ(leaves, 0);
  EXPECT_GE(summaries, 2);
  EXPECT_LE(summaries, 3);
  EXPECT_TRUE(log.active);
}

TEST(DualGpu, MpScaleLogOneTimeResizeThenStable) {
  MpScaleLog log;
  int enters = 0, leaves = 0, summaries = 0;
  constexpr uint64_t kT0 = 100000000000ull;
  uint64_t f = 0;
  auto step = [&](MpRingAction act, uint32_t w, uint32_t h) {
    const uint64_t now = kT0 + (f++ * 1000000000ull) / 120u;
    const MpScaleLogResult r = log.on_frame(act, w, h, now);
    if (r.log_enter) ++enters;
    if (r.log_leave) ++leaves;
    if (r.log_summary) ++summaries;
    return r;
  };

  for (int i = 0; i < 10; ++i) step(MpRingAction::Copy, 2160, 2160);
  EXPECT_FALSE(log.active);
  EXPECT_EQ(enters, 0);

  for (int i = 0; i < 5; ++i) step(MpRingAction::BlitScale, 2030, 2030);
  EXPECT_TRUE(log.active);
  EXPECT_EQ(enters, 1);
  EXPECT_EQ(leaves, 0);

  for (uint32_t i = 1; i < kMpScaleLeaveFrames; ++i) {
    step(MpRingAction::Copy, 2160, 2160);
    EXPECT_TRUE(log.active);
    EXPECT_EQ(leaves, 0);
  }
  const MpScaleLogResult left = step(MpRingAction::Copy, 2160, 2160);
  EXPECT_FALSE(log.active);
  EXPECT_TRUE(left.log_leave);
  EXPECT_EQ(left.leave_total_scale_frames, 5u);
  EXPECT_EQ(leaves, 1);

  // 離開後穩定 30 秒：不再印進入、離開或摘要
  for (uint64_t i = 0; i < 120u * 30u; ++i) {
    step(MpRingAction::Copy, 2160, 2160);
  }
  EXPECT_EQ(enters, 1);
  EXPECT_EQ(leaves, 1);
  EXPECT_EQ(summaries, 0);

  // 10 秒以上後再進入縮放：累計縮放幀數接續累計，且不補印過期摘要
  const MpScaleLogResult reenter = step(MpRingAction::BlitScale, 1900, 1900);
  EXPECT_TRUE(reenter.log_enter);
  EXPECT_FALSE(reenter.log_summary);
  EXPECT_EQ(log.total_scale_frames, 6u);
}

TEST(DualGpu, MpScaleLog50CyclesIn10s) {
  MpScaleLog log;
  int enters = 0, leaves = 0;
  std::vector<MpScaleSummary> summaries;
  constexpr uint64_t kT0 = 100000000000ull;
  uint64_t f = 0;
  auto step = [&](MpRingAction act, uint32_t w, uint32_t h) {
    const uint64_t now = kT0 + (f++ * 1000000000ull) / 120u;
    const MpScaleLogResult r = log.on_frame(act, w, h, now);
    if (r.log_enter) ++enters;
    if (r.log_leave) ++leaves;
    if (r.log_summary) summaries.push_back(r.summary);
    return r;
  };

  // 第 1 次以 30 幀 Copy 離開（約 0.25 秒），使「離開」在第 10 秒內不會重複印出
  step(MpRingAction::BlitScale, 2030, 2030);
  for (uint32_t i = 0; i < kMpScaleLeaveFrames; ++i) step(MpRingAction::Copy, 2160, 2160);
  // 第 2～49 次在 10 秒內快速進出（立即離開）
  for (int c = 2; c <= 49; ++c) {
    step(MpRingAction::BlitScale, 1900, 1900);
    step(MpRingAction::Rebuild, 2160, 2160);
  }
  // 第 50 次進入後持續縮放到滿 10 秒（第 1200 幀）並於第 10 秒剛好觸發第 50 次離開
  while (f < 1200u) {
    step(MpRingAction::BlitScale, 2030, 2030);
  }
  step(MpRingAction::Rebuild, 2160, 2160);

  EXPECT_EQ(enters, 1);
  EXPECT_EQ(leaves, 1);
  ASSERT_EQ(summaries.size(), 1u);
  EXPECT_EQ(summaries[0].enters, 50u);
  EXPECT_EQ(summaries[0].leaves, 50u);
  EXPECT_EQ(summaries[0].min_w, 1900u);
  EXPECT_EQ(summaries[0].max_w, 2160u);
}

TEST(DualGpu, MpCapResetPolicy) {
  const MpCapResetPolicy disc = mp_cap_reset_policy(MpCapResetKind::Disconnect);
  EXPECT_EQ(disc.reconnect_delay_ns, kMpCapReconnectDelayNs);
  EXPECT_EQ(disc.reconnect_delay_ns, 500000000ull);
  EXPECT_TRUE(disc.count_disconnect);

  const MpCapResetPolicy rebuild = mp_cap_reset_policy(MpCapResetKind::PlannedRebuild);
  EXPECT_EQ(rebuild.reconnect_delay_ns, 0ull);
  EXPECT_FALSE(rebuild.count_disconnect);
}

TEST(DualGpu, DualModeBothDisconnectHoldThenPattern) {
  using namespace std::chrono_literals;
  const auto t0 = std::chrono::steady_clock::time_point(10s);
  auto check_from = [&](platf::linux_vr::DualMode start_mode) {
    platf::linux_vr::DualModeTracker tr;
    if (start_mode == platf::linux_vr::DualMode::Pair) {
      ASSERT_EQ(tr.decide({-1, 0, 1, true, t0}).mode, platf::linux_vr::DualMode::Pair);
    } else if (start_mode == platf::linux_vr::DualMode::Sbs) {
      ASSERT_EQ(tr.decide({0, -1, -1, false, t0}).mode, platf::linux_vr::DualMode::Sbs);
    } else if (start_mode == platf::linux_vr::DualMode::Mono) {
      ASSERT_EQ(tr.decide({-1, 0, -1, false, t0}).mode, platf::linux_vr::DualMode::Pattern);
      ASSERT_EQ(tr.decide({-1, 0, -1, false, t0 + 700ms}).mode, platf::linux_vr::DualMode::Mono);
    } else if (start_mode == platf::linux_vr::DualMode::Hold) {
      ASSERT_EQ(tr.decide({-1, 0, 1, true, t0}).mode, platf::linux_vr::DualMode::Pair);
      ASSERT_EQ(tr.decide({-1, 0, -1, false, t0 + 10ms}).mode, platf::linux_vr::DualMode::Hold);
    }

    const auto d0 = tr.decide({-1, -1, -1, false, t0 + 1000ms});
    EXPECT_EQ(d0.mode, platf::linux_vr::DualMode::Hold);
    EXPECT_EQ(d0.src[0], -1);
    EXPECT_EQ(d0.src[1], -1);
    EXPECT_TRUE(d0.log_both_hold);
    EXPECT_FALSE(d0.log_both_resumed);

    const auto d1 = tr.decide({-1, -1, -1, false, t0 + 1699ms});
    EXPECT_EQ(d1.mode, platf::linux_vr::DualMode::Hold);
    EXPECT_FALSE(d1.log_both_hold);
    EXPECT_FALSE(tr.deadline_reached(t0 + 1699ms));
    EXPECT_TRUE(tr.deadline_reached(t0 + 1700ms));

    const auto d2 = tr.decide({-1, -1, -1, false, t0 + 1700ms});
    EXPECT_EQ(d2.mode, platf::linux_vr::DualMode::Pattern);
    EXPECT_FALSE(d2.log_both_hold);

    const auto d3 = tr.decide({-1, -1, -1, false, t0 + 1800ms});
    EXPECT_EQ(d3.mode, platf::linux_vr::DualMode::Pattern);
    EXPECT_FALSE(d3.log_both_hold);
  };

  check_from(platf::linux_vr::DualMode::Pair);
  check_from(platf::linux_vr::DualMode::Sbs);
  check_from(platf::linux_vr::DualMode::Mono);
  check_from(platf::linux_vr::DualMode::Hold);
}

TEST(DualGpu, DualModeBothReconnectWithinGraceResumesPair) {
  using namespace std::chrono_literals;
  const auto t0 = std::chrono::steady_clock::time_point(10s);
  {
    platf::linux_vr::DualModeTracker tr;
    ASSERT_EQ(tr.decide({-1, 0, 1, true, t0}).mode, platf::linux_vr::DualMode::Pair);

    const auto d_drop = tr.decide({-1, -1, -1, false, t0 + 100ms});
    EXPECT_EQ(d_drop.mode, platf::linux_vr::DualMode::Hold);
    EXPECT_TRUE(d_drop.log_both_hold);

    const auto d_back = tr.decide({-1, 2, 3, true, t0 + 142ms});
    EXPECT_EQ(d_back.mode, platf::linux_vr::DualMode::Pair);
    EXPECT_EQ(d_back.src[0], 2);
    EXPECT_EQ(d_back.src[1], 3);
    EXPECT_TRUE(d_back.log_both_resumed);
    EXPECT_EQ(d_back.resumed_ms, 42);
  }
  {
    // 實際 socket／pipe 分兩則斷線、再分兩則重連的順序
    platf::linux_vr::DualModeTracker tr;
    ASSERT_EQ(tr.decide({-1, 0, 1, true, t0}).mode, platf::linux_vr::DualMode::Pair);

    const auto d1 = tr.decide({-1, -1, 1, false, t0 + 100ms});
    EXPECT_EQ(d1.mode, platf::linux_vr::DualMode::Hold);
    EXPECT_FALSE(d1.log_both_hold);

    const auto d2 = tr.decide({-1, -1, -1, false, t0 + 101ms});
    EXPECT_EQ(d2.mode, platf::linux_vr::DualMode::Hold);
    EXPECT_TRUE(d2.log_both_hold);

    const auto d3 = tr.decide({-1, 2, -1, false, t0 + 105ms});
    EXPECT_EQ(d3.mode, platf::linux_vr::DualMode::Hold);
    EXPECT_FALSE(d3.log_both_hold);
    EXPECT_FALSE(d3.log_both_resumed);

    const auto d4 = tr.decide({-1, 2, 3, true, t0 + 111ms});
    EXPECT_EQ(d4.mode, platf::linux_vr::DualMode::Pair);
    EXPECT_EQ(d4.src[0], 2);
    EXPECT_EQ(d4.src[1], 3);
    EXPECT_TRUE(d4.log_both_resumed);
    EXPECT_EQ(d4.resumed_ms, 10);
  }
}

TEST(DualGpu, DualModePatternStaysPatternWithoutHold) {
  using namespace std::chrono_literals;
  const auto t0 = std::chrono::steady_clock::time_point(10s);
  platf::linux_vr::DualModeTracker tr;
  for (const auto dt : {0ms, 100ms, 800ms}) {
    const auto d = tr.decide({-1, -1, -1, false, t0 + dt});
    EXPECT_EQ(d.mode, platf::linux_vr::DualMode::Pattern);
    EXPECT_FALSE(d.log_both_hold);
    EXPECT_FALSE(d.log_both_resumed);
    EXPECT_FALSE(tr.deadline_reached(t0 + dt));
  }
}

TEST(DualGpu, DualModeLoneEyeBehaviorUnchanged) {
  using namespace std::chrono_literals;
  const auto t0 = std::chrono::steady_clock::time_point(10s);
  {
    // 開場只有一隻眼：700 ms 內維持 Pattern，之後切 Mono
    platf::linux_vr::DualModeTracker tr;
    EXPECT_EQ(tr.decide({-1, 0, -1, false, t0}).mode, platf::linux_vr::DualMode::Pattern);
    EXPECT_EQ(tr.decide({-1, 0, -1, false, t0 + 699ms}).mode, platf::linux_vr::DualMode::Pattern);
    const auto d_mono = tr.decide({-1, 0, -1, false, t0 + 700ms});
    EXPECT_EQ(d_mono.mode, platf::linux_vr::DualMode::Mono);
    EXPECT_EQ(d_mono.src[0], 0);
    EXPECT_EQ(d_mono.src[1], 0);
  }
  {
    // 原本 Pair 剩一隻眼：先 Hold 最多 700 ms，超時變 Mono；沒超時回來恢復 Pair 且不印 both-eyes log
    platf::linux_vr::DualModeTracker tr;
    ASSERT_EQ(tr.decide({-1, 0, 1, true, t0}).mode, platf::linux_vr::DualMode::Pair);
    const auto d_hold = tr.decide({-1, 0, -1, false, t0 + 50ms});
    EXPECT_EQ(d_hold.mode, platf::linux_vr::DualMode::Hold);
    EXPECT_FALSE(d_hold.log_both_hold);
    EXPECT_EQ(tr.decide({-1, 0, -1, false, t0 + 749ms}).mode, platf::linux_vr::DualMode::Hold);
    const auto d_pair = tr.decide({-1, 0, 1, true, t0 + 749ms});
    EXPECT_EQ(d_pair.mode, platf::linux_vr::DualMode::Pair);
    EXPECT_FALSE(d_pair.log_both_resumed);

    ASSERT_EQ(tr.decide({-1, 0, -1, false, t0 + 800ms}).mode, platf::linux_vr::DualMode::Hold);
    const auto d_mono = tr.decide({-1, 0, -1, false, t0 + 1500ms});
    EXPECT_EQ(d_mono.mode, platf::linux_vr::DualMode::Mono);
    EXPECT_EQ(d_mono.src[0], 0);
  }
}
