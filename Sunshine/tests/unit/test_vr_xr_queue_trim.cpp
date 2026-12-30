/**
 * @file tests/unit/test_vr_xr_queue_trim.cpp
 * @brief §VR-QUEUE-TRIM：顯示卡吃滿時把放行往後挪，張數不掉、延遲變短；沒吃滿時不動。
 */
#include "../../tools/linux_vr/runtime/viple_xr_queue_trim.h"

#include "../tests_common.h"

#include <random>
#include <vector>

namespace {
  constexpr int64_t kMs = 1000000;
  constexpr int64_t kPeriod = 6944444;

  struct Load {
    int64_t cpu = 3 * kMs;  // 放行到全部送出
    int64_t gpu = 9300000;  // 顯示卡畫一張
    int64_t gpu_jitter = 0;
    int64_t cpu_jitter = 0;
    int spike_every = 0;  // 每幾張卡一次 60 ms
  };

  struct Out {
    double fps = 0;
    double latency_ms = 0;  // 放行（取姿態）→ 顯示卡畫完，後半場平均
    int64_t delay = 0;
  };

  // 單執行緒的遊戲：放行 → CPU 送出 → 回來等下一次放行；顯示卡一張接一張。放行同 runtime：格線、第 k−2 張完成、delay
  Out run(const Load &l, bool trim, int frames = 6000, unsigned seed = 7) {
    viple_xr::QueueTrim q;
    q.set_enabled(trim);
    std::mt19937 rng(seed);
    auto jit = [&](int64_t j) {
      return j == 0 ? 0 : std::uniform_int_distribution<int64_t>(-j, j)(rng);
    };
    std::vector<int64_t> done(static_cast<size_t>(frames) + 1, 0);
    int64_t now = 0, grid = 0, gpu_free = 0;
    double lat = 0;
    int64_t t_half = 0;
    struct Ev { int64_t t; uint64_t f; };
    std::vector<Ev> pending;  // 還沒通知的完成事件：到那個時刻才讓控制器知道，不可以偷看未來
    auto flush = [&](int64_t t) {
      while (!pending.empty() && pending.front().t <= t) {
        q.note_done(pending.front().f, pending.front().t);
        pending.erase(pending.begin());
      }
    };
    for (int k = 1; k <= frames; k++) {
      int64_t rel = std::max(now, grid);
      if (k > 2) rel = std::max(rel, done[static_cast<size_t>(k - 2)]);
      flush(rel);
      rel = std::max(rel, q.release_at(static_cast<uint64_t>(k)));
      grid = grid + ((rel - grid) / kPeriod + 1) * kPeriod;
      int64_t cpu = l.cpu + jit(l.cpu_jitter);
      if (l.spike_every != 0 && k % l.spike_every == 0) cpu += 60 * kMs;
      const int64_t sub = rel + cpu;
      flush(sub);
      q.note_submitted(static_cast<uint64_t>(k), sub, kPeriod);
      // 遊戲一邊畫一邊送：顯示卡從 CPU 送到三成時就可以開始
      const int64_t start = std::max(gpu_free, rel + cpu * 3 / 10);
      const int64_t end = std::max(start + l.gpu + jit(l.gpu_jitter), sub);
      gpu_free = end;
      done[static_cast<size_t>(k)] = end;
      pending.push_back({end, static_cast<uint64_t>(k)});
      now = sub;
      if (k == frames / 2) t_half = end;
      if (k > frames / 2) lat += static_cast<double>(end - rel);
    }
    Out o;
    o.fps = (frames - frames / 2) * 1e9 / static_cast<double>(done[static_cast<size_t>(frames)] - t_half);
    o.latency_ms = lat / (frames - frames / 2) / 1e6;
    o.delay = q.delay_ns();
    return o;
  }
}  // namespace

TEST(VrXrQueueTrim, FullGpuGetsShorterLatencyAtTheSameRate) {
  const Load l;
  const Out off = run(l, false), on = run(l, true);
  EXPECT_NEAR(off.latency_ms, 18.6, 0.5);  // 兩張的時間
  EXPECT_LT(on.latency_ms, off.latency_ms - 4.0);
  EXPECT_GT(on.fps, off.fps * 0.995);
}

TEST(VrXrQueueTrim, KeepsTheRateWithJitter) {
  Load l;
  l.gpu_jitter = 1 * kMs;
  l.cpu_jitter = 700000;
  const Out off = run(l, false), on = run(l, true);
  EXPECT_GT(on.fps, off.fps * 0.985);
  EXPECT_LT(on.latency_ms, off.latency_ms - 2.0);
}

TEST(VrXrQueueTrim, DoesNothingWhenTheGameKeepsUp) {
  Load l;
  l.gpu = 4 * kMs;
  l.gpu_jitter = 500000;
  const Out off = run(l, false), on = run(l, true);
  EXPECT_EQ(on.delay, 0);
  EXPECT_NEAR(on.fps, 144.0, 0.5);
  EXPECT_NEAR(on.latency_ms, off.latency_ms, 0.05);
}

TEST(VrXrQueueTrim, DoesNothingWhenTheCpuIsTheLimit) {
  Load l;
  l.cpu = 10 * kMs;
  l.gpu = 5 * kMs;
  const Out off = run(l, false), on = run(l, true);
  EXPECT_EQ(on.delay, 0);
  EXPECT_NEAR(on.fps, off.fps, 0.2);
}

TEST(VrXrQueueTrim, SurvivesHitches) {
  Load l;
  l.spike_every = 200;
  l.gpu_jitter = 300000;
  const Out off = run(l, false), on = run(l, true);
  EXPECT_GT(on.fps, off.fps * 0.985);
  EXPECT_LT(on.latency_ms, off.latency_ms - 3.0);
}

TEST(VrXrQueueTrim, BacksOffWhenTheGameSuddenlyGetsLighter) {
  viple_xr::QueueTrim q;
  // 顯示卡吃滿：餘裕 6 ms，delay 會長出來
  int64_t t = 0;
  uint64_t f = 1;
  auto feed = [&](int64_t slack) {
    t += 9 * kMs;
    q.note_submitted(f, t, kPeriod);
    q.note_done(f - 1, t + slack);
    f++;
  };
  for (int i = 0; i < 600; i++) feed(6 * kMs);
  EXPECT_GT(q.delay_ns(), 3 * kMs);
  // 換到輕的場景：一個視窗（加上不算的幾張）內就退掉大半
  const int64_t before = q.delay_ns();
  for (int i = 0; i < viple_xr::QueueTrim::kWindow + viple_xr::QueueTrim::kSettle + 1; i++) feed(-5 * kMs);
  EXPECT_LE(q.delay_ns(), before - 5 * kMs > 0 ? before - 5 * kMs : 0);
}

TEST(VrXrQueueTrim, OffMeansNoWait) {
  viple_xr::QueueTrim q;
  q.set_enabled(false);
  for (uint64_t f = 1; f < 500; f++) {
    q.note_submitted(f, static_cast<int64_t>(f) * 9 * kMs, kPeriod);
    if (f > 1) q.note_done(f - 1, static_cast<int64_t>(f) * 9 * kMs + 6 * kMs);
  }
  EXPECT_EQ(q.release_at(499), 0);
}
