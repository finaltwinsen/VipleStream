/**
 * @file tests/unit/test_vr_dualgpu_latency.cpp
 * @brief §VR-DUAL-AUTO：src/vr/vr_dualgpu_latency.h 的純邏輯（年齡換算、10 秒窗口 p95、
 *        過期、換場次、太少樣本、壞輸入）。全部用假的時間，規格數字寫死不引用標頭常數。
 *        和 test_vr_capture_health.cpp 同樣的約定：不 include ../tests_common.h。
 */
// standard includes
#include <cmath>
#include <cstdint>
#include <limits>

// test imports
#include <gtest/gtest.h>

// local imports
#include <src/vr/vr_dualgpu_latency.h>

namespace lat = vr::dualgpu_latency;

namespace {
  constexpr int64_t kSec = 1'000'000'000LL;
  constexpr int64_t kMs = 1'000'000LL;
  constexpr int64_t kT0 = 100 * kSec;  // 起點（vr_clock 奈秒，不從 0 起算）

  /// 在 [t0, t0+10s) 這個窗口餵 n_10 張 10 ms、n_100 張 100 ms（都落在窗口內）
  void feed_window(lat::tracker_t &t, int64_t t0, int n_10, int n_100) {
    int64_t at = t0;
    for (int i = 0; i < n_10; ++i, at += 5 * kMs) {
      t.sample(10.0, at);
    }
    for (int i = 0; i < n_100; ++i, at += 5 * kMs) {
      t.sample(100.0, at);
    }
  }
}  // namespace

// ── 年齡換算 ──────────────────────────────────────────────────────────────────

TEST(VrDualLatencyAge, ConvertsBothPathsSameTimeline) {
  // 起點（姿態發布）到終點（編碼完成）12.5 ms：兩條路最後都換成這條 vr_clock ns 時間軸
  const auto a = lat::age_ms(kT0, kT0 + 12 * kMs + 500'000);
  ASSERT_TRUE(a.has_value());
  EXPECT_DOUBLE_EQ(*a, 12.5);
  const auto b = lat::age_ms(kT0, kT0 + 1);  // 1 ns
  ASSERT_TRUE(b.has_value());
  EXPECT_DOUBLE_EQ(*b, 1e-6);
}

TEST(VrDualLatencyAge, BadEndpointsAreUnknown) {
  EXPECT_FALSE(lat::age_ms(0, kT0).has_value());  // 0＝沒對到姿態／查不到發布時刻
  EXPECT_FALSE(lat::age_ms(-5, kT0).has_value());
  EXPECT_FALSE(lat::age_ms(kT0, kT0).has_value());  // 終點沒有比起點晚
  EXPECT_FALSE(lat::age_ms(kT0, kT0 - 1).has_value());  // 時鐘倒退
  EXPECT_FALSE(lat::age_ms(kT0, kT0 + 1000 * kMs + 1).has_value());  // 超過 1 秒：接錯時鐘或跨場次
  const auto edge = lat::age_ms(kT0, kT0 + 1000 * kMs);  // 整整 1 秒還算
  ASSERT_TRUE(edge.has_value());
  EXPECT_DOUBLE_EQ(*edge, 1000.0);
}

// ── 窗口 p95 ──────────────────────────────────────────────────────────────────

TEST(VrDualLatencyWindow, P95OfCompletedWindowOnly) {
  lat::tracker_t t;
  t.reset_session(kT0);
  const uint64_t gen = t.generation();
  feed_window(t, kT0, 1000, 0);
  // 窗口還沒收完：沒有完整窗口，讀不到
  EXPECT_FALSE(t.latest_p95(kT0 + 9 * kSec, gen).has_value());
  // 第一張跨到下一個窗口時收成（寫死的 10 秒）：p95 在 10 ms 那一格（0.25 ms 格寬，回上緣）
  t.sample(10.0, kT0 + 10 * kSec);
  const auto p = t.latest_p95(kT0 + 10 * kSec, gen);
  ASSERT_TRUE(p.has_value());
  EXPECT_GE(*p, 10.0);
  EXPECT_LE(*p, 10.25);
  EXPECT_EQ(t.completed_samples(), 1000u);
}

TEST(VrDualLatencyWindow, P95BoundaryWithOutliers) {
  // 95% 正好落在 10 ms 那一格：5% 的 100 ms 不影響 p95
  lat::tracker_t t;
  t.reset_session(kT0);
  feed_window(t, kT0, 950, 50);
  t.sample(10.0, kT0 + 10 * kSec);
  const auto p = t.latest_p95(kT0 + 10 * kSec, t.generation());
  ASSERT_TRUE(p.has_value());
  EXPECT_LE(*p, 10.25);
  // 少一張 10 ms（949）：p95 就要往上找到 100 ms 那一格
  lat::tracker_t t2;
  t2.reset_session(kT0);
  feed_window(t2, kT0, 949, 51);
  t2.sample(10.0, kT0 + 10 * kSec);
  const auto p2 = t2.latest_p95(kT0 + 10 * kSec, t2.generation());
  ASSERT_TRUE(p2.has_value());
  EXPECT_GE(*p2, 100.0);
  EXPECT_LE(*p2, 100.25);
}

TEST(VrDualLatencyWindow, TooFewSamplesStaysUnknown) {
  lat::tracker_t t;
  t.reset_session(kT0);
  feed_window(t, kT0, 29, 0);  // 寫死的下限 30
  t.sample(10.0, kT0 + 10 * kSec);
  EXPECT_FALSE(t.latest_p95(kT0 + 10 * kSec, t.generation()).has_value());
  lat::tracker_t t2;
  t2.reset_session(kT0);
  feed_window(t2, kT0, 30, 0);
  t2.sample(10.0, kT0 + 10 * kSec);
  EXPECT_TRUE(t2.latest_p95(kT0 + 10 * kSec, t2.generation()).has_value());
}

TEST(VrDualLatencyWindow, InvalidSamplesNeverCount) {
  lat::tracker_t t;
  t.reset_session(kT0);
  feed_window(t, kT0, 29, 0);
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  for (int i = 0; i < 100; ++i) {
    t.sample(nan, kT0 + i * kMs);
    t.sample(inf, kT0 + i * kMs);
    t.sample(-1.0, kT0 + i * kMs);
    t.sample(2000.0, kT0 + i * kMs);  // 超出直方圖範圍
    t.sample(10.0, kT0 - kSec);  // 時鐘倒退到窗口之前
  }
  t.sample(10.0, kT0 + 10 * kSec);
  EXPECT_EQ(t.completed_samples(), 29u);  // 只有 29 張合法的進來
  EXPECT_FALSE(t.latest_p95(kT0 + 10 * kSec, t.generation()).has_value());
}

// ── 過期與換場次 ──────────────────────────────────────────────────────────────

TEST(VrDualLatencyWindow, StaleAfter15Seconds) {
  lat::tracker_t t;
  t.reset_session(kT0);
  const uint64_t gen = t.generation();
  feed_window(t, kT0, 1000, 0);
  t.sample(10.0, kT0 + 10 * kSec);  // 窗口在 kT0+10s 收成
  // 完成後超過 15 秒沒有新窗口：未知（寫死的 15 秒，邊界含）
  EXPECT_TRUE(t.latest_p95(kT0 + 25 * kSec, gen).has_value());
  EXPECT_FALSE(t.latest_p95(kT0 + 25 * kSec + 1, gen).has_value());
  EXPECT_FALSE(t.latest_p95(kT0 + 40 * kSec, gen).has_value());
  // 讀者的時鐘比完成時刻還早（換了時鐘來源）：不可信
  EXPECT_FALSE(t.latest_p95(kT0 + 9 * kSec, gen).has_value());
}

TEST(VrDualLatencyWindow, LongGapEmptyWindowsReplaceStale) {
  lat::tracker_t t;
  t.reset_session(kT0);
  const uint64_t gen = t.generation();
  feed_window(t, kT0, 1000, 0);
  // 35 秒後才回來一張：中間的窗口都是空的，最近完成的窗口是空的 → 未知，
  // 不會把 35 秒前那個窗口的 p95 當成現在的
  t.sample(10.0, kT0 + 35 * kSec);
  EXPECT_EQ(t.completed_samples(), 0u);
  EXPECT_FALSE(t.latest_p95(kT0 + 35 * kSec, gen).has_value());
}

TEST(VrDualLatencyWindow, SessionChangeForgetsEverything) {
  lat::tracker_t t;
  t.reset_session(kT0);
  const uint64_t gen1 = t.generation();
  feed_window(t, kT0, 1000, 0);
  t.sample(10.0, kT0 + 10 * kSec);
  ASSERT_TRUE(t.latest_p95(kT0 + 10 * kSec, gen1).has_value());
  // 換場次：generation 換了、舊窗口清掉，拿舊 generation 問也是未知
  t.reset_session(kT0 + 20 * kSec);
  const uint64_t gen2 = t.generation();
  EXPECT_NE(gen1, gen2);
  EXPECT_FALSE(t.latest_p95(kT0 + 20 * kSec, gen1).has_value());
  EXPECT_FALSE(t.latest_p95(kT0 + 20 * kSec, gen2).has_value());
  // 新場次自己收完一個窗口之後才有數字（而且是新場次的）
  feed_window(t, kT0 + 20 * kSec, 0, 1000);
  t.sample(100.0, kT0 + 30 * kSec);
  const auto p = t.latest_p95(kT0 + 30 * kSec, gen2);
  ASSERT_TRUE(p.has_value());
  EXPECT_GE(*p, 100.0);
  EXPECT_FALSE(t.latest_p95(kT0 + 30 * kSec, gen1).has_value());  // 舊場次的號碼永遠問不到
}

// ── 全域入口（編碼執行緒／編排器共用同一件）─────────────────────────────────────

TEST(VrDualLatencyGlobal, NoteResetAndReadShareOneTracker) {
  lat::reset_for_session(kT0);
  const uint64_t gen = lat::session_generation();
  for (int i = 0; i < 100; ++i) {
    lat::note_encode_age_ms(20.0, kT0 + i * 50 * kMs);
  }
  EXPECT_FALSE(lat::latest_p95_ms(kT0 + 5 * kSec, gen).has_value());
  lat::note_encode_age_ms(20.0, kT0 + 10 * kSec);
  const auto p = lat::latest_p95_ms(kT0 + 10 * kSec, gen);
  ASSERT_TRUE(p.has_value());
  EXPECT_GE(*p, 20.0);
  EXPECT_LE(*p, 20.25);
  // 換場次之後 generation 改變，舊的讀不到（編排器靠這個對齊）
  lat::reset_for_session(kT0 + 12 * kSec);
  EXPECT_NE(lat::session_generation(), gen);
  EXPECT_FALSE(lat::latest_p95_ms(kT0 + 12 * kSec, gen).has_value());
}

TEST(VrDualGpuLatency, OnlyMatchedFreshPicturesCount) {
  namespace lat = vr::dualgpu_latency;
  const int64_t t0 = 1'000'000'000'000LL;
  lat::reset_for_session(t0);
  const uint64_t gen = lat::session_generation();
  const uint64_t encoded_before = lat::encoded_total().load();
  for (int i = 0; i < 1000; ++i) {
    const int64_t done = t0 + i * 10'000'000LL;
    lat::note_encoded(done - 20'000'000LL, true, false, done);  // 20 ms
    lat::note_encoded(done - 200'000'000LL, true, true, done);  // 重編的舊張
    lat::note_encoded(done - 200'000'000LL, false, false, done);  // 沒對到姿態
    lat::note_encoded(0, true, false, done);  // 查不到發布時刻
  }
  EXPECT_EQ(lat::encoded_total().load() - encoded_before, 3000u);  // 重編的舊張不算；沒對到姿態的仍是一張新畫面
  const int64_t end = t0 + 10'000'000'000LL;
  lat::note_encoded(end - 20'000'000LL, true, false, end);
  const auto p95 = lat::latest_p95_ms(end, gen);
  ASSERT_TRUE(p95.has_value());
  EXPECT_NEAR(*p95, 20.0, 0.5);
}
