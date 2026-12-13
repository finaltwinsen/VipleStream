/**
 * @file tests/unit/test_video_probe_cache_2d.cpp
 * @brief §PROBE-CACHE-2D：2D 編碼器探測快取的沿用判斷（src/video_probe_cache_2d.h）。
 */
#include "../tests_common.h"

#include <src/video_probe_cache_2d.h>

namespace pc = video::probe_cache_2d;

namespace {
  constexpr const char *k5060 = "00000000000123ab:10de:2d04:12345678:a1:32.0.15.9144";
  constexpr const char *k1660 = "00000000000456cd:10de:2191:87654321:a1:32.0.15.9144";

  pc::key_t stored_key() {
    pc::key_t k;
    k.adapter = k5060;
    k.hdr = false;
    k.encoder = "";
    k.hevc_mode = 0;
    k.av1_mode = 0;
    k.adapter_name = "";
    k.output_name = "{abc}";
    return k;
  }

  pc::key_t config_now() {
    auto k = stored_key();
    k.adapter.clear();  // 設定那一段不看卡
    k.hdr = true;
    return k;
  }
}  // namespace

TEST(ProbeCache2d, NoEntryMisses) {
  EXPECT_EQ(pc::check_config(std::nullopt, config_now()), pc::verdict_e::no_entry);
}

TEST(ProbeCache2d, SameConfigHitsRegardlessOfAdapterAndHdrFieldsInConfigStage) {
  EXPECT_EQ(pc::check_config(stored_key(), config_now()), pc::verdict_e::hit);
}

TEST(ProbeCache2d, AnyEncoderSettingChangeMisses) {
  const auto s = stored_key();
  auto n = config_now();
  n.encoder = "nvenc";
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.hevc_mode = 3;
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.av1_mode = 1;
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.adapter_name = "NVIDIA GeForce GTX 1660 Ti";
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.output_name = "{def}";
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
}

TEST(ProbeCache2d, StoredWithoutAdapterNeverHits) {
  auto s = stored_key();
  s.adapter.clear();
  EXPECT_EQ(pc::check_config(s, config_now()), pc::verdict_e::adapter_unknown);
}

TEST(ProbeCache2d, SameAdapterSameHdrHits) {
  EXPECT_EQ(pc::check_display(stored_key(), k5060, false), pc::verdict_e::hit);
}

TEST(ProbeCache2d, OutputMovedToAnotherCardMisses) {
  // 1660 Ti 沒有 AV1：沿用 5060 Ti 的結果會讓 client 拿到錯的能力
  EXPECT_EQ(pc::check_display(stored_key(), k1660, false), pc::verdict_e::adapter_changed);
}

TEST(ProbeCache2d, DriverUpdateMisses) {
  EXPECT_EQ(pc::check_display(stored_key(), "00000000000123ab:10de:2d04:12345678:a1:32.0.15.9200", false), pc::verdict_e::adapter_changed);
}

TEST(ProbeCache2d, UnknownAdapterMisses) {
  EXPECT_EQ(pc::check_display(stored_key(), "", false), pc::verdict_e::adapter_unknown);
}

TEST(ProbeCache2d, HdrToggleMisses) {
  EXPECT_EQ(pc::check_display(stored_key(), k5060, true), pc::verdict_e::hdr_changed);
  auto s = stored_key();
  s.hdr = true;
  EXPECT_EQ(pc::check_display(s, k5060, false), pc::verdict_e::hdr_changed);
  EXPECT_EQ(pc::check_display(s, k5060, true), pc::verdict_e::hit);
}

TEST(ProbeCache2d, MayStore) {
  EXPECT_TRUE(pc::may_store(k5060, false, false, 10));  // /launch 的探測：不看開機時間
  EXPECT_FALSE(pc::may_store("", false, false, 10000));
  EXPECT_FALSE(pc::may_store(k5060, true, false, 10000));  // 軟體編碼
  EXPECT_FALSE(pc::may_store(k5060, false, true, 60));  // 剛開機的啟動探測
  EXPECT_FALSE(pc::may_store(k5060, false, true, -1));
  EXPECT_FALSE(pc::may_store(k5060, false, true, pc::k_min_uptime_for_startup_seed_s - 1));
  EXPECT_TRUE(pc::may_store(k5060, false, true, pc::k_min_uptime_for_startup_seed_s));
}

TEST(ProbeCache2d, RevalidatePicksHighestClaim) {
  using p = pc::revalidate_pick_t;
  EXPECT_EQ(pc::revalidate_pick(true, true, true, true), (p {2, 1}));
  EXPECT_EQ(pc::revalidate_pick(true, true, true, false), (p {2, 0}));
  EXPECT_EQ(pc::revalidate_pick(true, true, false, false), (p {1, 1}));
  EXPECT_EQ(pc::revalidate_pick(true, false, false, false), (p {1, 0}));
  EXPECT_EQ(pc::revalidate_pick(false, false, false, false), (p {0, 0}));
}

// §REVIEW-1214 PROBE-DOWNGRADE：比同一把鍵看過的最佳結果少就不存
TEST(ProbeCache2d, DowngradeDetection) {
  const pc::caps_t full {0, pc::cap_h264 | pc::cap_hevc | pc::cap_hevc_10bit | pc::cap_av1 | pc::cap_av1_10bit | pc::cap_rfi};
  const pc::caps_t no_av1 {0, pc::cap_h264 | pc::cap_hevc | pc::cap_hevc_10bit | pc::cap_rfi};
  const pc::caps_t full_plus444 {0, full.bits | pc::cap_yuv444_hevc};
  EXPECT_FALSE(pc::is_downgrade(full, full));
  EXPECT_TRUE(pc::is_downgrade(full, no_av1));  // 這次少探到 AV1
  EXPECT_FALSE(pc::is_downgrade(no_av1, full));  // 多了：升級
  EXPECT_FALSE(pc::is_downgrade(full, full_plus444));
  // 多一項少一項也算少
  EXPECT_TRUE(pc::is_downgrade(full_plus444, pc::caps_t {0, no_av1.bits | pc::cap_yuv444_hevc | pc::cap_yuv444_av1}));
  // 換成探測順序較後的編碼器（例如 NVENC 沒起來、退到軟體）＝降級；較前的＝升級
  EXPECT_TRUE(pc::is_downgrade(full, pc::caps_t {3, full.bits}));
  EXPECT_FALSE(pc::is_downgrade(pc::caps_t {3, pc::cap_h264}, pc::caps_t {0, pc::cap_h264}));
  // 沒有比較對象／這次沒選到
  EXPECT_FALSE(pc::is_downgrade(pc::caps_t {}, no_av1));
  EXPECT_TRUE(pc::is_downgrade(full, pc::caps_t {}));
}

TEST(ProbeCache2d, DecideStoreComparesOnlyTheSameKey) {
  const pc::caps_t full {0, pc::cap_h264 | pc::cap_hevc | pc::cap_av1};
  const pc::caps_t no_av1 {0, pc::cap_h264 | pc::cap_hevc};
  const auto k = stored_key();
  // 還沒有最佳結果：存
  EXPECT_EQ(pc::decide_store(std::nullopt, k, no_av1), pc::store_e::store);
  const std::optional<pc::best_t> best = pc::best_t {k, full};
  EXPECT_EQ(pc::decide_store(best, k, full), pc::store_e::store);
  EXPECT_EQ(pc::decide_store(best, k, no_av1), pc::store_e::skip_downgrade);
  // 換卡、換驅動、改設定、HDR 不同：不同的鍵，不比較
  auto other = k;
  other.adapter = k1660;
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
  other = k;
  other.adapter = "00000000000123ab:10de:2d04:12345678:a1:32.0.15.9200";
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
  other = k;
  other.av1_mode = 1;
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
  other = k;
  other.hdr = !k.hdr;
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
}
