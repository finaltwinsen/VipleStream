/**
 * @file tests/unit/test_dualgpu_cmp_out.cpp
 * @brief §DUAL-READBACK 工作 2：鎖外比對的 4 KB 塊清單純邏輯（tools/linux_vr/dualgpu/viple_layer_cmp_out.h）。
 */
#include <gtest/gtest.h>
#include <tools/linux_vr/dualgpu/viple_layer_cmp_out.h>

#include <cstdint>
#include <random>
#include <vector>

using namespace viple_dual_cmp;

namespace {
  void expect_blocks_match_ranges(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b,
                                  const std::vector<std::pair<uint64_t, uint64_t>> &ranges) {
    std::vector<uint64_t> got;
    collect_diff_blocks(a.data(), b.data(), 0, a.size(), ranges, got);
    std::vector<uint64_t> want;
    std::vector<uint8_t> hit(a.size(), 0);
    for (auto &r : ranges)
      for (uint64_t i = r.first; i < r.second && i < a.size(); i++) hit[i] = 1;
    // 塊清單是「和 dirty range 有重疊的整塊」裡有差異的塊；同一塊的非 dirty 位元組若不同也會被包含（多比一塊沒關係）
    for (uint64_t s = 0; s < a.size(); s += kBlock) {
      const uint64_t e = std::min<uint64_t>(a.size(), s + kBlock);
      bool overlaps = false, diff = false;
      for (uint64_t i = s; i < e; i++) {
        overlaps = overlaps || hit[i];
        diff = diff || a[i] != b[i];
      }
      if (overlaps && diff) want.push_back(s / kBlock);
    }
    EXPECT_EQ(got, want);
  }
}  // namespace

TEST(DualGpuCmpOut, FindsOnlyDifferentDirtyBlocks) {
  constexpr size_t kSize = 5 * 4096 + 100;
  std::vector<uint8_t> a(kSize, 0x11), b = a;
  a[4096 * 2 + 17] = 0x22;   // 第 2 塊不同
  a[kSize - 1] = 0x33;       // 最後一塊不同
  b[4096 * 0 + 5] = 0x44;    // 第 0 塊不同，但不在 ranges 裡
  std::vector<std::pair<uint64_t, uint64_t>> ranges {
    {0, 100},              // 塊 0 有 dirty，但差異在 bytes 5..4? 5 在範圍內 → 算
    {4096, 8192},          // 塊 1 相同
    {8192, 12288},         // 塊 2 不同
    {kSize - 64, kSize},   // 最後一塊（部分）不同
  };
  std::vector<uint64_t> got;
  collect_diff_blocks(a.data(), b.data(), 0, kSize, ranges, got);
  ASSERT_EQ(got.size(), 3u);
  EXPECT_EQ(got[0], 0u);
  EXPECT_EQ(got[1], 2u);
  EXPECT_EQ(got[2], (uint64_t) (kSize / 4096));
  expect_blocks_match_ranges(a, b, ranges);
}

TEST(DualGpuCmpOut, EmptyWhenEqualOrNoRanges) {
  std::vector<uint8_t> a(4096 * 4, 7), b = a;
  std::vector<uint64_t> got;
  collect_diff_blocks(a.data(), b.data(), 0, a.size(), {{0, a.size()}}, got);
  EXPECT_TRUE(got.empty());
  b[10] = 8;
  collect_diff_blocks(a.data(), b.data(), 0, a.size(), {}, got);
  EXPECT_TRUE(got.empty());
  collect_diff_blocks(a.data(), b.data(), 0, a.size(), {{100, 100}}, got);
  EXPECT_TRUE(got.empty());
}

TEST(DualGpuCmpOut, RangeConversionCoversExactlyAndMergesAdjacent) {
  std::vector<std::pair<uint64_t, uint64_t>> out;
  blocks_to_ranges({0, 1, 3}, 0, 4096 * 5, out);
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0].first, 0u);
  EXPECT_EQ(out[0].second, 8192u);
  EXPECT_EQ(out[1].first, 12288u);
  EXPECT_EQ(out[1].second, 16384u);

  std::vector<uint64_t> blocks;
  ranges_to_blocks({{0, 10}, {10, 4097}, {4097, 4097}, {8192, 8300}}, blocks);
  ASSERT_EQ(blocks.size(), 3u);
  EXPECT_EQ(blocks[0], 0u);
  EXPECT_EQ(blocks[1], 1u);
  EXPECT_EQ(blocks[2], 2u);
}

TEST(DualGpuCmpOut, RandomCompareMatchesBruteForce) {
  std::mt19937 rng(987654321u);
  for (int iter = 0; iter < 200; iter++) {
    const uint32_t n = 4096 * (1 + rng() % 6) + (rng() % 300);
    std::vector<uint8_t> a(n, 0), b(n, 0);
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    const int nr = 1 + (int) (rng() % 5);
    for (int k = 0; k < nr; k++) {
      const uint32_t lo = rng() % n;
      const uint32_t len = rng() % (n - lo + 1);
      ranges.push_back({lo, lo + len});
    }
    for (int k = 0; k < 40; k++) b[rng() % n] = (uint8_t) (1 + rng() % 250);
    // a 與 b 在 dirty 範圍外可能不同（模擬未標髒的頁）：比對結果仍只跟 ranges 有關
    expect_blocks_match_ranges(a, b, ranges);
  }
}

TEST(DualGpuCmpOut, FirstAndLastDiffMatchByteScan) {
  std::mt19937 rng(7);
  for (int it = 0; it < 20000; it++) {
    std::uint8_t a[160], b[160];
    for (int i = 0; i < 160; i++) a[i] = b[i] = static_cast<std::uint8_t>(rng());
    for (int k = static_cast<int>(rng() % 4); k > 0; k--) b[rng() % 160] ^= static_cast<std::uint8_t>(1 + rng() % 255);
    const std::uint64_t lo = rng() % 80, hi = lo + rng() % (160 - lo + 1);
    std::uint64_t p = lo, q = hi;
    while (p < q && a[p] == b[p]) p++;
    ASSERT_EQ(viple_dual_cmp::first_diff(a, b, lo, hi), p);
    while (q > lo && a[q - 1] == b[q - 1]) q--;
    ASSERT_EQ(viple_dual_cmp::last_diff_end(a, b, lo, hi), q);
  }
}
