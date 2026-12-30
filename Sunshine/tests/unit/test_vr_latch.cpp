/**
 * @file tests/unit/test_vr_latch.cpp
 * @brief VipleStream 2.0 §VR（M4a R3）：LATCH 頻率鎖控制器與 HAPTIC／CLIENT_TIMING TLV 打包。
 */
#include "../tests_common.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <random>
#include <utility>
#include <vector>
#include <src/vr/vr_latch.h>
#include <src/vr/vr_session.h>

using vr::latch::controller_t;

namespace {
  constexpr uint32_t kPeriod90 = 11'111'111;  // 90 Hz
  constexpr uint32_t kPeriod120 = 8'333'333;  // 120 Hz
  constexpr int64_t kStepNs = 100'000'000;  // LATCH 10 Hz

  // §VR-LATCH-V2：每則都是新幀（frameId 遞增）
  vr::latch::result_t feed_v2(controller_t &c, int32_t slack_us, int n, int64_t &now, uint32_t &frame_id, uint32_t period_ns = kPeriod90) {
    vr::latch::result_t r;
    for (int i = 0; i < n; ++i) {
      now += kStepNs;
      r = c.on_latch(slack_us, period_ns, now, ++frame_id);
    }
    return r;
  }

  struct loop_result_t {
    uint64_t slips_after_settle = 0;  ///< 控制器量到的相位滑移（穩態）
    uint64_t repeats_after_settle = 0;  ///< latch 時沒有新幀（重複幀）
    uint64_t skips_after_settle = 0;  ///< 一個 latch 之間到了兩張以上，舊的被跳過
    int max_abs_ppm_after_settle = 0;
    double mean_slack_after_settle_us = 0;
    double final_err_us = 0;
    vr::latch::result_t last;  ///< 最後一則 LATCH 的結果
    std::vector<std::pair<double, double>> phase_err;  ///< （latch 時刻 s，真正的相位誤差 µs）：不含抖動的到達時刻對目標，取最短路徑
    std::vector<std::pair<double, vr::latch::result_t>> steps;  ///< （時刻 s，結果）：每一次 burst
  };

  /// 閉迴路模型的額外事件
  struct loop_opts_t {
    double shift_at_s = -1;  ///< 這個時刻起送出的幀，到達時刻一律多 shift_us（host 管線變長）；< 0＝沒有
    double shift_us = 0;  ///< 只支援 ≥ 0
    double freeze_at_s = -1;  ///< 這個時刻起 freeze_s 秒內送出的幀到不了 client（影像停住；LATCH 照送同一個 frameId）；< 0＝沒有
    double freeze_s = 0;
    bool trace = false;  ///< 記下每一個 latch 的真正相位誤差（loop_result_t::phase_err）
    double trace_target_us = 0;  ///< trace 用的目標 slack
  };

  /// 折到 [−period/2, period/2)
  double wrap_half(double x, double period) {
    x = std::fmod(x + period / 2, period);
    if (x < 0) {
      x += period;
    }
    return x - period / 2;
  }

  /**
   * @brief §VR-LATCH-V2 閉迴路模型（temp/launchertest/analysis/latch_sim.py 的決定性簡化版）：
   *        client 每 T latch 一次，取最新已就緒、還沒顯示過的幀；server 幀間隔 T×(1+(drift+ppm)·1e-6)，
   *        就緒時間＝送出＋30 ms 管線延遲＋±jitter（LCG，決定性），解碼器依序輸出（就緒時間單調）；
   *        client 每 100 ms 送最後一張新幀的 slack 與 frameId，ppm 經 20 ms 才在 server 生效。
   *        結果帶 burst 時，burst_ppm 同樣經 20 ms 生效、burst_us 之後改回基準（bridge 的做法）；
   *        opts 可以加一次到達時刻的平移，或一段影像停住的時間（幀到不了 client，LATCH 照送同一個 frameId）。
   *        沒有 burst、沒有平移、沒有停住時的數值與原本完全相同。
   */
  loop_result_t run_loop(controller_t &c, uint32_t period_ns, double drift_ppm, double init_phase_us, double jitter_us, double seconds, double settle_s, const loop_opts_t &opts = {}) {
    const double T = (double) period_ns;
    const double D = 30e6;
    const double J = jitter_us * 1000.0;
    // 種子的算式可能是負值（drift −60、相位小於約 980 µs 時是 −6860 起跳）：負的 double 直接轉 uint32_t 是未定義行為，
    // 先轉 int64_t 再取低 32 位元才有定義。x86-64 上兩種寫法得到的值相同（回繞），既有測試的抖動序列不變。
    uint32_t lcg = 0x9e3779b9u ^ (uint32_t) (int64_t) (init_phase_us * 7.0 + drift_ppm * 131.0 + 1000.0);
    auto uniform = [&lcg]() {
      lcg = lcg * 1664525u + 1013904223u;
      return (double) (lcg >> 8) / 16777216.0;  // [0, 1)
    };

    std::deque<std::pair<double, int32_t>> pending;  // (生效時間, ppm)
    std::deque<std::pair<double, uint32_t>> ready;  // (就緒時間, frameId)，還沒 latch 的
    std::deque<double> ready_nominal;  // 與 ready 一一對應：不含抖動的就緒時間
    int32_t applied = 0;
    double next_send = init_phase_us * 1000.0;
    double last_ready = -1e18;
    uint32_t next_id = 1;
    uint32_t latched_id = 0;
    bool have_slack = false;
    int32_t slack_us = 0;
    double next_latch_send = 0;
    vr::latch::result_t last;
    uint64_t slips_at_settle = 0;
    bool settled = false;
    double slack_sum = 0;
    uint64_t slack_n = 0;
    loop_result_t out;

    const auto latches = (int64_t) (seconds * 1e9 / T);
    for (int64_t k = 1; k < latches; ++k) {
      const double L = (double) k * T;
      const bool in_steady = L >= settle_s * 1e9;
      if (in_steady && !settled) {
        settled = true;
        slips_at_settle = last.slips;
      }
      // 產生可能在 L 之前就緒的幀
      while (next_send + D - J <= L) {
        while (!pending.empty() && pending.front().first <= next_send) {
          applied = pending.front().second;
          pending.pop_front();
        }
        // 影像停住的時段：host 的節拍照走，但這段時間送出的幀到不了 client（不發布、frameId 不前進）
        const bool frozen = opts.freeze_at_s >= 0 && next_send >= opts.freeze_at_s * 1e9 && next_send < (opts.freeze_at_s + opts.freeze_s) * 1e9;
        if (!frozen) {
          // 到達時刻的平移（沒有時 shift 是 0.0，nominal 與原本的 next_send + D 是同一個值）
          const double shift = opts.shift_at_s >= 0 && next_send >= opts.shift_at_s * 1e9 ? opts.shift_us * 1000.0 : 0.0;
          const double nominal = next_send + D + shift;
          double r = nominal + (uniform() * 2.0 - 1.0) * J;
          r = std::max(r, last_ready + 0.5e6);
          last_ready = r;
          ready.emplace_back(r, next_id++);
          ready_nominal.push_back(nominal);
        }
        next_send += T * (1.0 + (drift_ppm + applied) * 1e-6);
      }
      // latch：最新一張已就緒的幀；更舊的跳過
      int took = 0;
      double took_ready = 0;
      double took_nominal = 0;
      while (!ready.empty() && ready.front().first <= L) {
        took_ready = ready.front().first;
        latched_id = ready.front().second;
        took_nominal = ready_nominal.front();
        ready.pop_front();
        ready_nominal.pop_front();
        ++took;
      }
      if (took > 0) {
        slack_us = (int32_t) std::lround((L - took_ready) / 1000.0);
        have_slack = true;
        if (in_steady) {
          out.skips_after_settle += (uint64_t) (took - 1);
          slack_sum += slack_us;
          ++slack_n;
        }
        if (opts.trace) {
          out.phase_err.emplace_back(L / 1e9, wrap_half((L - took_nominal) / 1000.0 - opts.trace_target_us, T / 1000.0));
        }
      } else if (in_steady) {
        ++out.repeats_after_settle;
      }
      // 10 Hz LATCH
      if (have_slack && L >= next_latch_send) {
        next_latch_send = L + 100e6;
        last = c.on_latch(slack_us, period_ns, (int64_t) L, latched_id);
        if (last.update) {
          if (last.burst_us > 0) {
            // burst 起、burst 止兩筆（控制器在盲區內不會再更新，佇列維持時間順序）
            pending.emplace_back(L + 20e6, last.burst_ppm);
            pending.emplace_back(L + 20e6 + (double) last.burst_us * 1000.0, last.ppm);
            out.steps.emplace_back(L / 1e9, last);
          } else {
            pending.emplace_back(L + 20e6, last.ppm);
          }
          if (in_steady) {
            out.max_abs_ppm_after_settle = std::max(out.max_abs_ppm_after_settle, std::abs(last.ppm));
          }
        }
      }
    }
    out.slips_after_settle = last.slips - slips_at_settle;
    out.mean_slack_after_settle_us = slack_n ? slack_sum / (double) slack_n : 0;
    out.final_err_us = last.err_us;
    out.last = last;
    return out;
  }

  // ── 測試輔助 ──

  constexpr double kT120 = 8333.333;  // 120 Hz 的週期（µs）
  constexpr double kT90 = 11111.111;

  /// 取模後落在 0～T 的 slack（整數 µs），讓誤差（最短路徑）等於 err_us
  int32_t slack_for_err(double target_us, double err_us, double period_us) {
    double s = std::fmod(target_us + err_us, period_us);
    if (s < 0) {
      s += period_us;
    }
    return (int32_t) std::lround(s);
  }
}  // namespace

// ── §VR-LATCH-V2 ──────────────────────────────────────────────────────────

TEST(VrLatchTest, DefaultIsV2) {
  // 不呼叫 configure()：建構預設就是 v2 行為（目標 55%、重複 frameId 不當新量測）
  controller_t c;
  int64_t now = 0;
  uint32_t id = 0;
  auto r = feed_v2(c, 3000, 3, now, id);
  EXPECT_EQ(r.dropped, 0u);
  EXPECT_NEAR(r.target_us, 11111.1 * 0.55, 0.5);
  now += kStepNs;
  r = c.on_latch(3000, kPeriod90, now, id);  // 重送同一張
  EXPECT_EQ(r.dropped, 1u);
}

TEST(VrLatchTest, V2ConfigureClampsAndSurvivesReset) {
  controller_t c;
  c.configure(10, kPeriod90);  // 低於 25% → 25%
  EXPECT_NEAR(c.target_v2_us(), 11111.1 * 0.25, 0.5);
  c.configure(80, kPeriod90);  // v2 改用環狀中位數後上限由 50% 放寬到 65%，高於 65% 夾到 65%
  EXPECT_NEAR(c.target_v2_us(), 11111.1 * 0.65, 0.5);
  c.configure(40, kPeriod90);
  EXPECT_NEAR(c.target_v2_us(), 4444.4, 0.5);
  c.reset();  // 設定不因 reset 消失
  EXPECT_NEAR(c.target_v2_us(), 4444.4, 0.5);
}

TEST(VrLatchTest, V2ModulusIsSmallerOfHostAndDisplayPeriod) {
  controller_t c;
  c.configure(40, kPeriod120);  // host 120 Hz、client 顯示 90 Hz
  int64_t now = 0;
  uint32_t id = 0;
  feed_v2(c, 3000, 1, now, id, kPeriod90);
  EXPECT_NEAR(c.modulus_us(), 8333.3, 0.5);
  EXPECT_NEAR(c.target_v2_us(), 3333.3, 0.5);

  controller_t d;
  d.configure(40, 0);  // host 週期未知 → 用顯示週期
  feed_v2(d, 3000, 1, now, id, kPeriod90);
  EXPECT_NEAR(d.modulus_us(), 11111.1, 0.5);
}

TEST(VrLatchTest, V2RepeatedFrameIdIsNotANewMeasurement) {
  // client 沒有新幀時每 100 ms 重送同一個 frameId：只算一次
  controller_t c;
  c.configure(40, kPeriod90);
  int64_t now = 0;
  vr::latch::result_t r;
  for (int i = 0; i < 10; ++i) {
    now += kStepNs;
    r = c.on_latch(8000, kPeriod90, now, 5);
  }
  EXPECT_EQ(c.latch_count(), 1u);
  EXPECT_EQ(r.dropped, 9u);
}

TEST(VrLatchTest, V2OutlierDropped) {
  controller_t c;
  c.configure(40, kPeriod90);
  int64_t now = 0;
  uint32_t id = 0;
  auto r = feed_v2(c, 20'000, 1, now, id);  // > 1.5 個週期（16.7 ms）
  EXPECT_EQ(c.latch_count(), 0u);
  EXPECT_EQ(r.dropped, 1u);
  EXPECT_EQ(r.ppm, 0);
  r = feed_v2(c, -20'000, 1, now, id);
  EXPECT_EQ(c.latch_count(), 0u);
  EXPECT_EQ(r.dropped, 2u);
}

TEST(VrLatchTest, V2LateFrameMeasuredModuloPeriodSpeedsUp) {
  // 晚到 500 µs 的幀被下一個 latch 接走，client 量成 T−500：當成「很早到」會放慢（方向錯），
  // 取模折返成「晚到」而加快。
  const int32_t wrapped = 11111 - 500;
  int64_t now = 0;

  controller_t v;
  v.configure(40, kPeriod90);
  now = 0;
  uint32_t id = 0;
  auto rv = feed_v2(v, wrapped, 30, now, id);
  EXPECT_LT(rv.ppm, 0);
  EXPECT_LT(rv.err_us, -4000.0);  // −500 − 4444
}

TEST(VrLatchTest, V2EarlyAndLateDirections) {
  controller_t c;
  c.configure(40, kPeriod90);
  int64_t now = 0;
  uint32_t id = 0;
  auto r = feed_v2(c, 8000, 30, now, id);  // e = +3556（< T/2，不折返）→ 太早到 → 放慢
  EXPECT_GT(r.ppm, 0);
  controller_t d;
  d.configure(40, kPeriod90);
  now = 0;
  r = feed_v2(d, 1000, 30, now, id);  // e = −3444 → 太晚 → 加快
  EXPECT_LT(r.ppm, 0);
  controller_t e;
  e.configure(40, kPeriod90);
  now = 0;
  r = feed_v2(e, 4444, 50, now, id);  // 在目標上
  EXPECT_LE(std::abs(r.ppm), 1);
}

TEST(VrLatchTest, V2AntiWindupWhileSaturated) {
  // 誤差 +5000 µs：比例項 600 ppm 早就飽和 → 積分不累加；誤差消失後 ppm 立刻回到 0 附近。
  controller_t c;
  c.configure(40, kPeriod90);
  int64_t now = 0;
  uint32_t id = 0;
  auto r = feed_v2(c, 4444 + 5000, 600, now, id);  // 60 s
  EXPECT_EQ(r.ppm, vr::latch::VR_LATCH_PPM_MAX);
  EXPECT_NEAR(r.integral_ppm, 0.0, 1e-9);
  r = feed_v2(c, 4444, 30, now, id);  // 3 s 回到目標
  // 剩下的是 EMA 退出飽和後那段誤差面積的正常積分（約 0.008×0.1×Σema ≈ 6.5 ppm）
  EXPECT_LE(std::abs(r.ppm), 10);

}

TEST(VrLatchTest, V2RefreshRateChangeRestarts) {
  controller_t c;
  c.configure(40, kPeriod90);
  int64_t now = 0;
  uint32_t id = 0;
  auto r = feed_v2(c, 4444 + 1000, 100, now, id);  // 10 s：積分累積
  ASSERT_GT(r.integral_ppm, 5.0);
  r = feed_v2(c, 3333, 1, now, id, kPeriod120);  // 單筆跳動不重置
  EXPECT_FALSE(r.period_reset);
  EXPECT_GT(r.integral_ppm, 5.0);
  r = feed_v2(c, 3333, 4, now, id, kPeriod120);  // 連續 5 筆確認換 120 Hz（模數變 8.33 ms），剛好在新目標上
  EXPECT_TRUE(r.period_reset);
  EXPECT_NEAR(r.integral_ppm, 0.0, 0.01);  // 重來後只有這一筆的積分
  EXPECT_NEAR(r.err_us, 0.0, 1.0);
  EXPECT_NEAR(r.target_us, 3333.3, 0.5);
}

TEST(VrLatchTest, V2SlipCounting) {
  controller_t c;
  c.configure(40, kPeriod90);
  int64_t now = 0;
  uint32_t id = 0;
  feed_v2(c, 500, 5, now, id);
  auto r = feed_v2(c, 10'800, 1, now, id);  // 相位越過 latch 邊緣：跳近一個週期
  EXPECT_EQ(r.slips, 1u);
  r = feed_v2(c, 9000, 1, now, id);  // 小跳動不算
  EXPECT_EQ(r.slips, 1u);
}

TEST(VrLatchTest, V2ClosedLoopLocksFromAnyPhase90Hz) {
  // 25 組初始相位 × 三種時鐘漂移，±600 µs 到達抖動：120 s 之後不得滑移、不得重複幀、ppm 不得頂到上限，
  // 平均 slack 在目標 ±500 µs 內。
  for (const double drift : {-60.0, 0.0, 60.0}) {
    for (int i = 0; i < 25; ++i) {
      controller_t c;
      c.configure(40, kPeriod90);
      const double phase = 11111.1 * i / 25.0;
      const auto res = run_loop(c, kPeriod90, drift, phase, 600.0, 300.0, 120.0);
      SCOPED_TRACE(testing::Message() << "drift=" << drift << " phase=" << phase);
      EXPECT_EQ(res.slips_after_settle, 0u);
      EXPECT_EQ(res.repeats_after_settle, 0u);
      EXPECT_EQ(res.skips_after_settle, 0u);
      EXPECT_LT(res.max_abs_ppm_after_settle, vr::latch::VR_LATCH_PPM_MAX);
      EXPECT_NEAR(res.mean_slack_after_settle_us, 4444.4, 500.0);
    }
  }
}

TEST(VrLatchTest, V2ClosedLoopLocksFromAnyPhase120Hz) {
  for (const double drift : {-60.0, 60.0}) {
    for (int i = 0; i < 25; ++i) {
      controller_t c;
      c.configure(40, kPeriod120);
      const double phase = 8333.3 * i / 25.0;
      const auto res = run_loop(c, kPeriod120, drift, phase, 600.0, 300.0, 120.0);
      SCOPED_TRACE(testing::Message() << "drift=" << drift << " phase=" << phase);
      EXPECT_EQ(res.slips_after_settle, 0u);
      EXPECT_EQ(res.repeats_after_settle, 0u);
      EXPECT_LT(res.max_abs_ppm_after_settle, vr::latch::VR_LATCH_PPM_MAX);
      EXPECT_NEAR(res.mean_slack_after_settle_us, 3333.3, 500.0);
    }
  }
}

// ── 環狀中位數 ──────────────────────────────────────────────────────────

TEST(VrLatchTest, CircMedianIgnoresWrapAndNearMiss) {
  // 5 筆在目標上，加一筆晚到被下一個 latch 接走的（T−500）與一筆剛好趕上的（300 µs）：中位數不動
  const double target = kT120 * 0.4;
  const double xs[] = {target, target, target, kT120 - 500.0, target, 300.0, target};
  auto cs = vr::latch::circ_median(xs, 7, kT120);
  EXPECT_NEAR(cs.center_us, target, 1e-6);
  EXPECT_NEAR(cs.mad_us, 0.0, 1e-6);

  // 樣本落在 0／T 邊緣兩側：線性的中位數會是 100，環狀的在邊緣上
  const double edge[] = {kT120 - 100.0, 50.0, kT120 - 50.0, 100.0, 0.0};
  cs = vr::latch::circ_median(edge, 5, kT120);
  EXPECT_LT(std::min(cs.center_us, kT120 - cs.center_us), 1.0);
  EXPECT_NEAR(cs.mad_us, 50.0, 1e-6);

  // 偶數筆：中間兩筆的平均
  const double even[] = {1000.0, 1200.0, 1400.0, 1600.0};
  cs = vr::latch::circ_median(even, 4, kT120);
  EXPECT_NEAR(cs.center_us, 1300.0, 1e-6);
  EXPECT_EQ(vr::latch::circ_median(nullptr, 0, kT120).center_us, 0.0);
}

TEST(VrLatchTest, V2RecoversWithLargeClockDifference144Hz) {
  // 兩台機器的時鐘差 130 ppm（石英振盪器規格內的壞情況；實測的兩台主機只有 1～16 ppm），鎖住之後到達時刻一次平移 2.5 ms（載入、卡頓之後的情形）。
  // 以前輸出整個夾在 ±200：抵掉時鐘差之後，同一個方向只剩 70 ppm（每秒 0.07 ms）能追
  constexpr uint32_t period = 6'944'444;
  constexpr double T = 6944.444;
  for (const double drift : {-130.0, 130.0}) {
    for (const double shift : {1500.0, 2500.0}) {  // 晚到：要把週期縮短才追得回來，drift 為正時方向和抵掉時鐘差相同
      controller_t c;
      c.configure(40, period);
      loop_opts_t o;
      o.shift_at_s = 150;
      o.shift_us = shift;
      o.trace = true;
      o.trace_target_us = T * 0.4;
      const auto res = run_loop(c, period, drift, T * 0.6, 300.0, 240.0, 120.0, o);
      double back_s = -1;  // 最後一次離開 ±700 µs 的時刻，距平移幾秒
      for (const auto &[at, e] : res.phase_err) {
        if (at >= 151 && std::abs(e) > 700.0) {
          back_s = at - 150;
        }
      }
      SCOPED_TRACE(testing::Message() << "drift=" << drift << " shift=" << shift << " back=" << back_s);
      EXPECT_LT(back_s, 18.0);
      EXPECT_LE(res.max_abs_ppm_after_settle, vr::latch::VR_LATCH_PPM_TOTAL_MAX);
    }
  }
}

// ── session_state_t 的 LATCH 介面（stream.cpp 只經由這一層使用控制器）──────────────────

namespace {
  VIPLE_VR_TLV_LATCH make_latch(uint32_t frame_id, int32_t slack_us, uint32_t period_ns = kPeriod120) {
    VIPLE_VR_TLV_LATCH l {};
    l.frameId = frame_id;
    l.slackUs = slack_us;
    l.displayPeriodNs = period_ns;
    return l;
  }
}  // namespace

TEST(VrLatchTest, SessionLatchV2DefaultAndOptions) {
  // 沒有 configure_latch：控制器預設就是 v2 行為（快照不帶 burst）
  vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
  auto snap = st.latch_snapshot();
  EXPECT_EQ(snap.burst_us, 0u);

  // 帶不帶 options 都一樣：每一則的結果與另一個沒帶 options 的 session 相同
  vr::latch::options_t opt;
  opt.acquire = true;
  vr::session_state_t a {vr::negotiated_t {}, nullptr, 0};
  vr::session_state_t b {vr::negotiated_t {}, nullptr, 0};
  a.configure_latch(40, kPeriod120);
  b.configure_latch(40, kPeriod120, opt);
  int64_t now = 10'000'000'000;
  uint32_t id = 1000;
  for (int i = 0; i < 700; ++i) {
    now += kStepNs;
    id += 12;
    const int32_t slack = 3333 + (i % 7) * 150;
    const auto ra = a.on_latch(make_latch(id, slack), now);
    const auto rb = b.on_latch(make_latch(id, slack), now);
    ASSERT_EQ(ra.update, rb.update);
    ASSERT_EQ(ra.ppm, rb.ppm);
    ASSERT_DOUBLE_EQ(ra.integral_ppm, rb.integral_ppm);
    ASSERT_EQ(rb.burst_us, 0u);
  }
  const auto ia = a.latch_idle(now + 3'000'000'000);
  const auto ib = b.latch_idle(now + 3'000'000'000);
  EXPECT_TRUE(ib.update);  // idle 照舊：2 s 之後開始衰減
  EXPECT_EQ(ia.ppm, ib.ppm);
}

TEST(VrLatchTest, TlvLayouts) {
  EXPECT_EQ(sizeof(VIPLE_VR_TLV_LATCH), 16u);
  EXPECT_EQ(offsetof(VIPLE_VR_TLV_LATCH, hostFrame), (size_t) VIPLE_VR_TLV_LATCH_MIN);  // 舊 client 送到這裡為止
  // 跟 VipleVr.h 現在的版面一致（兩個結構後來各加了欄位；舊 client 送短的，host 依長度判斷）
  EXPECT_EQ(sizeof(VIPLE_VR_TLV_HAPTIC), 28u);
  EXPECT_EQ(sizeof(VIPLE_VR_TLV_CLIENT_TIMING), 44u);
}

TEST(VrLatchTest, HapticTlvRoundTrip) {
  VIPLE_VR_TLV_HAPTIC h {};
  h.device = VIPLE_VR_POSE_RIGHT;
  h.durationUs = 25000;
  h.frequencyHz = 160.0f;
  h.amplitude = 0.75f;
  h.eventId = 7;
  const auto tlv = vr::session_state_t::make_tlv(VIPLE_VR_S2C_HAPTIC, &h, sizeof(h));
  ASSERT_EQ(tlv.size(), 2u + sizeof(h));
  EXPECT_EQ(tlv[0], VIPLE_VR_S2C_HAPTIC);
  EXPECT_EQ(tlv[1], sizeof(h));
  VIPLE_VR_TLV_HAPTIC back {};
  std::memcpy(&back, tlv.data() + 2, sizeof(back));
  EXPECT_EQ(back.device, VIPLE_VR_POSE_RIGHT);
  EXPECT_EQ(back.durationUs, 25000u);
  EXPECT_FLOAT_EQ(back.frequencyHz, 160.0f);
  EXPECT_FLOAT_EQ(back.amplitude, 0.75f);
  EXPECT_EQ(back.eventId, 7u);
}

// ── §VR-FENCE-LATE：host 擷取端過載時的 hold 入口（on_hold／hold_latch）──────────────

TEST(VrLatchTest, HoldLeavesOnlyTheIntegralForV2) {
  // 過載期間（這裡 60 s）LATCH 照來、但走 on_hold——比例項拿掉、輸出只留積分（學到的時鐘差），
  // 積分一動也不動；和平常一樣每秒例行重送一次；每秒的 on_idle 不會把它當成「LATCH 停了」而每秒減半
  controller_t c;
  c.configure(40, kPeriod120);
  const double target = kT120 * 0.4;
  const auto slack = (int32_t) std::lround(target + 800.0);  // 誤差 +800 µs
  int64_t now = 0;
  uint32_t id = 0;
  vr::latch::result_t r;
  for (int i = 0; i < 50; ++i) {
    now += kStepNs;
    r = c.on_latch(slack, kPeriod120, now, ++id);
  }
  const int32_t ppm = c.last_sent_ppm();
  const double integ = r.integral_ppm;
  const auto base = (int32_t) std::lround(integ);
  ASSERT_GT(integ, 1.0);
  ASSERT_GT(ppm, base + 20);  // 比例項：0.12 × 800＝96 ppm

  // 第一則 hold 就把比例項拿掉
  now += kStepNs;
  auto h = c.on_hold(now, ++id);
  EXPECT_TRUE(h.update);
  EXPECT_EQ(h.ppm, base);
  EXPECT_DOUBLE_EQ(h.integral_ppm, integ);
  EXPECT_NEAR(h.err_us, 0.0, 1e-9);  // 誤差的平滑值作廢

  int updates = 0;
  for (int i = 0; i < 600; ++i) {
    now += kStepNs;
    h = c.on_hold(now, ++id);
    ASSERT_EQ(h.ppm, base) << i;
    ASSERT_DOUBLE_EQ(h.integral_ppm, integ) << i;
    updates += h.update ? 1 : 0;
    if (i % 10 == 9) {
      const auto ri = c.on_idle(now + 50'000'000);
      ASSERT_FALSE(ri.update) << i;  // 沒有被當成 LATCH 停了
      ASSERT_DOUBLE_EQ(ri.integral_ppm, integ) << i;
    }
  }
  EXPECT_GE(updates, 59);  // 每秒例行重送一次，不是每則都寫
  EXPECT_LE(updates, 61);
  EXPECT_EQ(c.last_sent_ppm(), base);

  // 恢復，誤差換成 −600 µs：平滑值從這一筆重新開始（接著過載前的 +800 走的話會是 +520）；
  // 積分的 dt 是距上一則 LATCH 的 0.1 s，不是整段暫停（夾在 1 s）
  now += kStepNs;
  r = c.on_latch((int32_t) std::lround(target - 600.0), kPeriod120, now, ++id);
  EXPECT_NEAR(r.err_us, -600.0, 1.0);
  EXPECT_NEAR(r.integral_ppm - integ, controller_t::kKiV2 * -600.0 * 0.1, 0.02);

  // 對照：同樣的歷史、暫停期間什麼都不呼叫 → 3 s 後的 idle 就把輸出砍半（這就是需要 hold 入口的原因）
  controller_t idle;
  idle.configure(40, kPeriod120);
  int64_t t = 0;
  uint32_t k = 0;
  for (int i = 0; i < 50; ++i) {
    t += kStepNs;
    idle.on_latch(slack, kPeriod120, t, ++k);
  }
  const auto ri = idle.on_idle(t + 3'000'000'000LL);
  EXPECT_TRUE(ri.update);
  EXPECT_EQ(ri.ppm, ppm / 2);

  // 過載期間量的那一張之後被 client 重送（同一個 frameId）仍然當重複丟掉；隔著暫停的兩筆量測不比相位滑移
  controller_t v;
  v.configure(40, kPeriod120);
  now = 0;
  id = 0;
  auto rv = feed_v2(v, 1000, 5, now, id, kPeriod120);
  const uint64_t dropped = rv.dropped;
  now += kStepNs;
  v.on_hold(now, 777);
  now += kStepNs;
  rv = v.on_latch(7000, kPeriod120, now, 777);
  EXPECT_EQ(rv.dropped, dropped + 1);
  EXPECT_FALSE(rv.update);
  now += kStepNs;
  rv = v.on_latch(7000, kPeriod120, now, 778);  // 距暫停前那一筆跳了 6000 µs（> 0.6 個週期）
  EXPECT_EQ(rv.slips, 0u);
  controller_t w;  // 對照：沒有暫停的話，同樣的一跳算一次滑移
  w.configure(40, kPeriod120);
  now = 0;
  id = 0;
  feed_v2(w, 1000, 5, now, id, kPeriod120);
  rv = feed_v2(w, 7000, 1, now, id, kPeriod120);
  EXPECT_EQ(rv.slips, 1u);
}

TEST(VrLatchTest, HoldDoesNotFreezeASkewedV2Output) {
  // 過載旗標要看滿一段時間才設，設起來之前已經有幾筆過載的樣本進了控制器。v2 原本鎖在目標上（ppm 0），漏進 3 筆
  // 「晚 4 ms」的樣本就把輸出推到 −200，積分只被帶走不到 2 ppm。hold 不能把 −200 凍住（5 分鐘會漂 60 ms、七個週期）：
  // 輸出回到積分
  controller_t c;
  c.configure(40, kPeriod120);
  const double target = kT120 * 0.4;
  int64_t now = 0;
  uint32_t id = 0;
  auto r = feed_v2(c, (int32_t) std::lround(target), 300, now, id, kPeriod120);  // 鎖住 30 s
  ASSERT_EQ(r.ppm, 0);
  // v2 改用 7 筆環狀中位數後 3 筆不會動中位數，改漏進 4 筆過半翻面（前 3 筆誤差約 0、第 4 筆直接飽和擋下積分，故積分範圍不變）
  r = feed_v2(c, slack_for_err(target, -4000.0, kT120), 4, now, id, kPeriod120);
  ASSERT_NEAR(r.ppm, r.integral_ppm - 200.0, 1.0);
  ASSERT_GT(r.integral_ppm, -2.5);
  const auto base = (int32_t) std::lround(r.integral_ppm);
  for (int i = 0; i < 3000; ++i) {  // 過載 5 分鐘
    now += kStepNs;
    r = c.on_hold(now, ++id);
    ASSERT_EQ(r.ppm, base) << i;
    if (i % 10 == 9) {
      c.on_idle(now + 50'000'000);
    }
  }
  EXPECT_EQ(c.last_sent_ppm(), base);
  EXPECT_LE(std::abs(base), 2);

  // 過載結束、相位還在原地（誤差 0）：第一筆樣本的輸出就是積分，不必先把髒的平滑值洗掉
  r = feed_v2(c, (int32_t) std::lround(target), 1, now, id, kPeriod120);
  EXPECT_NEAR(r.err_us, 0.0, 1.0);
  EXPECT_LE(std::abs(r.ppm), 2);
}

TEST(VrLatchTest, HoldBeforeAnyLatchIsHarmless) {
  // session 一開始就過載（還沒餵過任何樣本）：把積分的起點寫出去——
  // 和平常第一則 LATCH 一定會寫一次 pacing 一樣（這裡是 0，標稱週期）
  controller_t c;
  c.configure(40, kPeriod120);
  auto r = c.on_hold(1'000'000'000, 5);
  EXPECT_TRUE(r.update);
  EXPECT_EQ(r.ppm, 0);
  EXPECT_DOUBLE_EQ(r.integral_ppm, 0.0);
  r = c.on_hold(1'100'000'000, 6);
  EXPECT_FALSE(r.update);  // 沒有變化、也還沒到例行重送
  EXPECT_EQ(r.ppm, 0);

  // 過載一結束，第一筆樣本照常進控制器（誤差 +1000 µs → 比例項 120 ppm）；
  // 用下一個 frameId（6 已被 hold 記下，當重複會被丟掉）
  r = c.on_latch((int32_t) std::lround(kT120 * 0.4 + 1000.0), kPeriod120, 1'100'000'000, 7);
  EXPECT_TRUE(r.update);
  EXPECT_NEAR(r.err_us, 1000.0, 1.0);
  EXPECT_NEAR(r.ppm, 120, 2);
}

TEST(VrLatchTest, SessionHoldLatchCountsAndLeavesTheIntegral) {
  vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
  st.configure_latch(40, kPeriod120);
  int64_t now = 10'000'000'000;
  uint32_t id = 1000;
  for (int i = 0; i < 50; ++i) {
    now += kStepNs;
    id += 12;
    st.on_latch(make_latch(id, 4200), now);
  }
  const auto before = st.latch_snapshot();
  const auto base = (int32_t) std::lround(before.integral_ppm);
  ASSERT_GT(before.ppm, base + 20);  // 誤差約 +867 µs：比例項約 104 ppm
  EXPECT_EQ(st.stats().latch_held, 0u);

  // 過載 30 s：slack 亂跳（GPU 排隊），一筆都不進控制器；輸出＝積分，每秒例行重送一次
  int updates = 0;
  for (int i = 0; i < 300; ++i) {
    now += kStepNs;
    id += 9;
    const auto h = st.hold_latch(make_latch(id, -3000 + (i % 5) * 1500), now);
    ASSERT_EQ(h.ppm, base) << i;
    updates += h.update ? 1 : 0;
    if (i % 10 == 9) {
      ASSERT_FALSE(st.latch_idle(now + 10'000'000).update) << i;
    }
  }
  EXPECT_GE(updates, 30);
  EXPECT_LE(updates, 31);
  EXPECT_EQ(st.stats().latch_held, 300u);
  const auto after = st.latch_snapshot();
  EXPECT_EQ(after.ppm, base);
  EXPECT_DOUBLE_EQ(after.integral_ppm, before.integral_ppm);
  EXPECT_NEAR(after.err_us, 0.0, 1e-9);  // 誤差的平滑值作廢，log 的 err／slackEma 印 0／目標
  EXPECT_EQ(after.dropped, before.dropped);  // 被擋掉的另外計（latch_held），不算進 dropped
  EXPECT_EQ(after.slips, before.slips);
}

// ── §VR-CADENCE：LATCH 樣本的相位一致性（log 的 lockR）經 session_state_t ─────────────

TEST(VrLatchTest, SessionLatchCoherenceSeesFedAndHeldSamples) {
  vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
  st.configure_latch(40, kPeriod120);
  int64_t now = 10'000'000'000;
  uint32_t id = 1000;
  EXPECT_EQ(st.take_latch_coherence().samples, 0u);
  // on_latch 與 hold_latch 各餵一筆，都算樣本（被擋掉的也要看得到）
  now += kStepNs;
  st.on_latch(make_latch(++id, 3300), now);
  EXPECT_EQ(st.take_latch_coherence().samples, 1u);
  now += kStepNs;
  st.hold_latch(make_latch(++id, 3300), now);
  auto w = st.take_latch_coherence();
  EXPECT_EQ(w.samples, 1u);
  EXPECT_EQ(w.r_last, -1);  // 還不到 20 筆
  // 取走之後歸零
  w = st.take_latch_coherence();
  EXPECT_EQ(w.samples, 0u);
  EXPECT_EQ(w.r_last, -1);
  // 兩條路交替再餵 18 筆同相位的：滿 20 筆，R＝1
  for (int i = 0; i < 18; ++i) {
    now += kStepNs;
    if (i % 2) {
      st.on_latch(make_latch(++id, 3300), now);
    } else {
      st.hold_latch(make_latch(++id, 3300), now);
    }
  }
  w = st.take_latch_coherence();
  EXPECT_EQ(w.samples, 18u);
  EXPECT_EQ(w.r_last, 1000);
  EXPECT_EQ(w.r_min, 1000);
  EXPECT_EQ(w.r_max, 1000);
  // frameId 沒變（client 沒有新幀、重送舊值）：兩條路都不算樣本
  now += kStepNs;
  st.hold_latch(make_latch(id, 100), now);
  now += kStepNs;
  st.on_latch(make_latch(id, 100), now);
  EXPECT_EQ(st.take_latch_coherence().samples, 0u);
  // 只是多算一個診斷量：hold 的計數照舊
  EXPECT_EQ(st.stats().latch_held, 11u);
}

TEST(VrLatchTest, SessionLatchCoherenceGetsTheSlackAndTheModulusOfEachLatch) {
  // 兩條路各一半，slack 是 3000 與 3000 − 8333：對 8.333 ms 取模是同一個相位（R＝1），對別的模數（例如 11.1 ms）
  // 或別的 slack 就不是
  vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
  st.configure_latch(40, kPeriod120);
  int64_t now = 10'000'000'000;
  uint32_t id = 100;
  for (int i = 0; i < 40; ++i) {
    now += kStepNs;
    if (i % 2) {
      st.on_latch(make_latch(++id, i % 4 == 1 ? 3000 : 3000 - 8333), now);
    } else {
      st.hold_latch(make_latch(++id, i % 4 == 0 ? 3000 : 3000 - 8333), now);
    }
  }
  const auto w = st.take_latch_coherence();
  EXPECT_EQ(w.samples, 40u);
  EXPECT_GE(w.r_last, 990);
}

TEST(VrLatchTest, SessionLatchCoherenceUsesTheDisplayPeriodOfTheSameLatch) {
  // 半速串流（host 60 Hz、顯示 120 Hz）：第一則 LATCH 就用它自己帶來的顯示週期，第 20 則就算得出 R。
  // 用上一則的（第一則是預設的 11.1 ms）的話，第二則模數改變、樣本重來，要到第 21 則
  vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
  st.configure_latch(40, 16'666'666);
  int64_t now = 10'000'000'000;
  uint32_t id = 100;
  for (int i = 0; i < 20; ++i) {
    now += kStepNs;
    st.on_latch(make_latch(++id, 3000), now);
  }
  const auto w = st.take_latch_coherence();
  EXPECT_EQ(w.samples, 20u);
  EXPECT_EQ(w.r_last, 1000);
}

TEST(VrLatchTest, SessionHeldLatchUsesItsOwnDisplayPeriodForCoherence) {
  // 被擋的路徑控制器不看這一則的顯示週期：半速串流而且從第一則起就被擋時，它的週期還是預設的 11.1 ms。
  // lockR 要回答的就是「擋著的時候樣本還有沒有眾數」，模數得是對的——用這一則的顯示週期與 host 週期的較小值
  {
    vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
    st.configure_latch(40, 16'666'666);
    int64_t now = 10'000'000'000;
    uint32_t id = 100;
    for (int i = 0; i < 40; ++i) {
      now += kStepNs;
      st.hold_latch(make_latch(++id, i % 2 ? 3000 : 3000 - 8333), now);  // 對 8.333 ms 取模同相
    }
    const auto w = st.take_latch_coherence();
    EXPECT_EQ(w.samples, 40u);
    EXPECT_GE(w.r_last, 990);
    EXPECT_GE(w.r_min, 990);
  }
  {
    // 顯示比 host 慢（host 120 Hz、顯示 90 Hz）：模數是 host 的 8.333 ms，不是顯示的 11.1 ms
    vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
    st.configure_latch(40, kPeriod120);
    int64_t now = 10'000'000'000;
    uint32_t id = 100;
    for (int i = 0; i < 40; ++i) {
      now += kStepNs;
      st.hold_latch(make_latch(++id, i % 2 ? 3000 : 3000 - 8333, kPeriod90), now);
    }
    EXPECT_GE(st.take_latch_coherence().r_last, 990);
  }
  {
    // 擋著的時候換更新率（120 → 90 Hz，host 不知道）：之後的樣本對新的週期取模，舊的作廢
    vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
    st.configure_latch(40, 0);
    int64_t now = 10'000'000'000;
    uint32_t id = 100;
    for (int i = 0; i < 25; ++i) {
      now += kStepNs;
      st.on_latch(make_latch(++id, 3000), now);
    }
    ASSERT_EQ(st.take_latch_coherence().r_last, 1000);
    for (int i = 0; i < 19; ++i) {
      now += kStepNs;
      st.hold_latch(make_latch(++id, i % 2 ? 3000 : 3000 - 11111, kPeriod90), now);
    }
    EXPECT_EQ(st.take_latch_coherence().r_last, -1);  // 重來之後還不到 20 筆
    now += kStepNs;
    st.hold_latch(make_latch(++id, 3000, kPeriod90), now);
    EXPECT_GE(st.take_latch_coherence().r_last, 990);
    // 不合理的顯示週期（0、1 s）沿用控制器的（120 Hz）：模數又變了，樣本再重來一次
    now += kStepNs;
    st.hold_latch(make_latch(++id, 3000, 0), now);
    EXPECT_EQ(st.take_latch_coherence().r_last, -1);
    for (int i = 0; i < 19; ++i) {
      now += kStepNs;
      st.hold_latch(make_latch(++id, i % 2 ? 3000 : 3000 - 8333, i % 2 ? 0u : 1'000'000'000u), now);
    }
    EXPECT_GE(st.take_latch_coherence().r_last, 990);
  }
  {
    // host 週期不合理（1 ms）當成不知道（和控制器一樣只接受 5～50 ms）：模數就是顯示週期
    vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
    st.configure_latch(40, 1'000'000);
    int64_t now = 10'000'000'000;
    uint32_t id = 100;
    for (int i = 0; i < 40; ++i) {
      now += kStepNs;
      st.hold_latch(make_latch(++id, i % 2 ? 3000 : 3000 - 8333), now);
    }
    const auto w = st.take_latch_coherence();
    EXPECT_EQ(w.samples, 40u);
    EXPECT_GE(w.r_last, 990);
  }
}

TEST(VrLatchTest, SessionTakingTheCoherenceWindowKeepsTheSamples) {
  // 取走 10 s 的統計不可以把樣本清掉：下一個視窗的第一筆就有 R
  vr::session_state_t st {vr::negotiated_t {}, nullptr, 0};
  st.configure_latch(40, kPeriod120);
  int64_t now = 10'000'000'000;
  uint32_t id = 100;
  for (int i = 0; i < 25; ++i) {
    now += kStepNs;
    st.on_latch(make_latch(++id, 3000), now);
  }
  (void) st.take_latch_coherence();
  now += kStepNs;
  st.on_latch(make_latch(++id, 3000), now);
  const auto w = st.take_latch_coherence();
  EXPECT_EQ(w.samples, 1u);
  EXPECT_EQ(w.r_last, 1000);
}

// ── §VR-BUFFER-REFILL ─────────────────────────────────────────────────

namespace {
  constexpr uint32_t kPeriod144 = 6'944'444;  // 144 Hz

  vr::latch::options_t refill_on() {
    vr::latch::options_t o;
    o.refill = true;
    return o;
  }
}  // namespace

TEST(VrLatchTest, V2RefillBurstAdvancesOneStreamPeriod) {
  controller_t c;
  c.configure(40, kPeriod144, refill_on());
  int64_t now = 0;
  uint32_t id = 0;
  auto r = feed_v2(c, 2778, 30, now, id, kPeriod144);  // 鎖在目標（0.4 × 6944 µs）附近
  const int32_t base = c.last_sent_ppm();
  ASSERT_TRUE(c.request_refill(now));
  EXPECT_FALSE(c.request_refill(now));  // 已經排了
  // 重送的舊 frameId 不發
  now += kStepNs;
  r = c.on_latch(2778, kPeriod144, now, id);
  EXPECT_EQ(r.burst_us, 0u);
  // 下一則新幀發出：週期短 4500 ppm，走 6944.4 µs ÷ 4500 ppm＝1.543 s，相位提前一整格
  now += kStepNs;
  r = c.on_latch(2778, kPeriod144, now, ++id);
  EXPECT_TRUE(r.update);
  EXPECT_EQ(r.step_why, vr::latch::kStepRefill);
  EXPECT_EQ(r.ppm, base);
  EXPECT_EQ(r.burst_ppm, base - controller_t::kRefillPpm);
  EXPECT_NEAR((double) r.burst_us, 6944.444 / 0.0045, 2.0);
  EXPECT_NEAR(r.step_err_us, -6944.4, 1.0);
  EXPECT_EQ(r.refills, 1u);
  // 盲區（burst＋500 ms）內：不寫 pacing、不收樣本（移動中的相位）、不接受新的要求，on_idle 也不寫
  const int64_t blind_end = now + (int64_t) r.burst_us * 1000 + controller_t::kRefillSettleNs;
  const uint64_t count = c.latch_count();
  while (now + kStepNs < blind_end) {
    now += kStepNs;
    r = c.on_latch(6000, kPeriod144, now, ++id);
    EXPECT_FALSE(r.update);
    EXPECT_EQ(r.burst_us, 0u);
    EXPECT_FALSE(c.request_refill(now));
    EXPECT_FALSE(c.on_idle(now).update);
  }
  EXPECT_EQ(c.latch_count(), count);
  // 盲區後照常：相位回到目標附近，輸出接著原本的值
  now = blind_end + kStepNs;
  r = c.on_latch(2778, kPeriod144, now, ++id);
  EXPECT_EQ(c.latch_count(), count + 1);
  EXPECT_EQ(r.burst_us, 0u);
  EXPECT_NEAR(r.ppm, base, 20);
  EXPECT_EQ(r.refills, 1u);
  EXPECT_TRUE(c.request_refill(now));  // 盲區過了可以再排
}

TEST(VrLatchTest, V2RefillOnlyWhenEnabledAndMeasured) {
  int64_t now = 0;
  uint32_t id = 0;
  controller_t off;  // 沒開 vr_buffer_refill
  off.configure(40, kPeriod144);
  feed_v2(off, 2778, 10, now, id, kPeriod144);
  EXPECT_FALSE(off.request_refill(now));

  controller_t fresh;  // 還沒收到過樣本：沒有相位可以提前
  fresh.configure(40, kPeriod144, refill_on());
  EXPECT_FALSE(fresh.request_refill(now));
}

TEST(VrLatchTest, V2RefillCappedAtBridgeLimit) {
  // 90 Hz 一整格 11.1 ms ÷ 4500 ppm＝2.47 s，超過 bridge 的 2 s：夾在 2 s（移 9 ms，仍超過「週期 − 目標」6.7 ms）
  controller_t c;
  c.configure(40, kPeriod90, refill_on());
  int64_t now = 0;
  uint32_t id = 0;
  feed_v2(c, 4444, 30, now, id);
  ASSERT_TRUE(c.request_refill(now));
  const auto r = feed_v2(c, 4444, 1, now, id);
  EXPECT_EQ(r.step_why, vr::latch::kStepRefill);
  EXPECT_EQ(r.burst_us, 2'000'000u);
  EXPECT_NEAR(r.step_err_us, -9000.0, 0.5);
}

// §REVIEW-1111：串流週期超過 burst 能移的量（9 ms）時不排補緩衝——60 Hz 一格 16.7 ms，移不滿
TEST(VrLatchTest, V2RefillSkippedWhenPeriodExceedsBurstReach) {
  constexpr int64_t kPeriod60 = 16'666'667;
  controller_t c;
  c.configure(40, kPeriod60, refill_on());
  int64_t now = 0;
  uint32_t id = 0;
  feed_v2(c, 6667, 30, now, id, kPeriod60);
  EXPECT_FALSE(c.request_refill(now));
}

TEST(VrLatchTest, V2RefillBlindHoldsOverload) {
  controller_t c;
  c.configure(40, kPeriod144, refill_on());
  int64_t now = 0;
  uint32_t id = 0;
  feed_v2(c, 2778, 30, now, id, kPeriod144);
  ASSERT_TRUE(c.request_refill(now));
  auto r = feed_v2(c, 2778, 1, now, id, kPeriod144);
  ASSERT_EQ(r.step_why, vr::latch::kStepRefill);
  // §VR-FENCE-LATE 的過載旗標在盲區內也不寫 pacing（寫了 bridge 會把 burst 取消）
  now += kStepNs;
  EXPECT_FALSE(c.on_hold(now, ++id).update);
}

TEST(VrLatchTest, RefillWatchNeedsTwoEmptySecondsAndBacksOff) {
  vr::latch::refill_watch_t w;
  constexpr int64_t kSec = 1'000'000'000;
  int64_t now = 0;
  uint32_t l1 = 0;
  uint32_t l0 = 0;
  const auto tick = [&](uint32_t d1, uint32_t d0) {
    now += kSec;
    l1 += d1;
    l0 += d0;
    return w.on_report(l1, l0, now);
  };
  EXPECT_FALSE(tick(0, 0));  // 第一則只記起點
  EXPECT_FALSE(tick(144, 0));  // 緩衝在
  EXPECT_FALSE(tick(0, 144));  // 空 1 s
  EXPECT_TRUE(tick(0, 144));  // 空 2 s：該補
  EXPECT_EQ(w.last_lag1(), 0u);
  EXPECT_EQ(w.last_lag0(), 144u);
  w.on_requested(now);  // t＝4 s
  EXPECT_EQ(w.requests(), 1u);
  // 沒補回來：5 s 內不再要求，之後退避加倍成 10 s
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(tick(0, 144));
  }
  EXPECT_TRUE(tick(0, 144));  // t＝9 s
  w.on_requested(now);
  for (int i = 0; i < 9; ++i) {
    EXPECT_FALSE(tick(0, 144));
  }
  EXPECT_TRUE(tick(0, 144));  // t＝19 s
  w.on_requested(now);  // 下一次排到 39 s、退避 40 s
  // 緩衝回來一次：退避回到 5 s，下一次也拉回「上一次 + 5 s」＝24 s
  EXPECT_FALSE(tick(144, 0));  // t＝20 s
  EXPECT_FALSE(tick(0, 144));
  EXPECT_FALSE(tick(0, 144));  // t＝22 s：空 2 s，但還沒到 24 s
  EXPECT_FALSE(tick(0, 144));
  EXPECT_TRUE(tick(0, 144));  // t＝24 s
  w.on_requested(now);
  // 一半以上是最新那張、但不到九成：在吸收抖動，不算空著；顯示太少（影像停住、沒開緩衝）也不判
  for (int i = 0; i < 10; ++i) {
    EXPECT_FALSE(tick(40, 104));
  }
  for (int i = 0; i < 10; ++i) {
    EXPECT_FALSE(tick(0, 20));
  }
  // 累計值倒退（client 重建）：從這一則重新起算
  now += kSec;
  EXPECT_FALSE(w.on_report(0, 0, now));
  l1 = 0;
  l0 = 0;
  EXPECT_FALSE(tick(0, 144));
  EXPECT_TRUE(tick(0, 144));
}

// ── §VR-LATCH-V2-ACQ ──────────────────────────────────────────────────

namespace {
  vr::latch::options_t v2_acq_on() {
    vr::latch::options_t o;
    o.acquire = true;
    o.refill = true;
    return o;
  }
}  // namespace

TEST(VrLatchTest, V2AcquireStepsOnceWhenFarFromTarget) {
  controller_t c;
  c.configure(40, kPeriod144, v2_acq_on());
  int64_t now = 0;
  uint32_t id = 0;
  // 目標 2778 µs；影像早到 5500 µs → 誤差 +2722 µs（0.39T），前 4 筆還不夠樣本
  auto r = feed_v2(c, 5500, 4, now, id, kPeriod144);
  EXPECT_EQ(r.burst_us, 0u);
  now += kStepNs;
  r = c.on_latch(5500, kPeriod144, now, ++id);
  ASSERT_EQ(r.step_why, vr::latch::kStepAcq);
  EXPECT_TRUE(r.update);
  EXPECT_GT(r.burst_ppm, r.ppm);  // 太早到 → 週期暫時變長
  EXPECT_NEAR((double) r.burst_us, (5500.0 - 6944.444 * 0.4) / 0.004, 2.0);
  // 盲區內不再步進、不寫 pacing
  const int64_t blind_end = now + (int64_t) r.burst_us * 1000 + controller_t::kSettleNs;
  while (now + kStepNs < blind_end) {
    now += kStepNs;
    r = c.on_latch(5500, kPeriod144, now, ++id);
    EXPECT_FALSE(r.update);
    EXPECT_EQ(r.burst_us, 0u);
  }
  // 盲區後 kStepGapNs 內就算還偏，也只交給 PI
  for (int i = 0; i < 10; ++i) {
    now += kStepNs;
    r = c.on_latch(5500, kPeriod144, now, ++id);
    EXPECT_EQ(r.burst_us, 0u);
  }
}

TEST(VrLatchTest, V2AcquireLateFramesStepEarlier) {
  controller_t c;
  c.configure(40, kPeriod144, v2_acq_on());
  int64_t now = 0;
  uint32_t id = 0;
  // slack 600 µs：誤差 −2178 µs（太晚到）→ 週期暫時變短
  auto r = feed_v2(c, 600, 5, now, id, kPeriod144);
  ASSERT_EQ(r.step_why, vr::latch::kStepAcq);
  EXPECT_LT(r.burst_ppm, r.ppm);
  EXPECT_NEAR(r.step_err_us, 600.0 - 2777.8, 1.0);
}

TEST(VrLatchTest, V2AcquireIgnoresSmallOrIncoherentOrDisabled) {
  int64_t now = 0;
  uint32_t id = 0;
  controller_t near;  // 誤差 0.1T：不到進入門檻
  near.configure(40, kPeriod144, v2_acq_on());
  EXPECT_EQ(feed_v2(near, 2778 + 700, 20, now, id, kPeriod144).burst_us, 0u);

  controller_t noisy;  // 分散很大（host 還沒穩定出幀）：不步進
  noisy.configure(40, kPeriod144, v2_acq_on());
  for (int i = 0; i < 20; ++i) {
    now += kStepNs;
    // 144 Hz 下 T/3 ≈ 2315 µs，6500 與 4300 環狀距離僅 2200 µs 會被判一致；改用 6500 與 2600（環狀距離約 3044 µs > T/3）
    const auto r = noisy.on_latch(i % 2 ? 6500 : 2600, kPeriod144, now, ++id);
    EXPECT_EQ(r.burst_us, 0u);
  }

  controller_t off;  // 沒開 vr_latch_acquire
  off.configure(40, kPeriod144, refill_on());
  EXPECT_EQ(feed_v2(off, 5500, 20, now, id, kPeriod144).burst_us, 0u);
}

TEST(VrLatchTest, V2AcquireOnlyDuringOpening) {
  controller_t c;
  c.configure(40, kPeriod144, v2_acq_on());
  int64_t now = 0;
  uint32_t id = 0;
  // 開場 40 s 都在目標附近：滿 30 s 且連續 10 s 在門檻內時關掉，只報一次
  int closed = 0;
  double open_s = 0;
  for (int i = 0; i < 400; ++i) {
    now += kStepNs;
    const auto r = c.on_latch(2778, kPeriod144, now, ++id);
    if (r.acq_closed) {
      ++closed;
      open_s = r.acq_open_s;
    }
  }
  EXPECT_EQ(closed, 1);
  EXPECT_NEAR(open_s, 30.0, 0.2);
  // 關掉之後誤差再大也不步進（交給 PI）
  for (int i = 0; i < 50; ++i) {
    now += kStepNs;
    EXPECT_EQ(c.on_latch(5500, kPeriod144, now, ++id).burst_us, 0u);
  }
  // 換更新率＝新的開場：連續 5 筆確認換率後再收滿 5 筆重新開放
  constexpr uint32_t kPeriod120b = 8'333'333;
  vr::latch::result_t r;
  for (int i = 0; i < 10 && r.burst_us == 0; ++i) {
    now += kStepNs;
    r = c.on_latch(6500, kPeriod120b, now, ++id);
  }
  EXPECT_EQ(r.step_why, vr::latch::kStepAcq);
}

TEST(VrLatchTest, V2AcquireGivesUpWhenStepsKeepReversing) {
  // 到達抖動大的連線：相位每 2.5 秒跳到目標的另一邊。開場滿 30 秒、方向又反過來 3 次就關掉，之後交給 PI
  controller_t c;
  c.configure(40, kPeriod144, v2_acq_on());
  int64_t now = 0;
  uint32_t id = 0;
  int steps = 0, closed = 0, steps_after = 0;
  double open_s = 0;
  for (int i = 0; i < 3000; ++i) {
    now += kStepNs;
    const auto r = c.on_latch((i / 25) % 2 ? 2778 + 1500 : 2778 - 1500, kPeriod144, now, ++id);
    steps += r.step_why == vr::latch::kStepAcq ? 1 : 0;
    steps_after += closed && r.burst_us != 0 ? 1 : 0;
    if (r.acq_closed) {
      ++closed;
      EXPECT_TRUE(r.acq_noisy);
      open_s = r.acq_open_s;
    }
  }
  EXPECT_EQ(closed, 1);
  EXPECT_GT(steps, 3);  // 開場那 30 秒照常對準
  EXPECT_EQ(steps_after, 0);
  EXPECT_LT(open_s, 75.0);  // 每 60 秒最多 8 步，第 3 次反向最晚落在第二輪額度的開頭
}

TEST(VrLatchTest, V2BimodalLateFramesKeepPullingEarlier) {
  // §VR-LATCH-CENTER：開迴路、144 Hz（T＝6944.4 µs）、目標 50%（3472.2 µs）、兩成樣本剛錯過 latch（6300 ± 200 µs）。
  // 若主群中心放 1500 µs，舊折返平均為 (−1972)×0.8 + (+2828)×0.2 = −1012 µs（離 0 不夠近）；
  // 改放 2200 ± 300 µs，舊折返平均為 (−1272)×0.8 + (+2828)×0.2 ≈ −452 µs，落在假平衡點附近。
  // 新做法 7 筆環狀中位數中，每 5 筆 1 筆晚到在 7 筆內只會有 1 筆（佔 3/5）或 2 筆（佔 2/5），
  // 晚到樣本繞負方向（−2844 µs）落在排序最前，中位數偏向主群下緣（約 2157／2100 µs），
  // 誤差期望值約 0.6×(−1315) + 0.4×(−1372) ≈ −1338 µs，持續把影像往早推。
  constexpr double T = 6944.444;
  constexpr double target = T * 0.50;
  uint32_t rng = 0x12345678u;
  const auto next_u = [&rng]() {
    rng = rng * 1664525u + 1013904223u;
    return (double) (rng >> 8) / 16777216.0;
  };

  controller_t c;
  c.configure(50, kPeriod144);
  int64_t now = 0;
  uint32_t id = 0;
  bool have_old = false;
  double old_ema = 0.0;
  double old_err_sum = 0.0;
  double old_abs_err_sum = 0.0;
  double new_err_sum = 0.0;
  double ppm_sum = 0.0;

  for (int i = 0; i < 300; ++i) {
    const bool late = (i % 5) == 4;  // 嚴格兩成晚到
    const double s = late ? 6300.0 + 200.0 * (2.0 * next_u() - 1.0) : 2200.0 + 300.0 * (2.0 * next_u() - 1.0);
    const auto slack = (int32_t) std::lround(s);
    now += kStepNs;
    const auto r = c.on_latch(slack, kPeriod144, now, ++id);

    // 參考實作：舊做法「各筆折返再做 EMA（α＝0.2）」
    const double e_old = wrap_half((double) slack - target, T);
    if (!have_old) {
      old_ema = e_old;
      have_old = true;
    } else {
      old_ema += 0.2 * (e_old - old_ema);
    }

    if (i >= 100) {
      EXPECT_LT(r.ppm, 0) << "i=" << i;
      ppm_sum += r.ppm;
      new_err_sum += r.err_us;
      old_err_sum += old_ema;
      old_abs_err_sum += std::abs(old_ema);
    }
  }

  EXPECT_LT(ppm_sum / 200.0, -100.0);
  EXPECT_LT(std::abs(old_err_sum / 200.0), 600.0);
  EXPECT_LT(old_abs_err_sum / 200.0, 600.0);
  EXPECT_LT(new_err_sum / 200.0, -1100.0);  // 依手算期望值約 −1338 µs 訂門檻
}

TEST(VrLatchTest, V2BimodalRandomLateFramesDoNotLatchWrongDirection) {
  // §VR-LATCH-CENTER：固定種子隨機抽兩成晚到（可能連續命中而暫時讓中位數落在晚到群），
  // v2 方向鎖存加上樣本數與一致性門檻後，誤差不應繞遠路（|err| <= T/2），平均輸出仍持續往早推。
  constexpr double T = 6944.444;
  for (int seed_idx = 0; seed_idx < 12; ++seed_idx) {
    uint32_t rng = 0x12345678u + static_cast<uint32_t>(seed_idx) * 0x9E3779B9u;
    const auto next_u = [&rng]() {
      rng = rng * 1664525u + 1013904223u;
      return (double) (rng >> 8) / 16777216.0;
    };

    controller_t c;
    c.configure(50, kPeriod144);
    int64_t now = 0;
    uint32_t id = 0;
    double ppm_sum = 0.0;

    for (int i = 0; i < 300; ++i) {
      const bool late = next_u() < 0.2;
      const double s = late ? 6300.0 + 200.0 * (2.0 * next_u() - 1.0) : 2200.0 + 300.0 * (2.0 * next_u() - 1.0);
      now += kStepNs;
      const auto r = c.on_latch((int32_t) std::lround(s), kPeriod144, now, ++id);
      EXPECT_LE(std::abs(r.err_us), T * 0.5 + 1e-6) << "seed=" << seed_idx << " i=" << i;
      if (i >= 100) {
        ppm_sum += r.ppm;
      }
    }

    EXPECT_LT(ppm_sum / 200.0, -100.0) << "seed=" << seed_idx;
  }
}

TEST(VrLatchTest, V2BimodalFirstSampleLateDoesNotLatchWrongDirection) {
  // §VR-LATCH-CENTER：configure 後第一筆樣本就晚到，樣本數不足時不應鎖存成錯的方向。
  constexpr double T = 6944.444;
  for (int seed_idx = 0; seed_idx < 6; ++seed_idx) {
    uint32_t rng = 0x12345678u + static_cast<uint32_t>(seed_idx) * 0x9E3779B9u;
    const auto next_u = [&rng]() {
      rng = rng * 1664525u + 1013904223u;
      return (double) (rng >> 8) / 16777216.0;
    };

    controller_t c;
    c.configure(50, kPeriod144);
    int64_t now = 0;
    uint32_t id = 0;
    double ppm_sum = 0.0;

    for (int i = 0; i < 300; ++i) {
      const bool late = (i == 0);
      const double s = late ? 6300.0 + 200.0 * (2.0 * next_u() - 1.0) : 2200.0 + 300.0 * (2.0 * next_u() - 1.0);
      now += kStepNs;
      const auto r = c.on_latch((int32_t) std::lround(s), kPeriod144, now, ++id);
      EXPECT_LE(std::abs(r.err_us), T * 0.5 + 1e-6) << "seed=" << seed_idx << " i=" << i;
      if (i >= 100) {
        ppm_sum += r.ppm;
      }
    }

    EXPECT_LT(ppm_sum / 200.0, -100.0) << "seed=" << seed_idx;
  }
}

TEST(VrLatchTest, V2FewLateSamplesDoNotMoveALockedPhase) {
  // §VR-LATCH-CENTER：主群鎖在目標 ±300 µs、一成樣本在 6300 ± 200 µs（晚到在正方向 +2828 µs）。
  // 任意 7 筆內最多 1 筆晚到（機率 7/10），環狀中位數期望偏置約 0.7×42.9 ≈ +30 µs，
  // 300 筆（30 s）積分約 +7.2 ppm，穩態輸出應保持安靜。
  constexpr double T = 6944.444;
  constexpr double target = T * 0.50;
  uint32_t rng = 0x87654321u;
  const auto next_u = [&rng]() {
    rng = rng * 1664525u + 1013904223u;
    return (double) (rng >> 8) / 16777216.0;
  };

  controller_t c;
  c.configure(50, kPeriod144);
  int64_t now = 0;
  uint32_t id = 0;
  int max_abs_ppm = 0;
  double abs_ppm_sum = 0.0;

  for (int i = 0; i < 300; ++i) {
    const bool late = (i % 10) == 9;  // 嚴格一成晚到
    const double s = late ? 6300.0 + 200.0 * (2.0 * next_u() - 1.0) : target + 300.0 * (2.0 * next_u() - 1.0);
    now += kStepNs;
    const auto r = c.on_latch((int32_t) std::lround(s), kPeriod144, now, ++id);
    if (i >= 100) {
      const int a = std::abs(r.ppm);
      max_abs_ppm = std::max(max_abs_ppm, a);
      abs_ppm_sum += a;
    }
  }

  EXPECT_LT(max_abs_ppm, 60);
  EXPECT_LT(abs_ppm_sum / 200.0, 25.0);
}

// §VR-RATE-AUTO（2026-11-08）：串流中途降成半速時，host 虛擬 vsync 照 120 Hz 跑、frameId 只前進一半。
// 沒告訴控制器的話節拍閘門一直關著（前進張數只有協商幀率的五成 < 七成）；set_stream_div(2) 之後閘門照常會開
// §VR-LATCH-ONTIME：session 把送出的幀號與 LATCH 的 hostFrame 對起來（判定與控制器本身在 test_vr_latch_ontime.cpp）
TEST(VrLatchSession, LateImagesAreLookedUpByHostFrame) {
  using vr::host_phase::phase_e;
  using vr::latch::sample_e;
  vr::session_state_t s {vr::negotiated_t {}, nullptr, 0};
  s.configure_latch(40, 6'944'444);
  int64_t now = 1'000'000'000;
  VIPLE_VR_TLV_LATCH l {};
  l.displayPeriodNs = 6'944'444;
  l.slackUs = 3000;
  l.frameId = 1;
  l.hostFrame = 500;
  EXPECT_EQ(s.on_latch(l, now).sample, sample_e::unknown);  // 沒有登記過
  s.note_host_frame(501, phase_e::on_grid, false, now);
  s.note_host_frame(502, phase_e::off_grid, false, now);
  s.note_host_frame(503, phase_e::on_grid, true, now);  // 重送的舊畫面
  l.frameId = 2;
  l.hostFrame = 501;
  EXPECT_EQ(s.on_latch(l, now += 100'000'000).sample, sample_e::clean);
  l.frameId = 3;
  l.hostFrame = 502;
  EXPECT_EQ(s.on_latch(l, now += 100'000'000).sample, sample_e::suspect);
  l.frameId = 4;
  l.hostFrame = 503;
  const auto r = s.on_latch(l, now += 100'000'000);
  EXPECT_EQ(r.sample, sample_e::suspect);
  EXPECT_EQ(r.suspects, 2u);
  EXPECT_EQ(s.take_latch_coherence().samples, 4u);
  EXPECT_EQ(s.take_latch_clean_coherence().samples, 2u);
}
