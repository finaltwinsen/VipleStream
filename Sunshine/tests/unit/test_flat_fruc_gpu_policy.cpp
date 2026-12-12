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

TEST(FlatFrucGpuPolicy, DiscreteKeepsOriginalCellRule) {
  EXPECT_EQ(initial_cell_log2(false, 8000), coarse_cell_log2);   // 低碼率 32 px
  EXPECT_EQ(initial_cell_log2(false, 20000), default_cell_log2); // 一般 16 px
  EXPECT_EQ(initial_cell_log2(false, 0), default_cell_log2);
}

TEST(FlatFrucGpuPolicy, IntegratedStartsOneStepCoarser) {
  EXPECT_EQ(initial_cell_log2(true, 8000), max_cell_log2);       // 32 → 64 px
  EXPECT_EQ(initial_cell_log2(true, 20000), coarse_cell_log2);   // 16 → 32 px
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
