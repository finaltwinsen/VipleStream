/**
 * @file tests/unit/test_dualgpu_rb_gpu.cpp
 * @brief §DUAL-READBACK：GPU 抄回暫存環、範圍合併、順序規則與影子融合的純邏輯測試。
 */
#include <gtest/gtest.h>
#include <tools/linux_vr/dualgpu/viple_layer_rb_gpu.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <numeric>
#include <random>
#include <vector>

using namespace viple_dual_rb;

TEST(DualGpuRbGpu, MergeRangesSortsAndOnlyMergesSameSource) {
  std::vector<CopyRange> v {
    {1, 100, 50, 7, 0},
    {0, 20, 10, 7, 0},
    {0, 10, 10, 7, 0},   // 和 [10,20) 相接、同來源 → 合併
    {0, 20, 10, 8, 0},   // 不同來源 → 不合併
    {0, 30, 10, 7, 0},   // 和 [10,30) 相接、同來源 → 合併
    {1, 0, 100, 9, 0},   // 同 mem 但不同來源
    {1, 0, 10, 9, 0},    // 和上面同來源相接 → 合併成 [0,110)
    {2, 0, 0, 1, 0},     // 空範圍丟掉
  };
  merge_ranges(v);
  ASSERT_EQ(v.size(), 5u);
  EXPECT_EQ(v[0].mem, 0u);
  EXPECT_EQ(v[0].off, 10u);
  EXPECT_EQ(v[0].size, 20u);  // (0,10,10) 與 (0,20,10) 同來源相接 → [10,30)
  EXPECT_EQ(v[0].src, 7u);
  bool saw_src8 = false, saw_src9_100 = false;
  for (const auto &r : v) {
    if (r.mem == 0 && r.src == 8) {
      saw_src8 = true;
      EXPECT_EQ(r.off, 20u);
      EXPECT_EQ(r.size, 10u);
    }
    if (r.mem == 1 && r.src == 9 && r.off == 0) {
      saw_src9_100 = true;
      EXPECT_EQ(r.size, 100u);  // [0,10) 被包含在 [0,100) 裡，合併後不是 110
    }
  }
  EXPECT_TRUE(saw_src8);
  EXPECT_TRUE(saw_src9_100);
  // 排序：mem、off 遞增
  for (size_t i = 1; i < v.size(); i++)
    EXPECT_TRUE(v[i - 1].mem < v[i].mem || (v[i - 1].mem == v[i].mem && v[i - 1].off <= v[i].off));
}

TEST(DualGpuRbGpu, AlignRangeStaysInsideLimit) {
  uint64_t lo = 0, hi = 0;
  ASSERT_TRUE(align_range(5, 3, 100, lo, hi));
  EXPECT_EQ(lo, 4u);
  EXPECT_EQ(hi, 8u);
  ASSERT_TRUE(align_range(0, 4, 4, lo, hi));
  EXPECT_EQ(lo, 0u);
  EXPECT_EQ(hi, 4u);
  EXPECT_FALSE(align_range(1, 4, 4, lo, hi));  // 對齊後會超過 limit
  EXPECT_FALSE(align_range(0, 5, 4, lo, hi));
  EXPECT_FALSE(align_range(10, 0, 100, lo, hi));
  EXPECT_FALSE(align_range(101, 1, 100, lo, hi));
}

TEST(DualGpuRbGpu, PlanCopiesSplitsAcrossSlotsAndFailsCleanly) {
  const std::vector<CopyRange> in {
    {1, 0, 10, 5, 0},
    {0, 0, 8, 5, 0},
    {0, 8, 8, 5, 0},  // 與上面相接同來源 → [0,16)
  };
  CopyPlan p = plan_copies(in, 16, 4);
  ASSERT_TRUE(p.ok) << fallback_name(p.why);
  EXPECT_EQ(p.slots_used, 2u);
  uint64_t mem0 = 0, mem1 = 0, mem0_off = 0;
  for (const auto &x : p.pieces) {
    if (x.mem == 0) {
      mem0 += x.size;
      mem0_off = std::max(mem0_off, x.off + x.size);
    } else {
      mem1 += x.size;
    }
    EXPECT_LE(x.slot_off + x.size, 16u);
    EXPECT_LT(x.local_slot, p.slots_used);
  }
  EXPECT_EQ(mem0, 16u);
  EXPECT_EQ(mem0_off, 16u);
  EXPECT_EQ(mem1, 10u);
  // 空間不夠：整份失敗、不會偷偷做一部分
  CopyPlan fail = plan_copies(in, 16, 1);
  EXPECT_FALSE(fail.ok);
  EXPECT_EQ(fail.why, Fallback::RingFull);
  EXPECT_TRUE(fail.pieces.empty());
  // 沒有範圍：成功、用 0 個槽
  CopyPlan empty = plan_copies({});
  EXPECT_TRUE(empty.ok);
  EXPECT_EQ(empty.slots_used, 0u);
}

TEST(DualGpuRbGpu, RingReserveReleaseOutOfOrder) {
  Ring ring(4);
  std::vector<uint32_t> a, b, c, d;
  ASSERT_TRUE(ring.reserve(10, 2, a));
  ASSERT_EQ(a.size(), 2u);
  ASSERT_TRUE(ring.reserve(11, 2, b));
  EXPECT_EQ(ring.free_count(), 0u);
  EXPECT_FALSE(ring.reserve(12, 1, c));  // 不夠就完全不動
  EXPECT_EQ(ring.free_count(), 0u);
  EXPECT_EQ(c.size(), 0u);
  EXPECT_EQ(ring.release(10), 2u);
  EXPECT_EQ(ring.free_count(), 2u);
  EXPECT_TRUE(ring.reserve(12, 2, c));
  EXPECT_EQ(ring.release(10), 0u);  // 已釋放過
  EXPECT_EQ(ring.release(11), 2u);  // 後面的先做完、先還
  EXPECT_EQ(ring.release(12), 2u);
  EXPECT_EQ(ring.free_count(), 4u);
  EXPECT_FALSE(ring.reserve(0, 1, d));  // token 0 不可用
  EXPECT_TRUE(ring.reserve(13, 4, d));
  EXPECT_EQ(d.size(), 4u);
  ring.reset();
  EXPECT_EQ(ring.free_count(), 4u);
}

TEST(DualGpuRbGpu, CutPiecesKeepsBothSidesAndSlotOffsets) {
  auto mk = [](uint64_t mem, uint64_t off, uint64_t size, uint64_t slot_off) {
    CopyPiece p;
    p.mem = mem, p.off = off, p.size = size, p.slot_off = slot_off;
    return p;
  };
  std::vector<CopyPiece> v {mk(1, 0, 100, 0), mk(1, 100, 50, 500), mk(2, 0, 100, 900)};
  EXPECT_FALSE(cut_pieces(v, 3, 0, 1000));
  EXPECT_FALSE(cut_pieces(v, 1, 150, 200));
  EXPECT_TRUE(cut_pieces(v, 1, 40, 60));
  ASSERT_EQ(v.size(), 4u);
  EXPECT_EQ(v[0].size, 40u);
  EXPECT_EQ(v[1].off, 60u);
  EXPECT_EQ(v[1].size, 40u);
  EXPECT_EQ(v[1].slot_off, 60u);
  EXPECT_TRUE(cut_pieces(v, 1, 90, 120));  // 前一塊去尾、後一塊去頭
  EXPECT_EQ(v[1].size, 30u);
  EXPECT_EQ(v[2].off, 120u);
  EXPECT_EQ(v[2].slot_off, 520u);
  EXPECT_TRUE(cut_pieces(v, 1, 0, 1000));
  ASSERT_EQ(v.size(), 1u);
  EXPECT_EQ(v[0].mem, 2u);
}

TEST(DualGpuRbGpu, FuseBlockKeepsCpuBytes) {
  std::vector<uint8_t> sh(8192, 1), ls(8192, 1), src(8192, 1);
  uint64_t kept = 0;
  // 內容相同時不寫（指標內容一樣）
  fuse_block(sh.data(), ls.data(), src.data(), 8192, &kept);
  EXPECT_EQ(kept, 0u);
  EXPECT_EQ(sh, std::vector<uint8_t>(8192, 1));

  // GPU 寫新值：沒有人改過影子 → 兩邊一起更新
  std::fill(src.begin(), src.end(), 2);
  fuse_block(sh.data(), ls.data(), src.data(), 4096, &kept);
  EXPECT_EQ(sh[0], 2);
  EXPECT_EQ(ls[4095], 2);
  EXPECT_EQ(sh[4096], 1);

  // 應用程式在影子改了一個位元組：讀回保留它，其他位元組更新
  sh[10] = 99;
  std::fill(src.begin(), src.end(), 3);
  fuse_block(sh.data(), ls.data(), src.data(), 4096, &kept);
  EXPECT_EQ(sh[10], 99);
  EXPECT_EQ(ls[10], 2);
  EXPECT_EQ(sh[11], 3);
  EXPECT_EQ(ls[11], 3);
  EXPECT_EQ(kept, 1u);
}

// 送出、兩張卡各自的讀回（亂序）、CPU 上傳三種事件隨機交錯。暫存是送出當時的快照；最後影子、last 要等於「最後一個寫的人」。
// 驗證兩件事：較新的送出先讀回、以及 CPU 之後又改寫過，都不會被較早那筆的快照蓋回去。
TEST(DualGpuRbGpu, RandomSubmitReadbackAndUploadMatchesReference) {
  constexpr uint32_t kSize = 1024;
  uint64_t cuts = 0;
  for (uint32_t seed = 1; seed <= 400; seed++) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> mem[2], ref(kSize, 0), sh(kSize, 0), ls(kSize, 0), owner(kSize, 0);  // owner 0=CPU 1=A 2=B
    mem[0].assign(kSize, 0);
    mem[1].assign(kSize, 0);
    struct Sub {
      std::vector<std::pair<uint32_t, uint32_t>> ranges;
      std::vector<CopyPiece> stage[2];
      std::vector<uint8_t> slot[2];
      bool done[2] {};
    };
    std::vector<Sub> subs;
    auto readback = [&](size_t i, int g) {
      Sub &s = subs[i];
      s.done[g] = true;
      for (auto &r : s.ranges)
        for (uint32_t x = r.first; x < r.second; x++) {
          if ((owner[x] == 2) != (g == 1)) continue;
          uint8_t val = mem[g][x];  // 沒有暫存涵蓋：讀現值
          for (auto &p : s.stage[g])
            if (x >= p.off && x < p.off + p.size) val = s.slot[g][p.slot_off + (x - p.off)];
          fuse_block(&sh[x], &ls[x], &val, 1);
          for (size_t k = 0; k < i; k++) cuts += cut_pieces(subs[k].stage[g], 0, x, x + 1);
        }
      s.stage[g].clear();
    };
    for (int step = 0; step < 60; step++) {
      const uint32_t a = rng() % kSize, b = std::min<uint32_t>(kSize, a + 1 + rng() % 200);
      switch (rng() % 3) {
        case 0: {
          Sub s;
          const uint8_t who = (uint8_t) (1 + rng() % 2);
          for (uint32_t x = a; x < b; x++) owner[x] = who, mem[who - 1][x] = ref[x] = (uint8_t) rng();
          s.ranges.push_back({a, b});
          for (int g = 0; g < 2; g++) {
            CopyPiece p;
            p.off = a, p.size = b - a;
            s.stage[g].push_back(p);
            s.slot[g].assign(mem[g].begin() + a, mem[g].begin() + b);
          }
          subs.push_back(std::move(s));
          break;
        }
        case 1:
          if (!subs.empty()) {
            const size_t i = rng() % subs.size();
            const int g = (int) (rng() % 2);
            if (!subs[i].done[g]) readback(i, g);
          }
          break;
        default:
          for (uint32_t x = a; x < b; x++) {
            const uint8_t val = (uint8_t) rng();
            sh[x] = val;
            if (sh[x] == ls[x]) continue;  // 跟 last 一樣：不上傳（GPU 的內容留著）
            ls[x] = mem[0][x] = mem[1][x] = ref[x] = val;
            owner[x] = 0;
            for (auto &s : subs)
              for (auto &v : s.stage) cuts += cut_pieces(v, 0, x, x + 1);
          }
      }
    }
    std::vector<std::pair<size_t, int>> rest;
    for (size_t i = 0; i < subs.size(); i++)
      for (int g = 0; g < 2; g++)
        if (!subs[i].done[g]) rest.push_back({i, g});
    std::shuffle(rest.begin(), rest.end(), rng);
    for (auto &e : rest) readback(e.first, e.second);
    ASSERT_EQ(sh, ref) << "seed=" << seed;
    ASSERT_EQ(ls, ref) << "seed=" << seed;
  }
  EXPECT_GT(cuts, 1000u);  // 真的有走到過期的情況
}
