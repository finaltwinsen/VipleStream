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

TEST(DualGpuRbGpu, VersionMapNeverLetsOlderOverwriteNewer) {
  VersionMap v;
  std::vector<std::pair<uint64_t, uint64_t>> parts;
  v.allowed_parts(0, 100, 1, parts);
  ASSERT_EQ(parts.size(), 1u);
  EXPECT_EQ(parts[0].first, 0u);
  EXPECT_EQ(parts[0].second, 100u);

  v.set(0, 100, 2);
  v.allowed_parts(0, 100, 1, parts);  // 舊的一筆：全部被 2 蓋過
  EXPECT_TRUE(parts.empty());
  v.allowed_parts(0, 100, 2, parts);
  ASSERT_EQ(parts.size(), 1u);
  v.allowed_parts(0, 100, 3, parts);
  ASSERT_EQ(parts.size(), 1u);

  // 只更新中間：兩邊還是舊版本，可以被 seq 3 的送出更新
  v.set(40, 60, 10);
  v.allowed_parts(0, 100, 3, parts);
  ASSERT_EQ(parts.size(), 2u);
  EXPECT_EQ(parts[0], (std::pair<uint64_t, uint64_t> {0, 40}));
  EXPECT_EQ(parts[1], (std::pair<uint64_t, uint64_t> {60, 100}));
  EXPECT_EQ(v.max_seq(0, 100), 10u);
  EXPECT_EQ(v.max_seq(40, 60), 10u);
  EXPECT_EQ(v.max_seq(0, 40), 2u);

  // set 不會把比較新的版本降回去
  v.set(50, 70, 1);
  EXPECT_EQ(v.max_seq(50, 60), 10u);
  EXPECT_EQ(v.max_seq(60, 70), 2u);

  v.erase_range(30, 80);
  EXPECT_EQ(v.max_seq(30, 80), 0u);
  EXPECT_EQ(v.max_seq(10, 20), 2u);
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

// 模擬兩張卡、多筆送出、每個送出在兩張卡上的讀回事件亂序發生、同一段連續改寫。
// 每筆送出在送出當下就更新屬主；GPU 依提交順序執行，每一筆各自的暫存快照被保留；
// 讀回事件照隨機順序跑，靠 Ring（回收）與 VersionMap（同卡新蓋舊）保證影子最後等於參考模型。
TEST(DualGpuRbGpu, RandomTwoGpuOutOfOrderMatchesReference) {
  struct Write {
    int mem;
    uint32_t off, size;
    uint8_t owner;  // 1=A, 2=B, 3=BOTH
  };
  struct Sub {
    uint64_t seq;
    std::vector<Write> writes;
    struct Staged {
      uint32_t mem, off, size, local_slot;
      std::vector<std::pair<uint8_t, std::vector<uint8_t>>> snap;  // per gpu
    };
    std::vector<Staged> staged;
  };
  constexpr uint32_t kMemCount = 2;
  constexpr uint32_t kMemSize = 8192;

  for (uint32_t seed = 1; seed <= 60; seed++) {
    std::mt19937 rng(seed * 2654435761u + 12345u);
    std::vector<Sub> subs;
    const uint32_t nsubs = 7;
    std::vector<uint8_t> mem[2][2];  // [mem][gpu]
    std::vector<uint8_t> owner[kMemCount];
    std::vector<uint8_t> ref[kMemCount];
    std::vector<uint8_t> shadow[kMemCount], last[kMemCount];
    for (uint32_t m = 0; m < kMemCount; m++) {
      owner[m].assign(kMemSize, 0);
      ref[m].assign(kMemSize, 0);
      shadow[m].assign(kMemSize, 0);
      last[m].assign(kMemSize, 0);
      mem[m][0].assign(kMemSize, 0);
      mem[m][1].assign(kMemSize, 0);
    }
    VersionMap ver[2][kMemCount];
    Ring rings[2] = {Ring(16), Ring(16)};
    std::vector<std::pair<uint64_t, uint8_t>> events;

    for (uint32_t i = 0; i < nsubs; i++) {
      Sub s;
      s.seq = i + 1;
      const int nw = 1 + (int) (rng() % 3);
      for (int k = 0; k < nw; k++) {
        Write w;
        w.mem = (int) (rng() % kMemCount);
        if (rng() % 3 == 0) {
          // 固定熱段：驗證同一段連續改寫
          w.off = 0;
          w.size = 512;
        } else {
          w.off = ((rng() % (kMemSize - 64)) / 4) * 4;
          w.size = 4 * (1 + rng() % 16);
        }
        if (w.off + w.size > kMemSize) w.size = kMemSize - w.off;
        w.owner = (uint8_t) (1 + rng() % 3);
        s.writes.push_back(w);
      }
      // 送出時（execution）：依提交順序更新屬主、兩張卡記憶體、參考模型
      std::vector<CopyRange> ranges;
      for (size_t k = 0; k < s.writes.size(); k++) {
        const Write &w = s.writes[k];
        for (uint32_t x = 0; x < w.size; x++) {
          const uint32_t at = w.off + x;
          const uint8_t val = (uint8_t) ((s.seq * 31u + (uint32_t) w.mem * 17u + at * 7u + x) & 0xffu);
          ref[w.mem][at] = val;
          owner[w.mem][at] = w.owner;
          if (w.owner & 1) mem[w.mem][0][at] = val;
          if (w.owner & 2) mem[w.mem][1][at] = val;
        }
        ranges.push_back({(uint64_t) w.mem, w.off, w.size, 0x1000u + k, 0});
      }
      CopyPlan plan = plan_copies(ranges, kSlotBytes, kSlotCount);
      ASSERT_TRUE(plan.ok);
      std::vector<uint32_t> phys[2];
      for (int g = 0; g < 2; g++) ASSERT_TRUE(rings[g].reserve(s.seq, plan.slots_used, phys[g]));
      // 每筆送出在兩張卡上各有一份暫存快照（從當時的 GPU 記憶體抄）
      for (const auto &piece : plan.pieces) {
        Sub::Staged st;
        st.mem = (uint32_t) piece.mem;
        st.off = (uint32_t) piece.off;
        st.size = (uint32_t) piece.size;
        st.local_slot = piece.local_slot;
        for (int g = 0; g < 2; g++) {
          std::vector<uint8_t> snap(piece.size);
          std::copy(mem[piece.mem][g].begin() + piece.off, mem[piece.mem][g].begin() + piece.off + piece.size, snap.begin());
          st.snap.push_back({(uint8_t) g, std::move(snap)});
        }
        s.staged.push_back(std::move(st));
      }
      subs.push_back(std::move(s));
      for (int g = 0; g < 2; g++) events.push_back({subs.back().seq, (uint8_t) g});
    }

    std::shuffle(events.begin(), events.end(), rng);
    uint64_t kept_total = 0;
    for (auto &ev : events) {
      Sub &s = subs[ev.first - 1];
      const int g = ev.second;
      for (const auto &st : s.staged) {
        const std::vector<uint8_t> &snap = st.snap[g].second;
        // 目前屬主：A 讀 A 或 BOTH；B 只讀 B
        uint32_t p = 0;
        while (p < st.size) {
          const uint32_t at = st.off + p;
          const uint8_t o = owner[st.mem][at];
          const bool mine = (g == 0) ? (o != 2) : (o == 2);  // OWN_CPU 也可能，但寫過的位元組 owner 已設
          uint32_t q = p + 1;
          while (q < st.size) {
            const uint8_t o2 = owner[st.mem][st.off + q];
            const bool mine2 = (g == 0) ? (o2 != 2) : (o2 == 2);
            if (mine2 != mine) break;
            q++;
          }
          if (mine) {
            std::vector<std::pair<uint64_t, uint64_t>> parts;
            ver[g][st.mem].allowed_parts(st.off + p, st.off + q, s.seq, parts);
            for (auto &part : parts) {
              const uint32_t a = (uint32_t) part.first, b = (uint32_t) part.second;
              fuse_block(shadow[st.mem].data() + a, last[st.mem].data() + a, snap.data() + (p + (a - (st.off + p))), b - a, &kept_total);
              ver[g][st.mem].set(a, b, s.seq);
            }
          }
          p = q;
        }
      }
      ASSERT_EQ(rings[g].release(s.seq), 1u);
    }
    EXPECT_EQ(kept_total, 0u) << "seed=" << seed;
    for (uint32_t m = 0; m < kMemCount; m++) {
      ASSERT_EQ(shadow[m], ref[m]) << "seed=" << seed << " mem=" << m;
      ASSERT_EQ(last[m], ref[m]) << "seed=" << seed << " mem=" << m;
    }
    for (int g = 0; g < 2; g++) EXPECT_EQ(rings[g].free_count(), 16u);
  }
}
