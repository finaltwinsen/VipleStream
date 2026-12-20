/**
 * @file tests/unit/test_vr_adapter_rank.cpp
 * @brief §VR-ADAPTER-RANK：Windows 多顯示卡自動挑卡規則與硬體身分比對（src/vr/vr_adapter_rank.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_adapter_rank.h>

namespace ar = vr::adapter_rank;

namespace {
  constexpr uint64_t GiB(uint64_t n) {
    return n * (1ull << 30);
  }

  constexpr uint64_t MiB(uint64_t n) {
    return n * (1ull << 20);
  }

  ar::candidate_t make_card(uint32_t vendor, uint64_t vram, std::optional<uint32_t> kmt = std::nullopt, bool has_output = false, bool last_used = false) {
    return ar::candidate_t {vendor, vram, kmt, has_output, last_used};
  }

  std::string make_probe_entry(int64_t stored_unix, const std::string &adapter, size_t ncaps = 0) {
    // 對應 vr_probe_store.h 的 26 欄 "E" 行（f[1]=stored_unix、f[8]=adapter）
    std::string line = "E\t" + std::to_string(stored_unix) + "\t1800\t4320\t2160\t144\t2\t8\t" + adapter +
                       "\tgpus\t2.1.60\t\t0\t0\t\tcfg\tnvenc\t3\t3\t0\t0\t0\t0\t0\t1\t" + std::to_string(ncaps) + "\n";
    for (size_t i = 0; i < ncaps; ++i) {
      // 刻意放不同長度的旗標字串，確認擷取身分時不依賴 caps 旗標數
      line += "C\tnvenc\t101\t101\t101\n";
    }
    return line;
  }
}  // namespace

TEST(VrAdapterRankTest, EmptyReturnsNullopt) {
  EXPECT_FALSE(ar::pick({}).has_value());
}

TEST(VrAdapterRankTest, SingleCandidatePicked) {
  const auto r = ar::pick({make_card(ar::k_vendor_intel, MiB(128), ar::k_kmt_hybrid_integrated, true)});
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 0u);
  EXPECT_EQ(r->reason, "only candidate");
}

TEST(VrAdapterRankTest, Rule1VendorOrderDiscrete) {
  // 弱卡列舉在前、接顯示器且是 last_used，仍應由較高層級勝出
  const auto nv_vs_amd = ar::pick({
    make_card(ar::k_vendor_amd, GiB(16), ar::k_kmt_hybrid_discrete, true, true),
    make_card(ar::k_vendor_nvidia, GiB(8), ar::k_kmt_hybrid_discrete, false, false),
  });
  ASSERT_TRUE(nv_vs_amd.has_value());
  EXPECT_EQ(nv_vs_amd->index, 1u);
  EXPECT_EQ(nv_vs_amd->reason, "NVIDIA discrete");

  const auto amd_vs_intel = ar::pick({
    make_card(ar::k_vendor_intel, GiB(16), ar::k_kmt_hybrid_discrete, true, true),
    make_card(ar::k_vendor_amd, GiB(8), ar::k_kmt_hybrid_discrete, false, false),
  });
  ASSERT_TRUE(amd_vs_intel.has_value());
  EXPECT_EQ(amd_vs_intel->index, 1u);
  EXPECT_EQ(amd_vs_intel->reason, "AMD discrete");

  const auto intel_vs_igpu = ar::pick({
    make_card(ar::k_vendor_nvidia, MiB(512), ar::k_kmt_hybrid_integrated, true, true),
    make_card(ar::k_vendor_intel, GiB(8), ar::k_kmt_hybrid_discrete, false, false),
  });
  ASSERT_TRUE(intel_vs_igpu.has_value());
  EXPECT_EQ(intel_vs_igpu->index, 1u);
  EXPECT_EQ(intel_vs_igpu->reason, "Intel discrete");
}

TEST(VrAdapterRankTest, Rule1LaptopIgpuOutputDgpuNoOutput) {
  // 筆電內顯接內建螢幕、獨顯沒有輸出 → 仍挑獨顯
  const auto r = ar::pick({
    make_card(ar::k_vendor_intel, MiB(128), ar::k_kmt_hybrid_integrated, true, false),
    make_card(ar::k_vendor_nvidia, GiB(6), ar::k_kmt_hybrid_discrete, false, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 1u);
  EXPECT_EQ(r->reason, "NVIDIA discrete");
}

TEST(VrAdapterRankTest, Rule1NoKmtFlagsUsesVramThreshold) {
  const auto r = ar::pick({
    make_card(ar::k_vendor_intel, GiB(1) - 1, std::nullopt, true, true),
    make_card(ar::k_vendor_intel, GiB(1), std::nullopt, false, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 1u);
  EXPECT_EQ(r->reason, "Intel discrete");

  // 兩張都沒有 Hybrid 旗標且都 < 1 GiB → 都是內顯，進規則 2 選接顯示器的
  const auto both_igpu = ar::pick({
    make_card(ar::k_vendor_nvidia, MiB(512), ar::k_kmt_render_supported, false, false),
    make_card(ar::k_vendor_intel, MiB(256), ar::k_kmt_render_supported, true, false),
  });
  ASSERT_TRUE(both_igpu.has_value());
  EXPECT_EQ(both_igpu->index, 1u);
  EXPECT_EQ(both_igpu->reason, "only display output");
}

TEST(VrAdapterRankTest, Rule1AmdApuLargeUmaLosesToLargerDiscrete) {
  // 無 Hybrid 旗標：AMD APU UMA 切到 2 GiB／4 GiB 接螢幕，另一張獨顯較大且無輸出
  const auto amd_2g_vs_8g = ar::pick({
    make_card(ar::k_vendor_amd, GiB(2), ar::k_kmt_render_supported, true, true),
    make_card(ar::k_vendor_amd, GiB(8), ar::k_kmt_render_supported, false, false),
  });
  ASSERT_TRUE(amd_2g_vs_8g.has_value());
  EXPECT_EQ(amd_2g_vs_8g->index, 1u);
  EXPECT_EQ(amd_2g_vs_8g->reason, "AMD discrete");

  const auto amd_4g_vs_16g = ar::pick({
    make_card(ar::k_vendor_amd, GiB(4), std::nullopt, true, false),
    make_card(ar::k_vendor_amd, GiB(16), std::nullopt, false, false),
  });
  ASSERT_TRUE(amd_4g_vs_16g.has_value());
  EXPECT_EQ(amd_4g_vs_16g->index, 1u);
  EXPECT_EQ(amd_4g_vs_16g->reason, "AMD discrete");

  // AMD 4 GiB（無 Hybrid 旗標）＋ Intel 16 GiB 獨顯 → AMD 被降為內顯，Intel 勝出
  const auto amd_4g_vs_intel_16g = ar::pick({
    make_card(ar::k_vendor_amd, GiB(4), std::nullopt, true, false),
    make_card(ar::k_vendor_intel, GiB(16), std::nullopt, false, false),
  });
  ASSERT_TRUE(amd_4g_vs_intel_16g.has_value());
  EXPECT_EQ(amd_4g_vs_intel_16g->index, 1u);
  EXPECT_EQ(amd_4g_vs_intel_16g->reason, "Intel discrete");
}

TEST(VrAdapterRankTest, Rule1DualNvidiaDifferentVramStaysSameTier) {
  // 測試主機雙 NVIDIA（16 GiB 無輸出 + 6 GiB 有輸出）：不可把 6 GiB 降級成內顯，應進規則 2 選有輸出的
  const auto r = ar::pick({
    make_card(ar::k_vendor_nvidia, GiB(16), ar::k_kmt_render_supported, false, false),
    make_card(ar::k_vendor_nvidia, GiB(6), ar::k_kmt_render_supported, true, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 1u);
  EXPECT_EQ(r->reason, "only display output");
}

TEST(VrAdapterRankTest, Rule1KmtExplicitHybridOverridesVram) {
  // HybridDiscrete 即使 VRAM < 1 GiB 仍視為獨顯；HybridIntegrated 即使 VRAM >= 1 GiB 仍視為內顯
  const auto r = ar::pick({
    make_card(ar::k_vendor_amd, GiB(8), ar::k_kmt_hybrid_integrated, true, true),
    make_card(ar::k_vendor_intel, MiB(512), ar::k_kmt_hybrid_discrete, false, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 1u);
  EXPECT_EQ(r->reason, "Intel discrete");
}

TEST(VrAdapterRankTest, Rule1UnknownVendorRankedBelowIntegrated) {
  const auto r = ar::pick({
    make_card(0x9999u, GiB(32), ar::k_kmt_hybrid_discrete, true, true),
    make_card(ar::k_vendor_intel, MiB(128), ar::k_kmt_hybrid_integrated, false, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 1u);
  EXPECT_EQ(r->reason, "integrated GPU");
}

TEST(VrAdapterRankTest, Rule2SameTierOnlyOneOutputWins) {
  const auto r = ar::pick({
    make_card(ar::k_vendor_nvidia, GiB(16), ar::k_kmt_hybrid_discrete, false, true),
    make_card(ar::k_vendor_nvidia, GiB(8), ar::k_kmt_hybrid_discrete, true, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 1u);
  EXPECT_EQ(r->reason, "only display output");
}

TEST(VrAdapterRankTest, Rule3BothOrNeitherOutputUsesLastUsed) {
  const auto both_out = ar::pick({
    make_card(ar::k_vendor_nvidia, GiB(16), ar::k_kmt_hybrid_discrete, true, false),
    make_card(ar::k_vendor_nvidia, GiB(8), ar::k_kmt_hybrid_discrete, true, true),
  });
  ASSERT_TRUE(both_out.has_value());
  EXPECT_EQ(both_out->index, 1u);
  EXPECT_EQ(both_out->reason, "last used");

  const auto no_out = ar::pick({
    make_card(ar::k_vendor_nvidia, GiB(16), ar::k_kmt_hybrid_discrete, false, false),
    make_card(ar::k_vendor_nvidia, GiB(8), ar::k_kmt_hybrid_discrete, false, true),
  });
  ASSERT_TRUE(no_out.has_value());
  EXPECT_EQ(no_out->index, 1u);
  EXPECT_EQ(no_out->reason, "last used");
}

TEST(VrAdapterRankTest, Rule4TieFallsBackToLargerVram) {
  const auto r = ar::pick({
    make_card(ar::k_vendor_nvidia, GiB(8), ar::k_kmt_hybrid_discrete, true, false),
    make_card(ar::k_vendor_nvidia, GiB(16), ar::k_kmt_hybrid_discrete, true, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 1u);
  EXPECT_EQ(r->reason, "larger VRAM");
}

TEST(VrAdapterRankTest, Rule5AllEqualFallsBackToFirstEnumerated) {
  const auto r = ar::pick({
    make_card(ar::k_vendor_nvidia, GiB(8), ar::k_kmt_hybrid_discrete, false, false),
    make_card(ar::k_vendor_nvidia, GiB(8), ar::k_kmt_hybrid_discrete, false, false),
  });
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->index, 0u);
  EXPECT_EQ(r->reason, "first enumerated");
}

TEST(VrAdapterRankTest, MatchLastUsedByHwIdAcrossReboot) {
  const ar::hw_id_t card_a {0x10DEu, 0x2D04u, 0x12345678u, 0xA1u};
  const ar::hw_id_t card_b {0x10DEu, 0x2191u, 0x87654321u, 0xA1u};
  const std::vector<ar::identity_t> ids {{card_a, 0x1001}, {card_b, 0x2002}};

  // 重開機後 LUID 改變，但硬體身分唯一符合 → 仍匹配
  const auto m_reboot = ar::match_last_used(ids, ar::remembered_t {card_b, 0x9999});
  ASSERT_EQ(m_reboot.size(), 2u);
  EXPECT_FALSE(m_reboot[0]);
  EXPECT_TRUE(m_reboot[1]);

  // 硬體身分不同，就算 LUID 相同也不匹配
  const ar::hw_id_t card_c {0x1002u, 0x744Cu, 0x11112222u, 0xC8u};
  const auto m_wrong = ar::match_last_used(ids, ar::remembered_t {card_c, 0x1001});
  ASSERT_EQ(m_wrong.size(), 2u);
  EXPECT_FALSE(m_wrong[0]);
  EXPECT_FALSE(m_wrong[1]);
}

TEST(VrAdapterRankTest, MatchLastUsedIdenticalModelsDisambiguatedByLuid) {
  const ar::hw_id_t same_hw {0x10DEu, 0x2D04u, 0x12345678u, 0xA1u};
  const std::vector<ar::identity_t> ids {{same_hw, 0x1001}, {same_hw, 0x2002}};

  const auto with_luid = ar::match_last_used(ids, ar::remembered_t {same_hw, 0x2002});
  ASSERT_EQ(with_luid.size(), 2u);
  EXPECT_FALSE(with_luid[0]);
  EXPECT_TRUE(with_luid[1]);

  // 沒有 LUID 時不亂標記其中一張
  const auto without_luid = ar::match_last_used(ids, ar::remembered_t {same_hw, std::nullopt});
  ASSERT_EQ(without_luid.size(), 2u);
  EXPECT_FALSE(without_luid[0]);
  EXPECT_FALSE(without_luid[1]);
}

TEST(VrAdapterRankTest, ParseHwIdPrefixAndExtractFromProbeStore) {
  const auto ok_lower = ar::parse_hw_id_prefix("10de:2d04:12345678:a1:32.0.15.9144:NVIDIA GeForce RTX 5060 Ti");
  ASSERT_TRUE(ok_lower.has_value());
  EXPECT_EQ(*ok_lower, (ar::hw_id_t {0x10DEu, 0x2D04u, 0x12345678u, 0xA1u}));

  const auto ok_upper = ar::parse_hw_id_prefix("10DE:2191:87654321:A1");
  ASSERT_TRUE(ok_upper.has_value());
  EXPECT_EQ(*ok_upper, (ar::hw_id_t {0x10DEu, 0x2191u, 0x87654321u, 0xA1u}));

  EXPECT_FALSE(ar::parse_hw_id_prefix("").has_value());
  EXPECT_FALSE(ar::parse_hw_id_prefix("10de:2d04:12345678").has_value());
  EXPECT_FALSE(ar::parse_hw_id_prefix("10de:xyz:12345678:a1:1.0:name").has_value());
  EXPECT_FALSE(ar::parse_hw_id_prefix("0000:0000:00000000:0:1.0:zero").has_value());

  // 檔頭不符 → nullopt
  EXPECT_FALSE(ar::extract_last_adapter_from_probe_store("VIPLE-VR-PROBE-STORE\t2\n").has_value());
  EXPECT_FALSE(ar::extract_last_adapter_from_probe_store("garbage").has_value());

  // 多筆時取 stored_unix 最新者，並忽略 caps 旗標數差異（含 CRLF）
  std::string store = "VIPLE-VR-PROBE-STORE\t1\r\n";
  store += make_probe_entry(1000, "10de:2191:87654321:a1:32.0.15.9144:Card Old", 1);
  store += make_probe_entry(2000, "10de:2d04:12345678:a1:32.0.15.9144:Card New", 1);
  store += make_probe_entry(1500, "1002:744c:11112222:c8:31.0.24002.92:Card Mid", 0);
  const auto extracted = ar::extract_last_adapter_from_probe_store(store);
  ASSERT_TRUE(extracted.has_value());
  EXPECT_EQ(*extracted, (ar::hw_id_t {0x10DEu, 0x2D04u, 0x12345678u, 0xA1u}));
}
