/**
 * @file tests/unit/test_dualgpu_vrs_map.cpp
 * @brief 異色瞳不對稱：清晰區的中心要落在弱卡畫的那隻眼，並排時不可以碰到另一眼。
 */
#include "../tests_common.h"

#include "../../tools/linux_vr/dualgpu/viple_layer_spirv_ms.h"
#include "../../tools/linux_vr/dualgpu/viple_layer_vrs_map.h"

TEST(DualGpuVrsMap, WholeEyeIsCentred) {
  EXPECT_NEAR(vrsmap::radius(1000, 500, 2000, 1000, vrsmap::whole), 0.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(2000, 500, 2000, 1000, vrsmap::whole), 1.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(1000, 0, 2000, 1000, vrsmap::whole), 1.0f, 1e-5f);
}

TEST(DualGpuVrsMap, SideBySideUsesTheRightHalf) {
  EXPECT_NEAR(vrsmap::radius(3000, 1000, 4000, 2000, vrsmap::right_half), 0.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(4000, 1000, 4000, 2000, vrsmap::right_half), 1.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(2000, 1000, 4000, 2000, vrsmap::right_half), 1.0f, 1e-5f);  // 中線右側：右眼的左緣
  for (float x = 0; x < 2000; x += 50) {
    EXPECT_EQ(vrsmap::radius(x, 10, 4000, 2000, vrsmap::right_half), 0.0f) << x;  // 左眼維持 1x1
  }
}

TEST(DualGpuVrsMap, RightHalfMatchesASeparateEye) {
  for (float x = 5; x < 2000; x += 97) {
    for (float y = 5; y < 2000; y += 113) {
      EXPECT_NEAR(vrsmap::radius(2000 + x, y, 4000, 2000, vrsmap::right_half), vrsmap::radius(x, y, 2000, 2000, vrsmap::whole), 1e-4f);
    }
  }
}

TEST(DualGpuVrsMap, SampleCapOnlyLowers) {
  EXPECT_EQ(vrsmap::cap_samples(8, 4), 4u);
  EXPECT_EQ(vrsmap::cap_samples(4, 4), 4u);
  EXPECT_EQ(vrsmap::cap_samples(2, 4), 2u);
  EXPECT_EQ(vrsmap::cap_samples(1, 4), 1u);
  EXPECT_EQ(vrsmap::cap_samples(8, 0), 8u);
}

TEST(DualGpuVrsMap, CapSettingAcceptsOnlyTwoAndFour) {
  EXPECT_EQ(vrsmap::parse_cap("4"), 4u);
  EXPECT_EQ(vrsmap::parse_cap("2"), 2u);
  for (const char *v : {"", "0", "1", "8", "16", "off", "4x", "24"}) {
    EXPECT_EQ(vrsmap::parse_cap(v), 0u) << v;
  }
  EXPECT_EQ(vrsmap::parse_cap(nullptr), 0u);
}

namespace {
  constexpr uint32_t op(uint32_t code, uint32_t words) {
    return words << 16 | code;
  }

  /// 一個函式裡一筆影像讀取：mask 決定有哪些運算元，取樣編號是最後一個（id 50）
  std::vector<uint32_t> module_with_fetch(uint32_t code, uint32_t mask, std::vector<uint32_t> before, bool with_int) {
    std::vector<uint32_t> w {vrsspv::kMagic, 0x10300, 0, 100, 0};
    if (with_int) w.insert(w.end(), {op(21, 4), 7, 32, 1});
    w.insert(w.end(), {op(54, 5), 1, 2, 0, 3, op(248, 2), 4});
    before.push_back(50);
    w.insert(w.end(), {op(code, (uint32_t) (6 + before.size())), 10, 11, 12, 13, mask});
    w.insert(w.end(), before.begin(), before.end());
    w.insert(w.end(), {op(253, 1), op(56, 1)});
    return w;
  }
}  // namespace

TEST(DualGpuSpirvMs, WrapsTheSampleNumberOnly) {
  for (uint32_t code : {95u, 98u, 313u, 320u}) {
    std::vector<uint32_t> out;
    const auto in = module_with_fetch(code, 0x40, {}, true);
    ASSERT_TRUE(vrsspv::ms_wrap(in.data(), in.size(), 4, out));
    EXPECT_EQ(out.size(), in.size() + 4 + 5);
    EXPECT_EQ(out[3], 102u);
    // 型別之後、函式之前多一個常數 3
    EXPECT_EQ(std::vector<uint32_t>(out.begin() + 9, out.begin() + 13), (std::vector<uint32_t> {op(43, 4), 7, 100, 3}));
    const size_t at = 13 + 7;
    EXPECT_EQ(std::vector<uint32_t>(out.begin() + at, out.begin() + at + 5), (std::vector<uint32_t> {op(199, 5), 7, 101, 50, 100}));
    EXPECT_EQ(std::vector<uint32_t>(out.begin() + at + 5, out.begin() + at + 12), (std::vector<uint32_t> {op(code, 7), 10, 11, 12, 13, 0x40, 101}));
  }
}

TEST(DualGpuSpirvMs, FindsTheSampleAfterOtherOperands) {
  std::vector<uint32_t> out;
  const auto a = module_with_fetch(95, 0x42, {60}, true);  // Lod
  ASSERT_TRUE(vrsspv::ms_wrap(a.data(), a.size(), 2, out));
  EXPECT_EQ(out[out.size() - 4], 60u);
  EXPECT_EQ(out[out.size() - 3], 101u);
  const auto b = module_with_fetch(95, 0x4c, {60, 61, 62}, true);  // Grad（兩個）＋ConstOffset
  ASSERT_TRUE(vrsspv::ms_wrap(b.data(), b.size(), 2, out));
  EXPECT_EQ(out[out.size() - 4], 62u);
  EXPECT_EQ(out[out.size() - 3], 101u);
}

TEST(DualGpuSpirvMs, AddsAnIntegerTypeWhenMissing) {
  std::vector<uint32_t> out;
  const auto in = module_with_fetch(95, 0x40, {}, false);
  ASSERT_TRUE(vrsspv::ms_wrap(in.data(), in.size(), 4, out));
  EXPECT_EQ(std::vector<uint32_t>(out.begin() + 5, out.begin() + 13), (std::vector<uint32_t> {op(21, 4), 100, 32, 0, op(43, 4), 100, 101, 3}));
}

TEST(DualGpuSpirvMs, LeavesOtherModulesAlone) {
  std::vector<uint32_t> out;
  const auto lod = module_with_fetch(95, 0x2, {}, true);
  EXPECT_FALSE(vrsspv::ms_wrap(lod.data(), lod.size(), 4, out));
  const auto ms = module_with_fetch(95, 0x40, {}, true);
  EXPECT_FALSE(vrsspv::ms_wrap(ms.data(), ms.size() - 3, 4, out));  // 截斷
  EXPECT_FALSE(vrsspv::ms_wrap(ms.data(), ms.size(), 0, out));
  EXPECT_FALSE(vrsspv::ms_wrap(ms.data(), ms.size(), 3, out));
  EXPECT_FALSE(vrsspv::ms_wrap(nullptr, 0, 4, out));
}

TEST(DualGpuSpirvMs, RecognisesDiscard) {
  auto w = module_with_fetch(95, 0x40, {}, true);
  EXPECT_FALSE(vrsspv::discards(w.data(), w.size()));
  for (uint32_t code : {252u, 4416u, 5380u}) {
    auto k = w;
    k.insert(k.end() - 2, op(code, 1));
    EXPECT_TRUE(vrsspv::discards(k.data(), k.size())) << code;
  }
}
