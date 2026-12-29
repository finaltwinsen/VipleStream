/**
 * @file tests/unit/test_view_phase_policy.cpp
 * @brief §VIEW-PHASE：觀看端回報等待 → 主機擷取節拍微調的政策（view_phase_policy.h）。
 *
 * 模擬迴圈：兩邊時脈差 ±50 ppm、到達抖動全幅 1～3 ms、回報延遲 1.5 秒、起始相位任意，
 * 證明 60 秒內收斂、之後等待中位數小於 5 ms、錯過垂直同步的比例不比沒調時高、
 * 每張的週期變化不超過 100 µs。另外測線格式解析（長度與範圍）與幾種該停下來的情況。
 */
#include "../tests_common.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <queue>
#include <random>
#include <src/view_phase_policy.h>
#include <utility>
#include <vector>

namespace {
  using view_phase::report_t;

  report_t make_report(std::uint32_t seq, std::uint32_t p05, std::uint32_t p50,
                       std::uint32_t period = 16667, std::uint32_t fps_x100 = 6000,
                       bool enabled = true, std::uint16_t samples = 60) {
    report_t r;
    r.enabled = enabled;
    r.seq = seq;
    r.wait_p05_us = p05;
    r.wait_p50_us = p50;
    r.screen_period_us = period;
    r.stream_fps_x100 = fps_x100;
    r.samples = samples;
    return r;
  }

  double quantile(std::vector<double> values, double p) {
    if (values.empty()) {
      return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[std::min(values.size() - 1, static_cast<std::size_t>(p * static_cast<double>(values.size() - 1)))];
  }

  void advance_frames(view_phase::controller_t &c, int frames, std::int64_t now_ms) {
    for (int i = 0; i < frames; ++i) {
      c.advance_frame(now_ms);
    }
  }

  struct sim_result_t {
    double median_wait_50_60_ms = 0;
    double median_wait_last10_ms = 0;
    double miss_after_60 = 0;  ///< 等待接近一整格（剛錯過垂直同步）的比例，60 秒之後
    std::int64_t max_step_us = 0;
  };

  /// 一次模擬：true 時間＝觀看端時鐘。螢幕週期 Ts，擷取間隔是 Ts 乘上時脈差。
  /// 畫面在擷取後 pipeline_us 才解好（常數，併進相位），到達再加 per-frame 抖動。
  /// 等待＝解好時刻到下一個垂直同步；等待接近一整格就是剛錯過。
  sim_result_t run_sim(double drift_ppm, double jitter_pp_us, double start_phase_us, bool tuned, std::uint64_t seed, double seconds = 120.0) {
    const double ts = 1e6 / 60.0;                       // 螢幕 60 Hz
    const double th = ts * (1.0 + drift_ppm * 1e-6);    // 主機擷取間隔（true 時間）
    const double pipeline_us = 7300.0;
    const double end_us = seconds * 1e6;

    std::mt19937_64 rng {seed};
    std::uniform_real_distribution<double> jitter_dist {-jitter_pp_us / 2.0, jitter_pp_us / 2.0};

    view_phase::controller_t ctrl;
    std::queue<std::pair<std::int64_t, report_t>> pending;  // （送達時刻 ms, 回報）
    std::vector<std::pair<double, double>> waits;           // （解好時刻 µs, 等待 µs）
    std::uint32_t seq = 0;
    std::size_t window_begin = 0;
    double next_report_us = 1e6;  // 每 1 秒彙總一次
    std::int64_t prev_applied = 0;
    sim_result_t result;

    for (long long i = 0;; ++i) {
      const double capture_us = start_phase_us + static_cast<double>(i) * th;
      if (capture_us > end_us) {
        break;
      }
      const auto now_ms = static_cast<std::int64_t>(capture_us / 1000.0);
      while (!pending.empty() && pending.front().first <= now_ms) {
        ctrl.on_report(pending.front().second, 1, now_ms);
        pending.pop();
      }
      std::int64_t applied = 0;
      if (tuned) {
        applied = ctrl.advance_frame(now_ms);
        result.max_step_us = std::max(result.max_step_us, llabs(applied - prev_applied));
        prev_applied = applied;
      }

      const double ready_us = capture_us + static_cast<double>(applied) + pipeline_us + jitter_dist(rng);
      double phase = std::fmod(ready_us, ts);
      if (phase < 0) {
        phase += ts;
      }
      double wait = ts - phase;
      if (wait >= ts) {
        wait -= ts;
      }
      waits.emplace_back(ready_us, wait);

      if (ready_us >= next_report_us) {
        std::vector<double> window;
        while (window_begin < waits.size() && waits[window_begin].first <= next_report_us - 1e6) {
          ++window_begin;
        }
        for (std::size_t k = window_begin; k < waits.size(); ++k) {
          window.push_back(waits[k].second);
        }
        report_t r;
        r.enabled = true;
        r.seq = ++seq;
        r.wait_p05_us = static_cast<std::uint32_t>(llround(quantile(window, 0.05)));
        r.wait_p50_us = static_cast<std::uint32_t>(llround(quantile(window, 0.5)));
        r.screen_period_us = static_cast<std::uint32_t>(llround(ts));
        r.stream_fps_x100 = 6000;
        r.samples = static_cast<std::uint16_t>(std::min<std::size_t>(window.size(), view_phase::kMaxSamples));
        // 回報延遲 1.5 秒才送達主機。
        pending.emplace(static_cast<std::int64_t>(next_report_us / 1000.0) + 1500, r);
        next_report_us += 1e6;
      }
    }

    const auto window_stats = [&](double from_s, double to_s, double &median_ms, double &miss) {
      std::vector<double> w;
      std::size_t miss_n = 0;
      for (const auto &[at, wait] : waits) {
        if (at >= from_s * 1e6 && at < to_s * 1e6) {
          w.push_back(wait);
          if (wait > ts - 2000.0) {
            ++miss_n;
          }
        }
      }
      median_ms = quantile(w, 0.5) / 1000.0;
      miss = w.empty() ? 0.0 : static_cast<double>(miss_n) / static_cast<double>(w.size());
    };
    double miss_50_60 = 0.0;
    window_stats(50.0, 60.0, result.median_wait_50_60_ms, miss_50_60);
    window_stats(seconds - 10.0, seconds, result.median_wait_last10_ms, result.miss_after_60);
    return result;
  }
}  // namespace

TEST(ViewPhase, WireLayoutIsLittleEndianVersioned) {
  const auto r = make_report(0x01020304, 2500, 3900);
  std::uint8_t out[view_phase::kWireSize + 2];
  std::memset(out, 0xEE, sizeof(out));
  view_phase::encode_report(r, out);

  EXPECT_EQ(view_phase::kWireSize, 28u);
  EXPECT_EQ(view_phase::kPtype, 0x5515);
  EXPECT_EQ(out[0], 1);  // 版本
  EXPECT_EQ(out[1], 1);  // 啟用
  EXPECT_EQ(out[2], 0);
  EXPECT_EQ(out[3], 0);
  const std::uint8_t seq[] = {0x04, 0x03, 0x02, 0x01};
  EXPECT_EQ(std::memcmp(out + 4, seq, 4), 0);
  EXPECT_EQ(out[26], 0);
  EXPECT_EQ(out[27], 0);
  // 不可以寫超過版面
  EXPECT_EQ(out[view_phase::kWireSize], 0xEE);

  report_t back;
  ASSERT_TRUE(view_phase::parse_report(out, view_phase::kWireSize, back));
  EXPECT_TRUE(back.enabled);
  EXPECT_EQ(back.seq, r.seq);
  EXPECT_EQ(back.wait_p05_us, r.wait_p05_us);
  EXPECT_EQ(back.wait_p50_us, r.wait_p50_us);
  EXPECT_EQ(back.screen_period_us, r.screen_period_us);
  EXPECT_EQ(back.stream_fps_x100, r.stream_fps_x100);
  EXPECT_EQ(back.samples, r.samples);
}

TEST(ViewPhase, ParseRejectsBadLengthVersionAndRanges) {
  const auto good = make_report(7, 2500, 3900);
  std::uint8_t bytes[view_phase::kWireSize];
  view_phase::encode_report(good, bytes);
  report_t out;

  EXPECT_FALSE(view_phase::parse_report(nullptr, view_phase::kWireSize, out));
  EXPECT_FALSE(view_phase::parse_report(bytes, view_phase::kWireSize - 1, out));
  EXPECT_FALSE(view_phase::parse_report(bytes, view_phase::kWireSize + 1, out));

  std::uint8_t bad[view_phase::kWireSize];
  std::memcpy(bad, bytes, sizeof(bad));
  bad[0] = 2;  // 版本
  EXPECT_FALSE(view_phase::parse_report(bad, sizeof(bad), out));
  std::memcpy(bad, bytes, sizeof(bad));
  bad[1] = 2;  // 狀態
  EXPECT_FALSE(view_phase::parse_report(bad, sizeof(bad), out));

  const auto rejected = [&](const report_t &r) {
    std::uint8_t b[view_phase::kWireSize];
    view_phase::encode_report(r, b);
    return !view_phase::parse_report(b, sizeof(b), out);
  };
  EXPECT_TRUE(rejected(make_report(1, 2500, 3900, 0)));                 // 啟用卻沒週期
  EXPECT_TRUE(rejected(make_report(1, 2500, 3900, 999999)));            // 週期超出範圍
  EXPECT_TRUE(rejected(make_report(1, 2500, 3900, 16667, 0)));          // 啟用卻沒幀率
  EXPECT_TRUE(rejected(make_report(1, 2500, 3900, 16667, 200000)));     // 幀率超出範圍
  EXPECT_TRUE(rejected(make_report(1, 2500, 3900, 16667, 6000, true, 0)));   // 啟用卻沒樣本
  EXPECT_TRUE(rejected(make_report(1, 2500, 3900, 16667, 6000, true, 5000))); // 樣本數超出範圍
  EXPECT_TRUE(rejected(make_report(1, 3900, 2500)));                    // p50 小於 p05
  EXPECT_TRUE(rejected(make_report(1, 2500, 40000)));                   // 等待超過兩格

  // 停用那則：等等待與樣本是 0、週期與幀率可以帶，解析要過。
  std::uint8_t b[view_phase::kWireSize];
  view_phase::encode_report(make_report(9, 0, 0, 16667, 6000, false, 0), b);
  ASSERT_TRUE(view_phase::parse_report(b, sizeof(b), out));
  EXPECT_FALSE(out.enabled);
  EXPECT_EQ(out.seq, 9u);
}

TEST(ViewPhase, WrapChoosesShortDirection) {
  // 等待接近一整格＝剛錯過垂直同步：誤差要繞回負邊（往前挪一點點），不是往後挪快一整格。
  EXPECT_LT(view_phase::wrap_half_us(16000 - 2500, 16667), 0);
  EXPECT_EQ(view_phase::wrap_half_us(1000 - 2500, 16667), -1500);
  EXPECT_EQ(view_phase::wrap_half_us(8000 - 2500, 16667), 5500);
  EXPECT_EQ(view_phase::wrap_half_us(9000 - 2500, 16667), 6500);
  EXPECT_EQ(view_phase::wrap_half_us(11000 - 2500, 16667), 8500 - 16667);
}

TEST(ViewPhase, WrapReportMovesCaptureEarlier) {
  view_phase::controller_t c;
  // p05 16 ms（接近一整格）→ 目標要往前（負微調）才對。
  ASSERT_TRUE(c.on_report(make_report(1, 16000, 16200), 1, 1000));
  EXPECT_EQ(c.state(), view_phase::state_e::track);
  EXPECT_LT(c.desired_us(), 0);
}

TEST(ViewPhase, DesiredWrapsAroundInsteadOfStickingAtHalfPeriod) {
  // 時脈漂移讓目標一直往同方向走：到半格邊界要繞回另一側，不可以夾在邊界停住，
  // 否則等待會停在目標之外（模擬迴圈就是這樣失敗的）。
  view_phase::controller_t c;
  for (std::uint32_t seq = 1; seq <= 8; ++seq) {
    ASSERT_TRUE(c.on_report(make_report(seq, 8000, 8200), 1, 1000 * seq));
    advance_frames(c, 60, 1000 * seq);  // 讓已套用追上目標（比照每秒 60 張）
  }
  EXPECT_LT(c.desired_us(), 0);
  EXPECT_GE(c.desired_us(), -16667 / 2);
}

TEST(ViewPhase, StepIsLimitedTo100UsPerFrame) {
  view_phase::controller_t c;
  // 等待 8 ms、目標 2.5 ms，誤差 5.5 ms，第一步目標 0.2×5.5 ms＝1.1 ms。
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  EXPECT_EQ(c.desired_us(), 1100);
  std::int64_t prev = 0;
  for (int i = 0; i < 11; ++i) {
    const auto applied = c.advance_frame(1000 + i);
    EXPECT_LE(llabs(applied - prev), 100);
    prev = applied;
  }
  EXPECT_EQ(c.applied_us(), 1100);
}

TEST(ViewPhase, DisabledAndStaleFadeSlowlyToZero) {
  view_phase::controller_t c;
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  advance_frames(c, 20, 1000);
  ASSERT_EQ(c.applied_us(), 1100);

  // 觀看端送停用：目標改回 0，但已套用的要慢慢收（每張 ≤100 µs），收完才 idle。
  ASSERT_TRUE(c.on_report(make_report(2, 0, 0, 16667, 6000, false, 0), 1, 2000));
  EXPECT_EQ(c.state(), view_phase::state_e::fade);
  std::int64_t prev = c.applied_us();
  for (int i = 0; i < 11; ++i) {
    const auto applied = c.advance_frame(2000 + i);
    EXPECT_LE(llabs(applied - prev), 100);
    prev = applied;
  }
  EXPECT_EQ(c.applied_us(), 0);
  EXPECT_EQ(c.state(), view_phase::state_e::idle);

  // 停報超過 5 秒同樣收回 0。
  ASSERT_TRUE(c.on_report(make_report(3, 8000, 8200), 1, 3000));
  advance_frames(c, 20, 3000);
  ASSERT_GT(c.applied_us(), 0);
  c.advance_frame(3000 + 5001);
  EXPECT_EQ(c.state(), view_phase::state_e::fade);
}

TEST(ViewPhase, DuplicateAndStaleSeqAreIgnored) {
  view_phase::controller_t c;
  ASSERT_TRUE(c.on_report(make_report(5, 8000, 8200), 1, 1000));
  const auto desired = c.desired_us();
  EXPECT_FALSE(c.on_report(make_report(5, 12000, 12200), 1, 2000));  // 同序號重送
  EXPECT_FALSE(c.on_report(make_report(4, 12000, 12200), 1, 2000));  // 倒退
  EXPECT_EQ(c.desired_us(), desired);
  EXPECT_TRUE(c.on_report(make_report(6, 8000, 8200), 1, 2000));
}

TEST(ViewPhase, FpsOrScreenChangeFadesThenReacquires) {
  for (const auto &changed : {make_report(2, 8000, 8200, 16667, 3000), make_report(2, 6000, 6200, 8333, 6000)}) {
    view_phase::controller_t c;
    ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
    advance_frames(c, 20, 1000);
    ASSERT_GT(c.applied_us(), 0);
    ASSERT_TRUE(c.on_report(changed, 1, 2000));
    EXPECT_EQ(c.state(), view_phase::state_e::fade);
    advance_frames(c, 100, 2000);
    EXPECT_EQ(c.applied_us(), 0);
    EXPECT_EQ(c.state(), view_phase::state_e::idle);
    // 新參數的第一則重新接手。
    auto again = changed;
    again.seq = 3;
    ASSERT_TRUE(c.on_report(again, 1, 3000));
    EXPECT_EQ(c.state(), view_phase::state_e::track);
  }
}

TEST(ViewPhase, LargeJitterFades) {
  view_phase::controller_t c;
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  advance_frames(c, 20, 1000);
  ASSERT_GT(c.applied_us(), 0);
  // p50−p05＝8 ms（週期 16.7 ms）：p05 不代表相位，先收回 0。
  ASSERT_TRUE(c.on_report(make_report(2, 4000, 12000), 1, 2000));
  EXPECT_EQ(c.state(), view_phase::state_e::fade);
}

TEST(ViewPhase, TwoViewersStopAdjustmentUntilOneRemains) {
  view_phase::controller_t c;
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  advance_frames(c, 20, 1000);
  ASSERT_GT(c.applied_us(), 0);

  // 第二個觀看端回報：判定多人，慢慢收，不套用任何一邊。
  ASSERT_TRUE(c.on_report(make_report(1, 3000, 3200), 2, 2000));
  EXPECT_EQ(c.state(), view_phase::state_e::fade);
  advance_frames(c, 100, 2000);
  EXPECT_EQ(c.applied_us(), 0);
  EXPECT_EQ(c.state(), view_phase::state_e::idle);

  // 兩邊還在交替回報時不重新接。
  ASSERT_TRUE(c.on_report(make_report(2, 8000, 8200), 1, 3000));
  ASSERT_TRUE(c.on_report(make_report(2, 3000, 3200), 2, 4000));
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  EXPECT_EQ(c.applied_us(), 0);

  // 只剩來源 2 連續回報滿 5 秒才重新接（4000 起算：8000 還差一點，9000 到）。
  ASSERT_TRUE(c.on_report(make_report(3, 3000, 3200), 2, 5000));
  ASSERT_TRUE(c.on_report(make_report(4, 3000, 3200), 2, 8000));
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  ASSERT_TRUE(c.on_report(make_report(5, 3000, 3200), 2, 9000));
  EXPECT_EQ(c.state(), view_phase::state_e::track);
}

TEST(ViewPhaseSim, ConvergesWithin60sAndBeatsBaselineMisses) {
  const double ts = 1e6 / 60.0;
  const double drifts[] = {50.0, -50.0};
  const double phases[] = {0.0, 0.37 * ts, 0.83 * ts};
  const double jitters[] = {1000.0, 3000.0};  // 全幅抖動 1 ms 與 3 ms
  std::uint64_t seed = 1000;
  for (const double drift : drifts) {
    for (const double phase : phases) {
      for (const double jitter : jitters) {
        ++seed;
        const auto tuned = run_sim(drift, jitter, phase, true, seed);
        const auto baseline = run_sim(drift, jitter, phase, false, seed);
        SCOPED_TRACE(testing::Message() << "drift=" << drift << "ppm phase=" << phase << "us jitter_pp=" << jitter << "us");
        EXPECT_LT(tuned.median_wait_50_60_ms, 5.0) << "60 秒內要收斂";
        EXPECT_LT(tuned.median_wait_last10_ms, 5.0);
        EXPECT_LE(tuned.miss_after_60, baseline.miss_after_60) << "錯過垂直同步的比例不可比沒調時高";
        EXPECT_LE(tuned.max_step_us, 100);
      }
    }
  }
}
