/**
 * @file tests/unit/test_nvenc_cuda_tune.cpp
 * @brief §VR-CUDA-TUNE：使用者的 NVENC 設定套到 CUDA 編碼器、編碼時間把關（nvenc/nvenc_cuda_tune.h）
 */
#include "../tests_common.h"

#include <cstdlib>
#include <src/nvenc/nvenc_cuda_tune.h>

using namespace nvenc::cuda_tune;
using nvenc::nvenc_config;
using nvenc::nvenc_split_encode;
using nvenc::nvenc_two_pass;

namespace {
  void feed(speed_guard_t &g, double ms, int hz, int frames) {
    for (int i = 0; i < frames; ++i) {
      g.note(ms, hz);
    }
  }
}  // namespace

// 設定檔什麼都沒寫：跟沒有這個功能時一樣，而且沒有東西可以退
TEST(NvencCudaTune, UntouchedConfigIsBuiltIn) {
  const tune_t t = from_config(nvenc_config {});
  EXPECT_TRUE(t.built_in());
  EXPECT_EQ(t.preset, 1);
  EXPECT_FALSE(t.two_pass.has_value());
  EXPECT_FALSE(t.spatial_aq.has_value());
  EXPECT_EQ(t.vbv_increase_pct, 0);
  EXPECT_EQ(ladder(t).size(), 1u);
}

// 寫了就套，就算寫的值跟程式的預設相同（網頁把 AQ 打開時就是這樣）；沒寫的那幾項不跟著動
TEST(NvencCudaTune, OnlyWrittenKeysApply) {
  nvenc_config c;
  c.adaptive_quantization_set = true;
  tune_t t = from_config(c);
  EXPECT_EQ(t.spatial_aq, std::optional<bool>(true));
  EXPECT_FALSE(t.two_pass.has_value());
  EXPECT_EQ(t.vbv_increase_pct, 0);
  EXPECT_EQ(t.preset, 1);

  c = {};
  c.quality_preset = 5;
  c.quality_preset_set = true;
  c.two_pass = nvenc_two_pass::disabled;
  c.two_pass_set = true;
  c.vbv_percentage_increase = 50;
  c.vbv_percentage_increase_set = true;
  c.split_encode = nvenc_split_encode::two;
  t = from_config(c);
  EXPECT_EQ(t.preset, 5);
  EXPECT_EQ(t.two_pass, std::optional(nvenc_two_pass::disabled));
  EXPECT_FALSE(t.spatial_aq.has_value());
  EXPECT_EQ(t.vbv_increase_pct, 50);
  EXPECT_EQ(t.split, nvenc_split_encode::two);
  EXPECT_EQ(describe(t), "P5/twopass:disabled/aq:preset/vbv:+50%/split:two");
}

// disabled 是「不設」，驅動仍可能自己分（AUTO_MODE＝0）；log 不可以寫成關掉
TEST(NvencCudaTune, SplitNames) {
  tune_t t;
  EXPECT_EQ(describe(t), "P1/twopass:preset/aq:preset/vbv:+0%/split:default");
  t.split = nvenc_split_encode::native_off;
  EXPECT_EQ(describe(t), "P1/twopass:preset/aq:preset/vbv:+0%/split:native_off");
}

TEST(NvencCudaTune, LadderGoesDownToFastest) {
  tune_t t;
  t.preset = 7;
  t.two_pass = nvenc_two_pass::full_resolution;
  t.spatial_aq = true;
  t.vbv_increase_pct = 40;
  const auto l = ladder(t);
  ASSERT_EQ(l.size(), 4u);
  EXPECT_EQ(l[0], t);
  EXPECT_EQ(l[1].preset, 4);
  EXPECT_EQ(l[1].two_pass, std::optional(nvenc_two_pass::quarter_resolution));
  EXPECT_EQ(l[2].preset, 1);
  EXPECT_EQ(l[2].spatial_aq, std::optional<bool>(true));
  EXPECT_EQ(l[3].preset, 1);
  EXPECT_FALSE(l[3].two_pass.has_value());
  EXPECT_FALSE(l[3].spatial_aq.has_value());
  EXPECT_EQ(l[3].vbv_increase_pct, 40);  // VBV 跟快慢無關
}

// §REVIEW-1224 P4：P1 自己就帶 quarter_res，單獨把它拿掉不是更快的一級（只多一張 IDR）
TEST(NvencCudaTune, QuarterResAloneIsNotAStep) {
  tune_t t;
  t.two_pass = nvenc_two_pass::quarter_resolution;
  EXPECT_EQ(ladder(t).size(), 1u);  // 沒有更快的：不把關

  t.preset = 4;
  auto l = ladder(t);
  ASSERT_EQ(l.size(), 2u);
  EXPECT_EQ(l[1].preset, 1);

  t.preset = 1;
  t.two_pass = nvenc_two_pass::full_resolution;
  l = ladder(t);
  ASSERT_EQ(l.size(), 2u);
  EXPECT_EQ(l[1].two_pass, std::optional(nvenc_two_pass::quarter_resolution));

  t.two_pass = nvenc_two_pass::quarter_resolution;
  t.spatial_aq = true;  // AQ 拿掉是真的比較快
  l = ladder(t);
  ASSERT_EQ(l.size(), 2u);
  EXPECT_TRUE(l[1].built_in());
}

// 所有組合：每一級 preset 不升、差距不超過 kPresetStep、每一級都真的比上一級少做事（quarter_res 跟 P1 帶的一樣）、
// 最後一級一定是 P1 而且沒有 full_res／明確打開的 AQ、明確關掉的留著
TEST(NvencCudaTune, LadderInvariants) {
  const auto at_driver = [](tune_t t) {  // P1 時驅動看到的樣子
    if (t.preset == 1 && t.two_pass == nvenc_two_pass::quarter_resolution) {
      t.two_pass.reset();
    }
    return t;
  };
  const std::optional<nvenc_two_pass> passes[] = {std::nullopt, nvenc_two_pass::disabled, nvenc_two_pass::quarter_resolution, nvenc_two_pass::full_resolution};
  const std::optional<bool> aqs[] = {std::nullopt, false, true};
  for (int preset = 1; preset <= 7; ++preset) {
    for (const auto &pass : passes) {
      for (const auto &aq : aqs) {
        tune_t t;
        t.preset = preset;
        t.two_pass = pass;
        t.spatial_aq = aq;
        const auto l = ladder(t);
        ASSERT_FALSE(l.empty());
        EXPECT_EQ(l[0], t);
        for (size_t i = 1; i < l.size(); ++i) {
          EXPECT_LE(l[i].preset, l[i - 1].preset);
          EXPECT_LE(l[i - 1].preset - l[i].preset, kPresetStep);
          EXPECT_FALSE(at_driver(l[i]) == at_driver(l[i - 1]));
        }
        EXPECT_EQ(l.back().preset, 1);
        EXPECT_FALSE(l.back().two_pass == nvenc_two_pass::full_resolution);
        EXPECT_FALSE(l.back().spatial_aq == true);
        EXPECT_EQ(l.back().spatial_aq == false, aq == false);
        EXPECT_EQ(l.back().two_pass == nvenc_two_pass::disabled, pass == nvenc_two_pass::disabled);
      }
    }
  }
}

TEST(NvencCudaTune, GuardStaysWhenWithinBudget) {
  speed_guard_t g;
  feed(g, 6.0, 144, 5000);  // 預算 6.25 ms
  EXPECT_EQ(g.want(0, 3), 0);
}

TEST(NvencCudaTune, GuardStepsOnceWhenAverageIsOver) {
  speed_guard_t g;
  feed(g, 7.0, 144, speed_guard_t::kSkipFrames + 144 + 143);
  EXPECT_EQ(g.want(0, 3), 0);  // 第二個窗口還沒滿
  g.note(7.0, 144);
  EXPECT_EQ(g.want(0, 3), 1);
  EXPECT_EQ(g.want(3, 3), 3);  // 沒有更快的了
  EXPECT_NEAR(g.last_window().avg_ms(), 7.0, 1e-9);
  EXPECT_EQ(g.last_window().over, 144);
  g.reset();  // 換好設定之後：變快就留在這一級，不會升回去
  EXPECT_EQ(g.want(1, 3), 1);
  feed(g, 2.0, 144, 5000);
  EXPECT_EQ(g.want(1, 3), 1);
}

TEST(NvencCudaTune, GuardJumpsToLastWhenFarOver) {
  speed_guard_t g;
  feed(g, 20.0, 90, speed_guard_t::kSkipFrames + 90);  // 預算 10 ms
  EXPECT_EQ(g.want(0, 3), 0);  // 一個窗口不夠（遊戲讀取的尖峰）
  feed(g, 20.0, 90, 90);
  EXPECT_EQ(g.want(0, 3), 3);
}

// 一次卡頓不動；一成以上的幀持續超過才退
TEST(NvencCudaTune, GuardIgnoresOneBurst) {
  speed_guard_t g;
  feed(g, 3.0, 90, speed_guard_t::kSkipFrames);
  feed(g, 12.0, 90, 20);
  feed(g, 3.0, 90, 70);
  EXPECT_EQ(g.want(0, 3), 0);
  feed(g, 3.0, 90, 90);
  EXPECT_EQ(g.want(0, 3), 0);
  for (int w = 0; w < 2; ++w) {
    EXPECT_EQ(g.want(0, 3), 0);
    feed(g, 12.0, 90, 9);
    feed(g, 3.0, 90, 81);
  }
  EXPECT_EQ(g.want(0, 3), 1);
}

// 場次中途換更新率：門檻跟著換，舊門檻下的半個窗口與還沒套用的判定作廢
TEST(NvencCudaTune, GuardFollowsRefreshRate) {
  speed_guard_t g;
  feed(g, 8.0, 90, speed_guard_t::kSkipFrames + 89);
  feed(g, 8.0, 144, 287);
  EXPECT_EQ(g.want(0, 3), 0);
  g.note(8.0, 144);
  EXPECT_EQ(g.want(0, 3), 1);
  g.note(8.0, 90);
  EXPECT_EQ(g.want(0, 3), 0);
}

TEST(NvencCudaTune, GuardIgnoresBadSamples) {
  speed_guard_t g;
  feed(g, -1.0, 90, 1000);
  feed(g, 50.0, 0, 1000);
  EXPECT_EQ(g.want(0, 3), 0);
}

// 兩張卡各自判斷，但兩眼最多差一級
TEST(NvencCudaTune, PairLevels) {
  using a2 = std::array<int, 2>;
  EXPECT_EQ(pair_levels({0, 0}, {0, 0}, {3, 3}), (a2 {0, 0}));
  EXPECT_EQ(pair_levels({0, 0}, {0, 1}, {3, 3}), (a2 {0, 1}));
  EXPECT_EQ(pair_levels({0, 1}, {0, 2}, {3, 3}), (a2 {1, 2}));
  EXPECT_EQ(pair_levels({0, 0}, {3, 0}, {3, 3}), (a2 {3, 2}));
  EXPECT_EQ(pair_levels({0, 2}, {0, 2}, {3, 3}), (a2 {1, 2}));  // 一隻眼重開後回到 0：跟上另一隻
  EXPECT_EQ(pair_levels({0, 0}, {0, 3}, {0, 3}), (a2 {0, 3}));  // 左眼的驅動不收更快的設定：留在原地
  EXPECT_EQ(pair_levels({2, 0}, {0, 0}, {3, 3}), (a2 {2, 1}));  // 不往回升
  EXPECT_EQ(pair_levels({3, 0}, {3, 0}, {3, 3}), (a2 {3, 2}));  // 左眼開的時候就不收使用者設定（內建值＝最後一級）：右眼跟上
  // 套用一次就穩定
  for (int l = 0; l <= 3; ++l) {
    for (int r = 0; r <= 3; ++r) {
      const a2 once = pair_levels({l, r}, {l, r}, {3, 3});
      EXPECT_EQ(pair_levels(once, once, {3, 3}), once);
      EXPECT_LE(std::abs(once[0] - once[1]), 1);
    }
  }
}

TEST(NvencCudaTune, LevelMemory) {
  level_memory_t m;
  EXPECT_EQ(m.recall("a", 0.0), 0);
  m.remember("a", 2, 100.0);
  EXPECT_EQ(m.recall("a", 130.0), 2);
  EXPECT_EQ(m.recall("b", 130.0), 0);
  EXPECT_EQ(m.recall("a", 161.0), 0);  // 隔太久：新的場次重新量
  m.remember("a", 1, 140.0);
  EXPECT_EQ(m.recall("a", 150.0), 2);  // 同一場裡不往回升
  m.remember("a", 1, 500.0);
  EXPECT_EQ(m.recall("a", 510.0), 1);
  m.remember("c", 1, 0.0, true);
  EXPECT_EQ(m.recall("c", 1e6), 1);
}
