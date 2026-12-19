/**
 * @file tests/unit/test_param_set_keep.cpp
 * @brief §SF-PARAMSETS-HRD 的單元測試。位元組是 2026-12-19 用 hevc_nvenc／h264_nvenc 實錄的 VPS／SPS（30↔8 Mbps、80↔20 Mbps）。
 */
#include "../tests_common.h"

#include <src/param_set_keep.h>

namespace {
  std::string hex(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i + 1 < s.size(); i += 2) {
      out += (char) std::stoi(std::string {s.substr(i, 2)}, nullptr, 16);
    }
    return out;
  }

  const std::string sc4 {"\0\0\0\1", 4};
  const std::string sc3 {"\0\0\1", 3};
  const std::string vps_hi = hex("40010c01ffff21600000030090000003000003007b970240");
  const std::string sps_hi = hex("42010121600000030090000003000003007ba003c0801107cb965d29084645d50c0404000003000400000300f1801779440000e4e1c0007a1210");
  const std::string sps_lo = hex("42010121600000030090000003000003007ba003c0801107cb965d29084645d50c0404000003000400000300f1801779440003d09000082344");
  const std::string sps_main = hex("42010101600000030090000003000003007ba003c0801107cb965d29084645d50c0404000003000400000300f1801779440003d09000082344");
  const std::string pps = hex("4401c0f7c0cc90");
  const std::string idr = hex("2601af1234");

  std::string hevc_au(const std::string &v, const std::string &s) {
    return sc4 + v + sc4 + s + sc4 + pps + sc3 + idr;
  }
}  // namespace

TEST(ParamSetKeep, FirstIdrIsKeptAsIs) {
  param_set_keep::keeper_t k;
  EXPECT_TRUE(k.on_idr(hevc_au(vps_hi, sps_hi), true).empty());
  EXPECT_TRUE(k.on_idr(hevc_au(vps_hi, sps_hi), true).empty());
}

TEST(ParamSetKeep, HrdOnlyChangeIsSwappedBack) {
  param_set_keep::keeper_t k;
  k.on_idr(hevc_au(vps_hi, sps_hi), true);
  const auto swaps = k.on_idr(hevc_au(vps_hi, sps_lo), true);
  ASSERT_EQ(swaps.size(), 1u);
  EXPECT_EQ(swaps[0].first, sps_lo);
  EXPECT_EQ(swaps[0].second, sps_hi);
  EXPECT_TRUE(k.on_idr(hevc_au(vps_hi, sps_hi), true).empty());
}

TEST(ParamSetKeep, TierChangeStartsOver) {
  param_set_keep::keeper_t k;
  k.on_idr(hevc_au(vps_hi, sps_hi), true);
  EXPECT_TRUE(k.on_idr(hevc_au(vps_hi, sps_main), true).empty());  // tier 不同：不可換回去
  EXPECT_TRUE(k.on_idr(hevc_au(vps_hi, sps_main), true).empty());
}

TEST(ParamSetKeep, ResetForgets) {
  param_set_keep::keeper_t k;
  k.on_idr(hevc_au(vps_hi, sps_hi), true);
  k.reset();
  EXPECT_TRUE(k.on_idr(hevc_au(vps_hi, sps_lo), true).empty());
}

TEST(ParamSetKeep, H264) {
  const auto hi = hex("67640032ac2b200f0044fcb808800001f40000ea60700000030098968000051617779447c70a92");
  const auto lo = hex("67640032ac2b200f0044fcb808800001f40000ea607000000302625a00014587779447c70a92");
  const auto lower_level = hex("6764002aac2b200f0044fcb808800001f40000ea607000000302625a00014587779447c70a92");
  const auto tail = sc4 + hex("68eb8f2c") + sc4 + hex("65b80400");
  param_set_keep::keeper_t k;
  EXPECT_TRUE(k.on_idr(sc4 + hi + tail, false).empty());
  const auto swaps = k.on_idr(sc4 + lo + tail, false);
  ASSERT_EQ(swaps.size(), 1u);
  EXPECT_EQ(swaps[0].first, lo);
  EXPECT_EQ(swaps[0].second, hi);
  EXPECT_TRUE(k.on_idr(sc4 + lower_level + tail, false).empty());
}

TEST(ParamSetKeep, GarbageIsIgnored) {
  param_set_keep::keeper_t k;
  EXPECT_TRUE(k.on_idr({}, true).empty());
  EXPECT_TRUE(k.on_idr(sc4, true).empty());
  EXPECT_TRUE(k.on_idr(sc3 + idr + sc4 + sps_hi, true).empty());  // 影像資料後面的不看
  EXPECT_TRUE(k.on_idr(sc4 + sps_hi + sc4 + idr, true).empty());  // 沒有 VPS
  EXPECT_TRUE(k.on_idr(hevc_au(vps_hi, sps_lo), true).empty());  // 前面都沒記過
}
