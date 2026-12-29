/**
 * @file tests/unit/test_dualgpu_thread_wait.cpp
 * @brief §THREAD-WAIT：雙卡 layer 每執行緒等待統計表（tools/linux_vr/dualgpu/viple_layer_thread_wait.h）。
 *
 * 表格在測試裡用 new 建了就不釋放：執行緒的 TLS 指標靠列裡的 owner 回指認表，
 * 表如果銷毀又在同一個位址重建，舊指標會指到已經不見的列。洩漏幾張小表在每個測試程序裡無妨。
 * 假時鐘讓巢狀與相減的數字完全確定；並行測試改用真時鐘，只驗次數與加總。
 */
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <set>
#include <thread>
#include <tools/linux_vr/dualgpu/viple_layer_thread_wait.h>
#include <vector>

namespace tw = viple_dual_thread_wait;

namespace {
  std::atomic<uint64_t> g_fake_ns {1000000};

  uint64_t fake_now() { return g_fake_ns.load(std::memory_order_relaxed); }
  uint64_t real_now() {
    return (uint64_t) std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  long tid_hash() { return (long) std::hash<std::thread::id> {}(std::this_thread::get_id()); }

  tw::Table *fresh_table(bool enabled, tw::Table::ClockFn clock) {
    tw::Table *t = new tw::Table(clock, &tid_hash, enabled);  // 故意不釋放，見檔頭
    return t;
  }
  void reset_fake() { g_fake_ns.store(1000000, std::memory_order_relaxed); }
  void advance(uint64_t ns) { g_fake_ns.fetch_add(ns, std::memory_order_relaxed); }
}  // namespace

TEST(DualGpuThreadWait, DisabledDoesNotAllocateOrCount) {
  reset_fake();
  tw::Table *t = fresh_table(false, &fake_now);
  {
    tw::ScopedWait w(tw::Kind::Submit, *t);
    advance(1000000);
  }
  {
    tw::ScopedQuery q(*t, true);
    EXPECT_EQ(q.finish(7, true), 7);
    advance(1000000);
  }
  EXPECT_EQ(t->allocated_slots(), 0);
  const auto s = t->snapshot();
  for (const auto &r : s.rows) {
    EXPECT_EQ(r.total_ns(), 0u);
    EXPECT_EQ(r.query_calls, 0u);
    EXPECT_EQ(r.query_notready, 0u);
  }
}

TEST(DualGpuThreadWait, NestedOuterAndInsideOnlyCountOutermost) {
  reset_fake();
  tw::Table *t = fresh_table(true, &fake_now);
  tw::Row *row = t->me();
  EXPECT_EQ(t->slot_of(row), 0);
  EXPECT_EQ(row->tid.load(), tid_hash());
  {
    tw::ScopedWait outer(tw::Kind::Submit, *t);
    advance(100);
    {
      tw::ScopedWait inner(tw::Kind::Fence, *t);
      advance(50);
    }
    advance(20);
    {
      tw::ScopedWait lock(tw::Kind::Lock, *t);
      advance(30);
      {
        tw::ScopedWait bq(tw::Kind::Bq, *t);
        advance(10);
      }
      advance(5);
    }
  }
  EXPECT_EQ(row->outer_depth.load(), 0);
  EXPECT_EQ(row->inside_depth.load(), 0);
  const auto s = t->snapshot();
  const auto &r = s.rows[0];
  EXPECT_EQ(r.ns_of(tw::Kind::Submit), 215u);   // 最外層含內層那 50 與 Lock 那 45
  EXPECT_EQ(r.count_of(tw::Kind::Submit), 1u);
  EXPECT_EQ(r.ns_of(tw::Kind::Fence), 0u);      // 巢狀在 Submit 裡，不重複算
  EXPECT_EQ(r.count_of(tw::Kind::Fence), 0u);
  EXPECT_EQ(r.ns_of(tw::Kind::Lock), 45u);      // 內層同理算最外層，含裡面的 Bq
  EXPECT_EQ(r.count_of(tw::Kind::Lock), 1u);
  EXPECT_EQ(r.ns_of(tw::Kind::Bq), 0u);
  EXPECT_EQ(r.count_of(tw::Kind::Bq), 0u);
  EXPECT_EQ(r.outer_ns(), 215u);
  EXPECT_EQ(r.inside_ns(), 45u);
}

TEST(DualGpuThreadWait, SequentialSiblingsEachCount) {
  reset_fake();
  tw::Table *t = fresh_table(true, &fake_now);
  (void) t->me();
  {
    tw::ScopedWait w(tw::Kind::Submit, *t);
    advance(10);
  }
  {
    tw::ScopedWait w(tw::Kind::Fence, *t);
    advance(20);
  }
  {
    tw::ScopedWait w(tw::Kind::Lock, *t);
    advance(30);
  }
  {
    tw::ScopedWait w(tw::Kind::Bq, *t);
    advance(40);
  }
  const auto &r = t->snapshot().rows[0];
  EXPECT_EQ(r.ns_of(tw::Kind::Submit), 10u);
  EXPECT_EQ(r.ns_of(tw::Kind::Fence), 20u);
  EXPECT_EQ(r.ns_of(tw::Kind::Lock), 30u);
  EXPECT_EQ(r.ns_of(tw::Kind::Bq), 40u);
  EXPECT_EQ(r.count_of(tw::Kind::Submit), 1u);
  EXPECT_EQ(r.count_of(tw::Kind::Bq), 1u);
}

TEST(DualGpuThreadWait, SnapshotDiffAndQueryModes) {
  reset_fake();
  tw::Table *t = fresh_table(true, &fake_now);
  (void) t->me();
  const auto s0 = t->snapshot();
  {
    tw::ScopedWait w(tw::Kind::Submit, *t);
    advance(10);
  }
  {
    // 不帶 WAIT、沒等到 B：只記次數與 NOT_READY，時間不進 Query 格
    tw::ScopedQuery q(*t, false);
    advance(999);
    EXPECT_EQ(q.finish(-2, true), -2);
  }
  {
    // 帶 WAIT：時間進 Query 格；這筆即使回 NOT_READY 也不記進 notready（那欄只算輪詢）
    tw::ScopedQuery q(*t, true);
    advance(40);
    EXPECT_EQ(q.finish(-2, true), -2);
  }
  {
    // 先輪詢、後在裡面等第二張卡：只算 promote 之後的時間
    tw::ScopedQuery q(*t, false);
    advance(1000);
    q.promote();
    advance(30);
    EXPECT_EQ(q.finish(0, false), 0);
  }
  const auto s1 = t->snapshot();
  const auto d1 = tw::diff_snapshots(s0, s1);
  const auto &r1 = d1.rows[0];
  EXPECT_EQ(r1.ns_of(tw::Kind::Submit), 10u);
  EXPECT_EQ(r1.ns_of(tw::Kind::Query), 70u);
  EXPECT_EQ(r1.count_of(tw::Kind::Query), 2u);  // WAIT 一筆加 promote 一筆，輪詢那筆只有次數
  EXPECT_EQ(s1.rows[0].count_of(tw::Kind::Query), 2u);
  EXPECT_EQ(s1.rows[0].cells[(size_t) tw::Kind::Query].max_ns, 40u);
  EXPECT_EQ(r1.cells[(size_t) tw::Kind::Query].max_ns, 40u);  // 相減的 max 直接取後側累計最大值
  EXPECT_EQ(r1.query_calls, 3u);
  EXPECT_EQ(r1.query_notready, 1u);

  {
    tw::ScopedWait w(tw::Kind::Submit, *t);
    advance(15);
  }
  const auto s2 = t->snapshot();
  const auto d2 = tw::diff_snapshots(s1, s2);
  EXPECT_EQ(d2.rows[0].ns_of(tw::Kind::Submit), 15u);
  EXPECT_EQ(d2.rows[0].count_of(tw::Kind::Submit), 1u);
  EXPECT_EQ(d2.rows[0].ns_of(tw::Kind::Query), 0u);
  EXPECT_EQ(d2.rows[0].query_calls, 0u);
}

TEST(DualGpuThreadWait, SortedByTotalDescending) {
  reset_fake();
  tw::Table *t = fresh_table(true, &fake_now);
  const auto s0 = t->snapshot();  // 主執行緒還沒佔格，五條執行緒依序佔 0..4
  const uint64_t amounts[5] = {50, 10, 40, 20, 30};
  for (int i = 0; i < 5; i++) {
    std::thread th([t, amt = amounts[i]] {
      tw::ScopedWait w(tw::Kind::Submit, *t);
      advance(amt * 1000);
    });
    th.join();
  }
  const auto d = tw::diff_snapshots(s0, t->snapshot());
  const auto order = tw::sorted_slots_by_total(d);
  const int want[5] = {0, 2, 4, 3, 1};
  for (int i = 0; i < 5; i++) EXPECT_EQ(order[(size_t) i], want[i]);
}

TEST(DualGpuThreadWait, MoreThan32ThreadsLandInOther) {
  reset_fake();
  tw::Table *t = fresh_table(true, &fake_now);
  constexpr int kThreads = 40;
  std::vector<int> slots((size_t) kThreads, -1);
  for (int i = 0; i < kThreads; i++) {  // 一條接一條：佔格順序就是編號順序
    std::thread th([t, i, &slots] {
      tw::Row *r = t->me();
      slots[(size_t) i] = t->slot_of(r);
      tw::ScopedWait w(tw::Kind::Submit, *t);
      advance(1000);
    });
    th.join();
  }
  for (int i = 0; i < tw::kMaxThreads; i++) EXPECT_EQ(slots[(size_t) i], i);
  for (int i = tw::kMaxThreads; i < kThreads; i++) EXPECT_EQ(slots[(size_t) i], tw::kOtherSlot);
  EXPECT_EQ(t->allocated_slots(), kThreads);

  const auto s = t->snapshot();
  EXPECT_EQ(s.rows[0].ns_of(tw::Kind::Submit), 1000u);
  EXPECT_EQ(s.rows[0].count_of(tw::Kind::Submit), 1u);
  EXPECT_EQ(s.rows[(size_t) tw::kMaxThreads - 1].ns_of(tw::Kind::Submit), 1000u);  // 第 32 條有自己的列
  const auto &other = s.rows[(size_t) tw::kOtherSlot];
  EXPECT_TRUE(other.other);
  EXPECT_EQ(other.tid, 0);
  EXPECT_EQ(other.ns_of(tw::Kind::Submit), (uint64_t) (kThreads - tw::kMaxThreads) * 1000u);
  EXPECT_EQ(other.count_of(tw::Kind::Submit), (uint64_t) (kThreads - tw::kMaxThreads));
}

TEST(DualGpuThreadWait, ParallelAddsAreExact) {
  tw::Table *t = fresh_table(true, &real_now);
  constexpr int kThreads = 8;
  constexpr int kIters = 250;
  std::vector<tw::Row *> rows((size_t) kThreads, nullptr);
  std::vector<std::thread> pool;
  for (int i = 0; i < kThreads; i++) {
    pool.emplace_back([t, i, &rows] {
      rows[(size_t) i] = t->me();
      volatile uint64_t sink = 0;
      for (int k = 0; k < kIters; k++) {
        tw::ScopedWait outer(tw::Kind::Submit, *t);
        for (int j = 0; j < 20; j++) sink += (uint64_t) j;
        {
          tw::ScopedWait inner(tw::Kind::Lock, *t);
          for (int j = 0; j < 20; j++) sink += (uint64_t) (j * 3);
        }
      }
      (void) sink;
    });
  }
  for (auto &th : pool) th.join();

  std::set<int> used;
  uint64_t total_submit_count = 0, total_lock_count = 0;
  for (int i = 0; i < kThreads; i++) {
    ASSERT_NE(rows[(size_t) i], nullptr);
    const int slot = t->slot_of(rows[(size_t) i]);
    EXPECT_GE(slot, 0);
    EXPECT_LT(slot, tw::kMaxThreads);
    used.insert(slot);
    EXPECT_EQ(rows[(size_t) i]->outer_depth.load(), 0);
    EXPECT_EQ(rows[(size_t) i]->inside_depth.load(), 0);
  }
  EXPECT_EQ(used.size(), (size_t) kThreads);

  const auto s = t->snapshot();
  for (int slot : used) {
    const auto &r = s.rows[(size_t) slot];
    EXPECT_EQ(r.count_of(tw::Kind::Submit), (uint64_t) kIters);
    EXPECT_EQ(r.count_of(tw::Kind::Lock), (uint64_t) kIters);
    EXPECT_GT(r.ns_of(tw::Kind::Submit), 0u);
    EXPECT_GT(r.ns_of(tw::Kind::Lock), 0u);
    total_submit_count += r.count_of(tw::Kind::Submit);
    total_lock_count += r.count_of(tw::Kind::Lock);
  }
  EXPECT_EQ(total_submit_count, (uint64_t) kThreads * kIters);
  EXPECT_EQ(total_lock_count, (uint64_t) kThreads * kIters);
  EXPECT_EQ(s.rows[(size_t) tw::kOtherSlot].total_ns(), 0u);
}
