/**
 * @file tests/linux_vr/test_dualgpu.cpp
 * @brief §VR-DUALGPU：一卡一眼的雙卡條件與整體判斷（純函式）；NVML 探測只做煙霧測試（結果依機器而定）。
 */
#include "src/platform/linux/vr_gpu_probe.h"
#include "src/vr/vr_dualgpu_decision.h"
#include "src/vr/vr_dualgpu_profiles.h"
#include "tools/linux_vr/common/viple_vr_ipc.h"

#include <gtest/gtest.h>
#include <iostream>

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
