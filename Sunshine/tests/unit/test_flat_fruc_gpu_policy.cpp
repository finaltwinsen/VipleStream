/**
 * @file tests/unit/test_flat_fruc_gpu_policy.cpp
 * @brief §FLAT-FRUC-SRV-IGPU：內顯判定與向量格子選擇的單元測試（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/flat_fruc_gpu_policy.h>

using namespace flat_fruc_gpu;

namespace {
  constexpr unsigned long long MB = 1024ull * 1024ull;
}

TEST(FlatFrucGpuPolicy, IntelIgpuIsIntegrated) {
  EXPECT_EQ(classify(vendor_intel, 128 * MB), kind_e::integrated);
  EXPECT_EQ(classify(vendor_intel, 0), kind_e::integrated);
}

TEST(FlatFrucGpuPolicy, IntelDiscreteGpuIsDiscrete) {
  EXPECT_EQ(classify(vendor_intel, 8ull * 1024 * MB), kind_e::discrete);  // Arc 等
}

TEST(FlatFrucGpuPolicy, AmdApuIsIntegrated) {
  EXPECT_EQ(classify(vendor_amd, 512 * MB), kind_e::integrated);
}

TEST(FlatFrucGpuPolicy, AmdDiscreteGpuIsDiscrete) {
  EXPECT_EQ(classify(vendor_amd, 8ull * 1024 * MB), kind_e::discrete);
}

TEST(FlatFrucGpuPolicy, NvidiaIsAlwaysDiscrete) {
  EXPECT_EQ(classify(vendor_nvidia, 0), kind_e::discrete);
  EXPECT_EQ(classify(vendor_nvidia, 8ull * 1024 * MB), kind_e::discrete);
}

TEST(FlatFrucGpuPolicy, MicrosoftBasicRenderIsIntegrated) {
  EXPECT_EQ(classify(vendor_microsoft, 0), kind_e::integrated);
}

TEST(FlatFrucGpuPolicy, UnknownVendorStaysUnknown) {
  EXPECT_EQ(classify(0x1234, 4ull * 1024 * MB), kind_e::unknown);
  EXPECT_EQ(classify(0x1234, 0), kind_e::unknown);

  // UMA 旗標優先：AMD APU 分到 4 GB 專用記憶體仍是內顯；UMA=0 的 AMD 小記憶體卡是獨顯。
  EXPECT_EQ(classify(vendor_amd, 4ull * 1024 * MB, false, 1), kind_e::integrated);
  EXPECT_EQ(classify(vendor_intel, 8ull * 1024 * MB, false, 1), kind_e::integrated);
  EXPECT_EQ(classify(vendor_amd, 512 * MB, false, 0), kind_e::discrete);
  EXPECT_EQ(classify(vendor_amd, 512 * MB, false, -1), kind_e::integrated);  // 查不到時退回看記憶體大小
  EXPECT_EQ(classify(vendor_microsoft, 0, false, 0), kind_e::integrated);    // 軟體轉譯仍算內顯
}

TEST(FlatFrucGpuPolicy, SoftwareAdapterIsIntegrated) {
  EXPECT_EQ(classify(vendor_nvidia, 8ull * 1024 * MB, true), kind_e::integrated);
}

TEST(FlatFrucGpuPolicy, FullSizeKeepsOriginalCellRule) {
  EXPECT_EQ(initial_cell_log2(false, 8000), coarse_cell_log2);   // 低碼率 32 px
  EXPECT_EQ(initial_cell_log2(false, 20000), default_cell_log2); // 一般 16 px
  EXPECT_EQ(initial_cell_log2(false, 0), default_cell_log2);
}

TEST(FlatFrucGpuPolicy, HalfInputAlwaysStartsAt32) {
  EXPECT_EQ(initial_cell_log2(true, 8000), coarse_cell_log2);
  EXPECT_EQ(initial_cell_log2(true, 20000), coarse_cell_log2);
  EXPECT_EQ(initial_cell_log2(true, 0), coarse_cell_log2);
  // 量到實際尺寸才發現要縮時補到 32 px；已經加粗過的不動
  EXPECT_EQ(cell_for_input(true, default_cell_log2), coarse_cell_log2);
  EXPECT_EQ(cell_for_input(true, max_cell_log2), max_cell_log2);
  EXPECT_EQ(cell_for_input(false, default_cell_log2), default_cell_log2);
}

TEST(FlatFrucGpuPolicy, HalfInputForIntegratedAndLargeSources) {
  EXPECT_TRUE(half_input(true, 1920, 1080));
  EXPECT_TRUE(half_input(true, 1280, 720));
  EXPECT_FALSE(half_input(false, 1920, 1080));
  EXPECT_FALSE(half_input(false, 2560, 1440));
  EXPECT_FALSE(half_input(false, 1440, 2560));  // 直立螢幕
  EXPECT_TRUE(half_input(false, 2560, 1600));
  EXPECT_TRUE(half_input(false, 3440, 1440));
  EXPECT_TRUE(half_input(false, 3840, 2160));
}

// §FLAT-MV-WIDE：獨顯水平找得到 512 像素（30 fps 時每秒 15360 像素），內顯維持原本的成本
TEST(FlatFrucGpuPolicy, DiscreteCardsSearchFartherSideways) {
  EXPECT_EQ(search_columns(false), 32u);
  EXPECT_EQ(search_columns(true), 8u);
}

TEST(FlatFrucGpuPolicy, HalfKeepsTheWireGrid) {
  // 標頭的格數一律是 ceil(原始尺寸／格子)，client 照它換算；縮一半、奇數尺寸也不能差一格
  for (int cell_log2 = coarse_cell_log2; cell_log2 <= max_cell_log2; ++cell_log2) {
    const int cell = 1 << cell_log2;
    for (int n = 128; n <= 4200; ++n) {
      const auto h = plan_estimate(true, n, n + 1, cell_log2);
      ASSERT_EQ(h.gw, (n + cell - 1) / cell) << n << " cell " << cell;
      ASSERT_EQ(h.gh, (n + 1 + cell - 1) / cell) << n << " cell " << cell;
      // 併格不會漏掉右邊與下面的 1/8 格
      ASSERT_GE(h.gw * h.pack_k, h.g8w) << n;
      ASSERT_LT((h.gw - 1) * h.pack_k, h.g8w) << n;
    }
  }
}

TEST(FlatFrucGpuPolicy, EstimatePlanDimensions) {
  const auto full = plan_estimate(false, 1920, 1080, default_cell_log2);
  EXPECT_EQ(full.w, 1920);
  EXPECT_EQ(full.h, 1080);
  EXPECT_EQ(full.g8w, 240);
  EXPECT_EQ(full.g8h, 135);
  EXPECT_EQ(full.g16w, 120);
  EXPECT_EQ(full.g16h, 68);
  EXPECT_EQ(full.gw, 120);
  EXPECT_EQ(full.gh, 68);
  EXPECT_EQ(full.pack_k, 2);
  EXPECT_FLOAT_EQ(full.step, 1.0f);

  const auto half = plan_estimate(true, 1920, 1080, coarse_cell_log2);
  EXPECT_EQ(half.w, 960);
  EXPECT_EQ(half.h, 540);
  EXPECT_EQ(half.g8w, 120);
  EXPECT_EQ(half.g8h, 68);
  EXPECT_EQ(half.gw, 60);
  EXPECT_EQ(half.gh, 34);
  EXPECT_EQ(half.pack_k, 2);
  EXPECT_FLOAT_EQ(half.step, 0.5f);  // 估計器的半個像素＝原始畫面的一個像素，線上單位不變

  EXPECT_EQ(plan_estimate(true, 1920, 1080, max_cell_log2).pack_k, 4);
  EXPECT_EQ(plan_estimate(false, 1920, 1080, coarse_cell_log2).pack_k, 4);
  EXPECT_EQ(plan_estimate(false, 1920, 1080, min_cell_log2).pack_k, 1);
}

TEST(FlatFrucGpuPolicy, OnlyIntegratedCanCoarsenFurther) {
  EXPECT_TRUE(can_coarsen(true, coarse_cell_log2));
  EXPECT_TRUE(can_coarsen(true, default_cell_log2));
  EXPECT_FALSE(can_coarsen(true, max_cell_log2));
  EXPECT_FALSE(can_coarsen(false, default_cell_log2));
}

TEST(FlatFrucGpuPolicy, CoarserClampsAtMaximum) {
  EXPECT_EQ(coarser(coarse_cell_log2), max_cell_log2);
  EXPECT_EQ(coarser(max_cell_log2), max_cell_log2);
}
