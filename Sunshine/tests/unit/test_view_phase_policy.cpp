/**
 * @file tests/unit/test_view_phase_policy.cpp
 * @brief §VIEW-PHASE：觀看端回報等待 → 主機擷取節拍原點微調的政策（view_phase_policy.h）。
 *
 * 第二輪：
 * - 只在主機更新率 ≥ 串流張數的 1.8 倍時調（60 Hz 主機對 60 fps 不調）。
 * - 控制器只輸出「這一張把原點移多少」（±100 µs），累計不設限、不繞半格，停用就停在原地。
 * - 節拍重新定錨時對齊舊格子（next_grid_point_us）。
 * - 樣本不足或等待散開只跳過這一則，不停用、不積分。
 *
 * 模擬迴圈：內容每個主機更新都有新畫面，量「內容產生 → 觀看端垂直同步」的總延遲；
 * 三種主機更新率（120/144/240 Hz）要比不調低，60 Hz 要完全不啟用且總延遲不變，
 * 連續 20 分鐘（±50 ppm）任何 5 秒等待不可整圈轉動，隨機重新定錨每秒約 2 次仍收斂。
 * 另測線格式解析（長度與範圍）與幾種該停下來的情況。
 */
#include "../tests_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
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

  /// 預設主機 120 Hz（對 60 fps 是 2 倍，過閘）
  view_phase::controller_t make_ctrl(std::uint32_t host_x100 = 12000) {
    view_phase::controller_t c;
    c.set_host_refresh_x100(host_x100);
    return c;
  }

  double quantile(std::vector<double> values, double p) {
    if (values.empty()) {
      return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[std::min(values.size() - 1, static_cast<std::size_t>(p * static_cast<double>(values.size() - 1)))];
  }

  void advance_frames(view_phase::controller_t &c, int frames, std::int64_t now_ms, std::int64_t *sum_step = nullptr) {
    for (int i = 0; i < frames; ++i) {
      const auto step = c.advance_frame(now_ms);
      if (sum_step) {
        *sum_step += step;
      }
    }
  }

  struct frame_rec_t {
    double ready_us = 0;
    double wait_us = 0;   ///< 解好 → 下一個觀看端垂直同步
    double total_us = 0;  ///< 內容產生 → 觀看端垂直同步（顯示時刻）
  };

  struct sim_params_t {
    double host_hz = 120.0;
    double viewer_hz = 60.0;
    double stream_fps = 60.0;
    double drift_ppm = 50.0;
    double jitter_pp_us = 3000.0;
    double start_phase_us = 0.0;  ///< 擷取原點相對內容格線的起始相位
    double pipeline_us = 7300.0;
    double seconds = 120.0;
    bool tuned = true;
    bool reanchor = false;  ///< 隨機重新定錨（對齊舊格子），平均每秒 2 次
    std::uint64_t seed = 1;
  };

  struct sim_result_t {
    double median_wait_50_60_ms = 0;
    double median_wait_last10_ms = 0;
    double mean_total_50_60_ms = 0;
    double mean_total_last10_ms = 0;
    double mean_total_60_end_ms = 0;  ///< 60 秒到結尾的平均（涵蓋近一個完整漂移週期，避免最後 10 秒剛好抽到好相位）
    std::int64_t max_step_us = 0;
    bool ever_tracked = false;
    int reanchors = 0;
    std::vector<frame_rec_t> frames;
  };

  /// 一次模擬：true 時間＝觀看端時鐘。內容在主機每個更新週期產生一張（主機時鐘）；
  /// 擷取照串流幀率走（主機時鐘），取「產生時刻不晚於擷取時刻」的最新一張；
  /// 擷取後 pipeline_us 才解好（常數），到達再加 per-frame 抖動。
  /// tunable 時控制器每張回傳的 delta 直接移到擷取原點（grid_origin 與下一個擷取時刻）。
  sim_result_t run_sim(const sim_params_t &p) {
    const double ts_viewer = 1e6 / p.viewer_hz;
    const double i_true = (1e6 / p.stream_fps) * (1.0 + p.drift_ppm * 1e-6);  // 串流間隔（true 時間）
    const double t_host = (1e6 / p.host_hz) * (1.0 + p.drift_ppm * 1e-6);      // 內容更新間隔
    const double end_us = p.seconds * 1e6;

    std::mt19937_64 rng {p.seed};
    std::uniform_real_distribution<double> jitter_dist {-p.jitter_pp_us / 2.0, p.jitter_pp_us / 2.0};
    std::mt19937_64 rng_re {p.seed + 999983};
    std::uniform_real_distribution<double> reanchor_dist {0.25, 0.75};  // 平均 0.5 秒一次

    view_phase::controller_t ctrl;
    ctrl.set_host_refresh_x100(static_cast<std::uint32_t>(std::llround(p.host_hz * 100.0)));
    std::queue<std::pair<std::int64_t, report_t>> pending;  // （送達時刻 ms, 回報）
    sim_result_t result;
    std::uint32_t seq = 0;
    std::size_t window_begin = 0;
    double next_report_us = 1e6;  // 每 1 秒彙總一次
    double grid_origin_us = p.start_phase_us;
    double next_capture_us = p.start_phase_us;
    double next_reanchor_us = p.reanchor ? reanchor_dist(rng_re) * 1e6 : std::numeric_limits<double>::infinity();

    for (;;) {
      const auto now_ms = static_cast<std::int64_t>(next_capture_us / 1000.0);
      while (!pending.empty() && pending.front().first <= now_ms) {
        ctrl.on_report(pending.front().second, 1, now_ms);
        pending.pop();
      }
      if (p.tuned) {
        const auto delta = ctrl.advance_frame(now_ms);
        result.max_step_us = std::max<std::int64_t>(result.max_step_us, llabs(delta));
        result.ever_tracked = result.ever_tracked || ctrl.state() == view_phase::state_e::track;
        grid_origin_us += static_cast<double>(delta);
        next_capture_us += static_cast<double>(delta);
      }
      const double capture_us = next_capture_us;
      if (capture_us > end_us) {
        break;
      }

      // 內容：取產生時刻不晚於擷取時刻的最新一張。
      const auto k = static_cast<long long>(std::floor(capture_us / t_host));
      if (k < 0) {
        next_capture_us = capture_us + i_true;
        continue;
      }
      const double content_us = static_cast<double>(k) * t_host;
      const double ready_us = capture_us + p.pipeline_us + jitter_dist(rng);
      double phase = std::fmod(ready_us, ts_viewer);
      if (phase < 0) {
        phase += ts_viewer;
      }
      double wait = ts_viewer - phase;
      if (wait >= ts_viewer) {
        wait -= ts_viewer;
      }
      result.frames.push_back({ready_us, wait, (ready_us + wait) - content_us});

      if (ready_us >= next_report_us) {
        std::vector<double> window;
        while (window_begin < result.frames.size() && result.frames[window_begin].ready_us <= next_report_us - 1e6) {
          ++window_begin;
        }
        for (std::size_t j = window_begin; j < result.frames.size(); ++j) {
          window.push_back(result.frames[j].wait_us);
        }
        report_t r;
        r.enabled = true;
        r.seq = ++seq;
        r.wait_p05_us = static_cast<std::uint32_t>(llround(quantile(window, 0.05)));
        r.wait_p50_us = static_cast<std::uint32_t>(llround(quantile(window, 0.5)));
        r.screen_period_us = static_cast<std::uint32_t>(llround(ts_viewer));
        r.stream_fps_x100 = static_cast<std::uint32_t>(llround(p.stream_fps * 100.0));
        r.samples = static_cast<std::uint16_t>(std::min<std::size_t>(window.size(), view_phase::kMaxSamples));
        // 回報延遲 1.5 秒才送達主機。
        pending.emplace(static_cast<std::int64_t>(next_report_us / 1000.0) + 1500, r);
        next_report_us += 1e6;
      }

      if (p.reanchor && capture_us >= next_reanchor_us) {
        // 節拍群組被清掉又重新定錨：這一張是回復張（照現在的位置取），之後對齊舊格子——
        // 錨點取舊格子上不早於現在的下一個點，下一張在那一點之後一個間隔。
        const auto aligned = view_phase::next_grid_point_us(std::llround(grid_origin_us), std::llround(i_true), std::llround(capture_us));
        grid_origin_us = static_cast<double>(aligned);
        next_capture_us = static_cast<double>(aligned) + i_true;
        ++result.reanchors;
        next_reanchor_us = capture_us + reanchor_dist(rng_re) * 1e6;
      } else {
        next_capture_us = capture_us + i_true;
      }
    }

    const auto window_stats = [&](double from_s, double to_s, double &median_wait_ms, double &mean_total_ms) {
      std::vector<double> waits;
      double total_sum = 0.0;
      for (const auto &f : result.frames) {
        if (f.ready_us >= from_s * 1e6 && f.ready_us < to_s * 1e6) {
          waits.push_back(f.wait_us);
          total_sum += f.total_us;
        }
      }
      median_wait_ms = quantile(waits, 0.5) / 1000.0;
      mean_total_ms = waits.empty() ? 0.0 : total_sum / static_cast<double>(waits.size()) / 1000.0;
    };
    window_stats(50.0, 60.0, result.median_wait_50_60_ms, result.mean_total_50_60_ms);
    window_stats(p.seconds - 10.0, p.seconds, result.median_wait_last10_ms, result.mean_total_last10_ms);
    double ignored_median = 0;
    window_stats(std::min(60.0, p.seconds), p.seconds, ignored_median, result.mean_total_60_end_ms);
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

TEST(ViewPhase, HostRatioGateTable) {
  EXPECT_FALSE(view_phase::host_ratio_allows(6000, 6000));    // 60 Hz 對 60 fps：不調
  EXPECT_FALSE(view_phase::host_ratio_allows(0, 6000));       // 拿不到更新率：不調
  EXPECT_FALSE(view_phase::host_ratio_allows(12000, 0));
  EXPECT_TRUE(view_phase::host_ratio_allows(12000, 6000));    // 120/60 = 2.0
  EXPECT_TRUE(view_phase::host_ratio_allows(14400, 6000));
  EXPECT_TRUE(view_phase::host_ratio_allows(24000, 6000));
  EXPECT_TRUE(view_phase::host_ratio_allows(10800, 6000));    // 恰好 1.8 倍：調
  EXPECT_FALSE(view_phase::host_ratio_allows(10700, 6000));   // 1.783 倍：不調
  EXPECT_TRUE(view_phase::host_ratio_allows(5994, 3330));     // 59.94 對 33.30，恰好 1.8 倍
}

TEST(ViewPhase, NextGridPointAlignsToOldGrid) {
  // 格子：1000 + k×16667。結果必須是舊格子上的點、不早於 now，而且是第一個這樣的點。
  EXPECT_EQ(view_phase::next_grid_point_us(1000, 16667, 1000), 1000);
  EXPECT_EQ(view_phase::next_grid_point_us(1000, 16667, 500), 1000);          // now 在原點之前：原點
  EXPECT_EQ(view_phase::next_grid_point_us(1000, 16667, 1001), 1000 + 16667);
  EXPECT_EQ(view_phase::next_grid_point_us(1000, 16667, 1000 + 16667), 1000 + 16667);
  EXPECT_EQ(view_phase::next_grid_point_us(1000, 16667, 1000 + 16667 + 1), 1000 + 2 * 16667);
  // 隔很久重新定錨：還是落回同一條格子（相位不變）。
  const auto far = view_phase::next_grid_point_us(1000, 16667, 1000 + 1234567);
  EXPECT_EQ((far - 1000) % 16667, 0);
  EXPECT_GE(far, 1000 + 1234567);
  EXPECT_LT(far - 16667, 1000 + 1234567);
  // 間隔不合法就回 now（呼叫端退回原行為）。
  EXPECT_EQ(view_phase::next_grid_point_us(1000, 0, 7777), 7777);
  EXPECT_EQ(view_phase::next_grid_point_us(1000, -5, 7777), 7777);
}

TEST(ViewPhase, WrapReportMovesOriginEarlier) {
  auto c = make_ctrl();
  // p05 16 ms（接近一整格）→ 這張要把原點往前移（負 delta）才對。
  ASSERT_TRUE(c.on_report(make_report(1, 16000, 16200), 1, 1000));
  EXPECT_EQ(c.state(), view_phase::state_e::track);
  EXPECT_LT(c.pending_us(), 0);
  std::int64_t sum = 0;
  advance_frames(c, 60, 1000, &sum);
  EXPECT_LT(sum, 0);
  EXPECT_EQ(c.pending_us(), 0);
}

TEST(ViewPhase, DeltaStepIsLimitedTo100UsPerFrame) {
  auto c = make_ctrl();
  // 等待 8 ms、目標 2.5 ms，誤差 5.5 ms，第一步積分 0.2×5.5 ms＝1.1 ms 進 pending。
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  EXPECT_EQ(c.pending_us(), 1100);
  std::int64_t sum = 0;
  for (int i = 0; i < 11; ++i) {
    const auto step = c.advance_frame(1000 + i);
    EXPECT_LE(llabs(step), 100);
    sum += step;
  }
  EXPECT_EQ(sum, 1100);
  EXPECT_EQ(c.pending_us(), 0);
}

TEST(ViewPhase, CumulativeOriginMovesPastHalfPeriodWithoutWrapping) {
  // 持續同方向的誤差：累計移量要能超過半格（16667/2），而且方向不能因為繞回而翻面——
  // 這是第二輪刪掉「絕對微調繞半格」之後的核心差別。
  auto c = make_ctrl();
  std::int64_t cumulative = 0;
  for (std::uint32_t seq = 1; seq <= 10; ++seq) {
    ASSERT_TRUE(c.on_report(make_report(seq, 8000, 8200), 1, 1000 * static_cast<std::int64_t>(seq)));
    EXPECT_EQ(c.state(), view_phase::state_e::track);
    for (int i = 0; i < 60; ++i) {
      const auto step = c.advance_frame(1000 * static_cast<std::int64_t>(seq));
      EXPECT_GE(step, 0) << "累計量不准繞回半格翻方向 (seq=" << seq << ')';
      cumulative += step;
    }
    EXPECT_EQ(c.pending_us(), 0);
  }
  EXPECT_GT(cumulative, 16667 / 2);
  EXPECT_EQ(cumulative, 11000);
}

TEST(ViewPhase, DisabledFreezesPhaseInsteadOfReturningToZero) {
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  std::int64_t moved = 0;
  advance_frames(c, 5, 1000, &moved);  // 已移 500 µs，pending 還剩 600
  ASSERT_EQ(moved, 500);
  ASSERT_EQ(c.pending_us(), 600);

  // 觀看端送停用：pending 丟棄、從此 delta 恆 0——原點停在現在的位置，不往回走。
  ASSERT_TRUE(c.on_report(make_report(2, 0, 0, 16667, 6000, false, 0), 1, 2000));
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  EXPECT_EQ(c.inactive_reason(), view_phase::inactive_e::disabled);
  EXPECT_EQ(c.pending_us(), 0);
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(c.advance_frame(2000 + i), 0);
  }
}

TEST(ViewPhase, StaleFreezesPhase) {
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  advance_frames(c, 20, 1000);
  ASSERT_EQ(c.pending_us(), 0);
  // 停報超過 5 秒：停住（delta 0），不是慢慢收回某個原點。
  EXPECT_EQ(c.advance_frame(1000 + 5001), 0);
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  EXPECT_EQ(c.inactive_reason(), view_phase::inactive_e::stale);
  EXPECT_EQ(c.advance_frame(1000 + 6000), 0);
}

TEST(ViewPhase, HostGateBlocksAcquireAndStopsTracking) {
  // 主機 60 Hz 對 60 fps：連接都不接，delta 恆 0。
  auto low = make_ctrl(6000);
  ASSERT_TRUE(low.on_report(make_report(1, 8000, 8200), 1, 1000));
  EXPECT_EQ(low.state(), view_phase::state_e::idle);
  EXPECT_EQ(low.inactive_reason(), view_phase::inactive_e::host_refresh_low);
  EXPECT_EQ(low.pending_us(), 0);
  EXPECT_EQ(low.advance_frame(1000), 0);

  // 拿不到更新率：同樣不接。
  auto unknown = make_ctrl(0);
  ASSERT_TRUE(unknown.on_report(make_report(1, 8000, 8200), 1, 1000));
  EXPECT_EQ(unknown.state(), view_phase::state_e::idle);
  EXPECT_EQ(unknown.inactive_reason(), view_phase::inactive_e::host_refresh_unknown);

  // 追蹤中主機更新率掉到不夠（換模式）：這一張就停住，pending 丟棄。
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  ASSERT_EQ(c.state(), view_phase::state_e::track);
  ASSERT_GT(c.pending_us(), 0);
  c.set_host_refresh_x100(6000);
  EXPECT_EQ(c.advance_frame(1500), 0);
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  EXPECT_EQ(c.inactive_reason(), view_phase::inactive_e::host_refresh_low);
  EXPECT_EQ(c.pending_us(), 0);
}

TEST(ViewPhase, InsufficientSamplesHoldPhaseWithoutExiting) {
  // 沒接上前樣本不足：維持 idle。
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(1, 12000, 12200, 16667, 6000, true, 5), 1, 1000));
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  EXPECT_EQ(c.inactive_reason(), view_phase::inactive_e::insufficient_samples);
  EXPECT_EQ(c.pending_us(), 0);

  // 接上後樣本不足（靜態桌面）：維持 track、不積分、不停用，也不算抖動。
  ASSERT_TRUE(c.on_report(make_report(2, 8000, 8200), 1, 2000));
  ASSERT_EQ(c.state(), view_phase::state_e::track);
  advance_frames(c, 20, 2000);
  ASSERT_EQ(c.pending_us(), 0);
  ASSERT_TRUE(c.on_report(make_report(3, 14000, 14200, 16667, 6000, true, 5), 1, 3000));
  EXPECT_EQ(c.state(), view_phase::state_e::track);
  EXPECT_EQ(c.inactive_reason(), view_phase::inactive_e::none);
  EXPECT_EQ(c.pending_us(), 0);
}

TEST(ViewPhase, LargeSpreadHoldsWithoutExiting) {
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  advance_frames(c, 20, 1000);
  ASSERT_EQ(c.pending_us(), 0);
  // 等待值散開（p50−p05＝8 ms）：這一則不積分，但不退出 track（不反覆進出）。
  ASSERT_TRUE(c.on_report(make_report(2, 4000, 12000), 1, 2000));
  EXPECT_EQ(c.state(), view_phase::state_e::track);
  EXPECT_EQ(c.pending_us(), 0);
  // 下一則恢復正常就照常積分（時間拉開到 4000，避開量測窗口污染的跳過區間）。
  ASSERT_TRUE(c.on_report(make_report(3, 8000, 8200), 1, 4000));
  EXPECT_EQ(c.pending_us(), 1100);
}

TEST(ViewPhase, DuplicateAndStaleSeqAreIgnored) {
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(5, 8000, 8200), 1, 1000));
  const auto pending = c.pending_us();
  EXPECT_FALSE(c.on_report(make_report(5, 12000, 12200), 1, 2000));  // 同序號重送
  EXPECT_FALSE(c.on_report(make_report(4, 12000, 12200), 1, 2000));  // 倒退
  EXPECT_EQ(c.pending_us(), pending);
  EXPECT_TRUE(c.on_report(make_report(6, 8000, 8200), 1, 2000));
}

TEST(ViewPhase, FpsOrScreenChangeResetsCleanThenReacquires) {
  const struct {
    report_t changed;
    std::int64_t expect_pending_after_reacquire;
  } cases[] = {
    {make_report(2, 8000, 8200, 16667, 3000), 1100},  // 串流 60→30 fps
    {make_report(2, 6000, 6200, 8333, 6000), 783},    // 螢幕週期 16667→8333（目標 2083，誤差 3917×0.2）
  };
  for (const auto &test_case : cases) {
    auto c = make_ctrl();
    ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
    advance_frames(c, 5, 1000);
    ASSERT_EQ(c.pending_us(), 600);
    // 參數變了：這一則不積分，pending 丟棄、idle。
    ASSERT_TRUE(c.on_report(test_case.changed, 1, 2000));
    EXPECT_EQ(c.state(), view_phase::state_e::idle);
    EXPECT_EQ(c.inactive_reason(), view_phase::inactive_e::param_changed);
    EXPECT_EQ(c.pending_us(), 0);
    EXPECT_EQ(c.advance_frame(2000), 0);
    // 新參數的下一則重新接上。
    auto again = test_case.changed;
    again.seq = 3;
    ASSERT_TRUE(c.on_report(again, 1, 3000));
    EXPECT_EQ(c.state(), view_phase::state_e::track);
    EXPECT_EQ(c.pending_us(), test_case.expect_pending_after_reacquire);
  }
}

TEST(ViewPhase, ResetClearsEverythingAndReacquires) {
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(7, 8000, 8200), 1, 1000));
  ASSERT_EQ(c.state(), view_phase::state_e::track);
  ASSERT_GT(c.pending_us(), 0);
  c.reset();
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  EXPECT_EQ(c.pending_us(), 0);
  EXPECT_EQ(c.advance_frame(1000), 0);
  // 序號從頭來（觀看端重建）也能直接接：reset 後沒有舊序號在擋。
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 2000));
  EXPECT_EQ(c.state(), view_phase::state_e::track);
  EXPECT_EQ(c.pending_us(), 1100);
}

TEST(ViewPhase, TwoViewersFreezeUntilOneRemains) {
  auto c = make_ctrl();
  ASSERT_TRUE(c.on_report(make_report(1, 8000, 8200), 1, 1000));
  advance_frames(c, 20, 1000);
  ASSERT_EQ(c.pending_us(), 0);

  // 第二個觀看端回報：判定多人，立刻停住（不移），不套用任何一邊。
  ASSERT_TRUE(c.on_report(make_report(1, 3000, 3200), 2, 2000));
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  EXPECT_EQ(c.inactive_reason(), view_phase::inactive_e::multi_viewer);
  EXPECT_EQ(c.advance_frame(2000), 0);

  // 兩邊還在交替回報時不重新接。
  ASSERT_TRUE(c.on_report(make_report(2, 8000, 8200), 1, 3000));
  ASSERT_TRUE(c.on_report(make_report(2, 3000, 3200), 2, 4000));
  EXPECT_EQ(c.state(), view_phase::state_e::idle);

  // 只剩來源 2 連續回報滿 5 秒才重新接（4000 起算：8000 還差一點，9000 到）。
  ASSERT_TRUE(c.on_report(make_report(3, 3000, 3200), 2, 5000));
  ASSERT_TRUE(c.on_report(make_report(4, 3000, 3200), 2, 8000));
  EXPECT_EQ(c.state(), view_phase::state_e::idle);
  ASSERT_TRUE(c.on_report(make_report(5, 3000, 3200), 2, 9000));
  EXPECT_EQ(c.state(), view_phase::state_e::track);
}

TEST(ViewPhaseSim, Host120_144_240BeatBaselineTotalLatency) {
  for (const double host_hz : {120.0, 144.0, 240.0}) {
    for (const double drift : {50.0, -50.0}) {
      sim_params_t p;
      p.host_hz = host_hz;
      p.drift_ppm = drift;
      p.start_phase_us = 0.5 * (1e6 / host_hz);  // 擷取相位在主機格線中間（基線內容年齡中間值）
      p.seconds = 420.0;  // 總延遲用 60 秒後近一個完整漂移週期（50 ppm 約 333 秒）的平均比，避免抽到好相位
      p.seed = 7000 + static_cast<std::uint64_t>(host_hz) * 10 + static_cast<std::uint64_t>(drift > 0 ? 1 : 2);
      const auto tuned = run_sim(p);
      auto base_p = p;
      base_p.tuned = false;
      const auto baseline = run_sim(base_p);
      std::printf("[VIEW-PHASE-SIM] host=%.0fHz drift=%.0fppm tunedMean60End=%.3fms baselineMean60End=%.3fms tunedMeanLast10=%.3fms baselineMeanLast10=%.3fms tunedMedianWaitLast10=%.3fms\n",
                  host_hz, drift, tuned.mean_total_60_end_ms, baseline.mean_total_60_end_ms,
                  tuned.mean_total_last10_ms, baseline.mean_total_last10_ms, tuned.median_wait_last10_ms);
      SCOPED_TRACE(testing::Message() << "host=" << host_hz << "Hz drift=" << drift << "ppm");
      EXPECT_TRUE(tuned.ever_tracked);
      EXPECT_LT(tuned.median_wait_last10_ms, 5.0) << "60 秒內要收斂";
      EXPECT_LT(tuned.mean_total_60_end_ms + 1.0, baseline.mean_total_60_end_ms) << "內容產生→觀看端垂直同步的總延遲（整週期平均）要比不調低至少 1 ms";
      EXPECT_LE(tuned.max_step_us, 100);
    }
  }
}

TEST(ViewPhaseSim, Host60NeverTracksAndMatchesBaselineExactly) {
  sim_params_t p;
  p.host_hz = 60.0;
  p.drift_ppm = 50.0;
  p.start_phase_us = 0.5 * (1e6 / 60.0);
  p.seed = 6060;
  const auto tuned = run_sim(p);
  auto base_p = p;
  base_p.tuned = false;
  const auto baseline = run_sim(base_p);
  std::printf("[VIEW-PHASE-SIM] host=60Hz tunedMeanLast10=%.3fms baselineMeanLast10=%.3fms everTracked=%d\n",
              tuned.mean_total_last10_ms, baseline.mean_total_last10_ms, tuned.ever_tracked ? 1 : 0);
  EXPECT_FALSE(tuned.ever_tracked) << "主機 60 Hz 對 60 fps 不准啟用";
  EXPECT_EQ(tuned.max_step_us, 0);
  // delta 恆 0 → 每張的時刻、等待與總延遲跟沒調逐項相同。
  EXPECT_NEAR(tuned.mean_total_last10_ms, baseline.mean_total_last10_ms, 1e-9);
  EXPECT_NEAR(tuned.median_wait_last10_ms, baseline.median_wait_last10_ms, 1e-9);
  ASSERT_EQ(tuned.frames.size(), baseline.frames.size());
  for (std::size_t i = 0; i < tuned.frames.size(); ++i) {
    ASSERT_DOUBLE_EQ(tuned.frames[i].total_us, baseline.frames[i].total_us);
  }
}

TEST(ViewPhaseSim, TwentyMinutesNoFullCircleRotationInAnyFiveSeconds) {
  const double ts_viewer = 1e6 / 60.0;
  for (const double drift : {50.0, -50.0}) {
    sim_params_t p;
    p.host_hz = 120.0;
    p.drift_ppm = drift;
    p.seconds = 1200.0;  // 20 分鐘
    p.start_phase_us = 0.5 * (1e6 / 120.0);
    p.seed = drift > 0 ? 20260 : 20261;
    const auto r = run_sim(p);
    SCOPED_TRACE(testing::Message() << "drift=" << drift << "ppm");
    EXPECT_TRUE(r.ever_tracked);
    EXPECT_LT(r.median_wait_last10_ms, 5.0);
    EXPECT_LE(r.max_step_us, 100);
    // 收斂之後（60 秒起）任一 5 秒窗口內等待的散開不可接近整圈（< 3/4 週期）。
    double worst_range = 0.0;
    double worst_at_s = 0.0;
    for (std::size_t i = 0; i < r.frames.size(); ++i) {
      if (r.frames[i].ready_us < 60e6) {
        continue;
      }
      double lo = r.frames[i].wait_us;
      double hi = lo;
      for (std::size_t j = i + 1; j < r.frames.size() && r.frames[j].ready_us < r.frames[i].ready_us + 5e6; ++j) {
        lo = std::min(lo, r.frames[j].wait_us);
        hi = std::max(hi, r.frames[j].wait_us);
      }
      if (hi - lo > worst_range) {
        worst_range = hi - lo;
        worst_at_s = r.frames[i].ready_us / 1e6;
      }
    }
    std::printf("[VIEW-PHASE-SIM] 20min drift=%.0fppm worst5sWaitRange=%.3fms at=%.1fs\n", drift, worst_range / 1000.0, worst_at_s);
    EXPECT_LT(worst_range, 0.75 * ts_viewer) << "任一 5 秒內等待不可整圈轉動（窗口起點 " << worst_at_s << "s）";
  }
}

TEST(ViewPhaseSim, RandomReanchorTwicePerSecondStillConverges) {
  for (const double drift : {50.0, -50.0}) {
    sim_params_t p;
    p.host_hz = 120.0;
    p.drift_ppm = drift;
    p.start_phase_us = 0.5 * (1e6 / 120.0);
    p.seconds = 420.0;
    p.reanchor = true;  // 對齊舊格子的重新定錨，平均每秒 2 次
    p.seed = drift > 0 ? 4242 : 4243;
    const auto tuned = run_sim(p);
    auto base_p = p;
    base_p.tuned = false;
    base_p.reanchor = false;
    const auto baseline = run_sim(base_p);
    std::printf("[VIEW-PHASE-SIM] reanchor drift=%.0fppm reanchors=%d tunedMean60End=%.3fms baselineMean60End=%.3fms tunedMedianWaitLast10=%.3fms\n",
                drift, tuned.reanchors, tuned.mean_total_60_end_ms, baseline.mean_total_60_end_ms, tuned.median_wait_last10_ms);
    SCOPED_TRACE(testing::Message() << "drift=" << drift << "ppm");
    EXPECT_GT(tuned.reanchors, 700) << "平均每秒 2 次重新定錨（420 秒約 840 次）";
    EXPECT_TRUE(tuned.ever_tracked);
    EXPECT_LT(tuned.median_wait_last10_ms, 5.0) << "有重新定錨也要收斂";
    EXPECT_LT(tuned.mean_total_60_end_ms + 1.0, baseline.mean_total_60_end_ms);
    EXPECT_LE(tuned.max_step_us, 100);
  }
}
