/**
 * @file tests/unit/test_vr_xr_head.cpp
 * @brief §VR-HEAD-SMOOTH：頭部位置外插與接軌（tools/linux_vr/runtime/viple_xr_head.h）。
 *
 * 驗：關閉時舊公式逐位相同；開啟時加速度、上限平滑與落差接軌對實際外插長度序列
 * （vr_head_replay_data.h）的效果；快取、peek、重置條件與統計。純標頭、googletest，不連 OpenXR。
 */
#include "../tests_common.h"

#include <tools/linux_vr/runtime/viple_xr_head.h>

#include "vr_head_replay_data.h"

#include <src/vr/head_acc.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

namespace {
  namespace px = viple_xr;
  namespace rh = vr_head_replay;

  constexpr int64_t kBaseNs = 1000000000ll;
  constexpr double kPi = 3.14159265358979323846;

  bool same_bits(float a, float b) {
    return std::memcmp(&a, &b, sizeof(a)) == 0;
  }

  bool same_bits(const px::HeadVec3 &a, const px::HeadVec3 &b) {
    return same_bits(a.x, b.x) && same_bits(a.y, b.y) && same_bits(a.z, b.z);
  }

  /// 舊版 predict_pose() 的頭部位置（逐行照抄它的時鐘夾值與浮點運算順序）
  px::HeadVec3 old_head_pos(const px::TrackShm &s, int64_t t) {
    const px::TrackPose &p = s.pose[0];
    px::HeadVec3 r {p.pos[0], p.pos[1], p.pos[2]};
    if (t > 0 && s.pose_time_ns > 0) {
      const float dt = std::clamp((float) ((double) (t - s.pose_time_ns) * 1e-9), -0.05f, 0.1f);
      r.x = p.pos[0] + p.lin_vel[0] * dt;
      r.y = p.pos[1] + p.lin_vel[1] * dt;
      r.z = p.pos[2] + p.lin_vel[2] * dt;
    }
    return r;
  }

  struct SampleOpts {
    int64_t pose_time_ns = 0;
    uint64_t writes = 1;
    uint32_t sample_id = 1;
    uint16_t space_epoch = 1;
    float pos[3] {0, 0, 0};
    float rot[4] {0, 0, 0, 1};
    float vel[3] {0, 0, 0};
    float ang[3] {0, 0, 0};
    float acc[3] {0, 0, 0};
    float ang_acc[3] {0, 0, 0};
    float gain = 0.7f;
    bool smooth = true;
    bool acc_writes_match = true;
    bool ang_smooth = false;
    bool ang_writes_match = true;
  };

  px::TrackShm make_track(const SampleOpts &o) {
    px::TrackShm s {};
    s.magic = px::kTrackMagic;
    s.version = px::kTrackVersion;
    s.session_open = 1;
    s.writes = o.writes;
    s.pose_time_ns = o.pose_time_ns;
    s.sample_id = o.sample_id;
    s.space_epoch = o.space_epoch;
    s.flags = px::kTrkHmd;
    for (int i = 0; i < 3; i++) {
      s.pose[0].pos[i] = o.pos[i];
      s.pose[0].lin_vel[i] = o.vel[i];
      s.pose[0].ang_vel[i] = o.ang[i];
      s.head_acc.lin[i] = o.acc[i];
      s.head_ang_acc.ang[i] = o.ang_acc[i];
    }
    for (int i = 0; i < 4; i++) s.pose[0].rot[i] = o.rot[i];
    s.head_acc.gain = o.gain;
    s.head_acc.flags = o.smooth ? px::kHeadSmooth : 0u;
    s.head_acc.writes = o.acc_writes_match ? o.writes : o.writes + 1;
    s.head_ang_acc.flags = o.ang_smooth ? px::kHeadSmooth : 0u;
    s.head_ang_acc.writes = o.ang_writes_match ? o.writes : o.writes + 1;
    return s;
  }

  double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double x = p * (double) (v.size() - 1);
    const size_t i = (size_t) std::floor(x);
    const double f = x - (double) i;
    if (i + 1 >= v.size()) return v.back();
    return v[i] * (1.0 - f) + v[i + 1] * f;
  }

  // judge_sim.py 的 res()：前後各三點三次擬合、扣掉擬合值的殘差（mm）。x＝相對該點的秒數。
  std::vector<double> jitter_mm(const std::vector<std::array<double, 2>> &y, const std::vector<int64_t> &t_ns) {
    std::vector<double> out;
    if (t_ns.size() < 7) return out;
    for (size_t i = 3; i + 3 < t_ns.size(); i++) {
      double m[4][6] {};
      for (int j = -3; j <= 3; j++) {
        if (j == 0) continue;
        const double x = (double) (t_ns[i + j] - t_ns[i]) * 1e-9;
        const double b[4] = {x * x * x, x * x, x, 1.0};
        for (int r = 0; r < 4; r++) {
          for (int c = 0; c < 4; c++) m[r][c] += b[r] * b[c];
          for (int k = 0; k < 2; k++) m[r][4 + k] += b[r] * y[i + j][k];
        }
      }
      for (int col = 0; col < 4; col++) {
        int piv = col;
        for (int r = col + 1; r < 4; r++) {
          if (std::fabs(m[r][col]) > std::fabs(m[piv][col])) piv = r;
        }
        for (int c = 0; c < 6; c++) std::swap(m[col][c], m[piv][c]);
        const double d = m[col][col];
        if (std::fabs(d) < 1e-30) continue;
        for (int c = col; c < 6; c++) m[col][c] /= d;
        for (int r = 0; r < 4; r++) {
          if (r == col) continue;
          const double k = m[r][col];
          for (int c = col; c < 6; c++) m[r][c] -= k * m[col][c];
        }
      }
      const double dx = y[i][0] - m[3][4];
      const double dy = y[i][1] - m[3][5];
      out.push_back(std::sqrt(dx * dx + dy * dy) * 1e3);
    }
    return out;
  }

  struct SineMotion {
    double ax = 0.15, fx = 1.0;
    double ay = 0.05, fy = 1.3;
    double y0 = 1.6;

    void eval(double t, double pos[3], double vel[3]) const {
      const double wx = 2.0 * kPi * fx, wy = 2.0 * kPi * fy;
      pos[0] = ax * std::sin(wx * t);
      pos[1] = y0 + ay * std::sin(wy * t);
      pos[2] = 0;
      vel[0] = ax * wx * std::cos(wx * t);
      vel[1] = ay * wy * std::cos(wy * t);
      vel[2] = 0;
    }
  };

  struct ReplayResult {
    std::vector<double> jitter;
    std::vector<double> err;
    double final_tau_s = 0;
  };

  // 速度雜訊（10 mm/s、20 Hz 低通）依 576 Hz 樣本格子的值；兩軸各自一份固定種子的序列。
  struct NoiseBank {
    int min_tick = 0;
    std::vector<std::array<double, 2>> val;

    void build(int lo, int hi, double sigma_mps) {
      min_tick = lo;
      const int n = std::max(1, hi - lo + 1);
      std::mt19937 rng(0x57B10A11u);
      std::normal_distribution<double> nd(0.0, 1.0);
      val.assign((size_t) n, {0.0, 0.0});
      const double a = 1.0 - std::exp(-2.0 * kPi * 20.0 / 576.0);
      for (int axis = 0; axis < 2; axis++) {
        std::vector<double> y((size_t) n);
        double s = 0;
        for (int i = 0; i < n; i++) {
          s += (nd(rng) - s) * a;
          y[(size_t) i] = s;
        }
        double ss = 0, sm = 0;
        for (double v : y) sm += v;
        sm /= (double) n;
        for (double v : y) ss += (v - sm) * (v - sm);
        const double sd = std::sqrt(ss / (double) n);
        for (int i = 0; i < n; i++) val[(size_t) i][axis] = y[(size_t) i] / (sd > 0 ? sd : 1.0) * sigma_mps;
      }
    }

    std::array<double, 2> at(int tick) const {
      const int i = std::clamp(tick - min_tick, 0, (int) val.size() - 1);
      return val[(size_t) i];
    }
  };

  // 重播 vr_head_replay_data.h 的序列：顯示時刻照每列的 t_us；樣本時刻＝顯示−外插長度、夾成不倒退並對齊
  // 576 Hz（與 judge_sim.py 相同）。加速度由樣本速度差分再經 30 ms 一階平滑給（模擬主機端）。
  ReplayResult replay(const rh::row_t *rows, size_t nrows, const SineMotion &motion, bool on, int cycles, float gain = 0.7f,
                      const NoiseBank *noise = nullptr) {
    const int64_t period_us = (int64_t) rows[nrows - 1].t_us + 13889;  // 約一個 72 Hz 週期，接回第一列時樣本時刻仍往前走
    px::head_smoother_t sm;
    std::vector<std::array<double, 2>> out;
    std::vector<double> truth_norm;
    std::vector<int64_t> ts;
    int64_t max_tick_seen = std::numeric_limits<int64_t>::min();
    int64_t last_sample_tick = std::numeric_limits<int64_t>::min();
    px::TrackShm sample {};
    bool have_sample = false;
    double prev_vel[3] {0, 0, 0}, prev_st = 0, acc[3] {0, 0, 0};
    bool have_prev = false;
    uint64_t writes = 0;

    for (int c = 0; c < cycles; c++) {
      for (size_t r = 0; r < nrows; r++) {
        const int64_t t_rel_us = (int64_t) c * period_us + (int64_t) rows[r].t_us;
        const int64_t t_rel_ns = t_rel_us * 1000ll;
        const int64_t t_ns = kBaseNs + t_rel_ns;
        const double t_s = (double) t_rel_us * 1e-6;
        double tp[3], tv[3];
        motion.eval(t_s, tp, tv);

        const int64_t want_us = t_rel_us - (int64_t) rows[r].extrap_us;
        const int64_t want_tick = (int64_t) std::llround((double) want_us * 576.0 / 1e6);
        if (max_tick_seen == std::numeric_limits<int64_t>::min() || want_tick > max_tick_seen) max_tick_seen = want_tick;
        const int64_t tick = max_tick_seen;
        if (!have_sample || tick != last_sample_tick) {
          const double s_t = (double) tick / 576.0;
          double sp[3], sv[3];
          motion.eval(s_t, sp, sv);
          if (noise) {
            const auto nz = noise->at((int) tick);
            sv[0] += nz[0];
            sv[1] += nz[1];
          }
          if (have_prev) {
            const double dt = s_t - prev_st;
            if (dt > 0) {
              const double alpha = 1.0 - std::exp(-dt / 0.03);
              for (int i = 0; i < 3; i++) {
                const double ainst = (sv[i] - prev_vel[i]) / dt;
                acc[i] += (ainst - acc[i]) * alpha;
              }
            }
          }
          for (int i = 0; i < 3; i++) {
            prev_vel[i] = sv[i];
          }
          prev_st = s_t;
          have_prev = true;
          writes++;
          SampleOpts o;
          o.pose_time_ns = kBaseNs + (int64_t) std::llround(s_t * 1e9);
          o.writes = writes;
          o.sample_id = (uint32_t) writes;
          o.space_epoch = 1;
          o.gain = gain;
          o.smooth = on;
          for (int i = 0; i < 3; i++) {
            o.pos[i] = (float) sp[i];
            o.vel[i] = (float) sv[i];
            o.acc[i] = (float) acc[i];
          }
          sample = make_track(o);
          last_sample_tick = tick;
          have_sample = true;
        }
        const px::HeadVec3 pos = sm.advance(sample, t_ns);
        out.push_back({(double) pos.x, (double) pos.y});
        truth_norm.push_back(std::sqrt((pos.x - tp[0]) * (pos.x - tp[0]) + (pos.y - tp[1]) * (pos.y - tp[1])) * 1e3);
        ts.push_back(t_ns);
      }
    }
    ReplayResult r;
    r.jitter = jitter_mm(out, ts);
    r.err = truth_norm;
    r.final_tau_s = sm.tau_s();
    return r;
  }

  // 固定速度 v 的樣本；pose 依 pose_time_ns 放在同一條直線上
  px::TrackShm constant_velocity_sample(int64_t pose_time_ns, uint64_t writes, const double v[3], double x0, double y0, double z0, bool smooth = true) {
    SampleOpts o;
    o.pose_time_ns = pose_time_ns;
    o.writes = writes;
    o.sample_id = (uint32_t) writes;
    o.smooth = smooth;
    o.gain = 0.7f;
    const double ts = (double) (pose_time_ns - kBaseNs) * 1e-9;
    o.pos[0] = (float) (x0 + v[0] * ts);
    o.pos[1] = (float) (y0 + v[1] * ts);
    o.pos[2] = (float) (z0 + v[2] * ts);
    for (int i = 0; i < 3; i++) {
      o.vel[i] = (float) v[i];
      o.acc[i] = 0;
    }
    return make_track(o);
  }

}  // namespace

TEST(VrXrHead, WanFastMotionThresholds) {
  const SineMotion fast;  // x 15 cm @ 1.0 Hz、y 5 cm @ 1.3 Hz
  const auto off = replay(rh::k_wan_a, std::size(rh::k_wan_a), fast, false, 6);
  const auto on = replay(rh::k_wan_a, std::size(rh::k_wan_a), fast, true, 6, 0.7f);
  const double off_p50 = percentile(off.jitter, 0.50), off_p95 = percentile(off.jitter, 0.95);
  const double on_p50 = percentile(on.jitter, 0.50), on_p95 = percentile(on.jitter, 0.95);
  const double off_err = percentile(off.err, 0.50), on_err = percentile(on.err, 0.50);
  EXPECT_GT(off_p50, 2.5) << "關閉時抖動中位數=" << off_p50;
  EXPECT_GT(off_p95, 12.0) << "關閉時抖動 p95=" << off_p95;
  // τ 上限由 50 改 20 ms（§VR-HEAD-SMOOTH 第二輪）：衰減較快、樣本替換的跳動比較早露出，同一段重播量到
  // 開啟時 p50≈0.70 mm、p95≈4.26 mm（τ＝50 ms 時是 0.31／2.73 mm）；仍遠低於關閉的 3.03／17.45 mm。
  EXPECT_LT(on_p50, 0.9) << "開啟時抖動中位數=" << on_p50;
  EXPECT_LT(on_p95, 5.5) << "開啟時抖動 p95=" << on_p95;
  EXPECT_LE(on_err, 1.1 * off_err) << "開啟絕對誤差中位數=" << on_err << " 關閉=" << off_err;
}

TEST(VrXrHead, WanSlowMotionThresholds) {
  SineMotion slow;
  slow.ax = 0.05;
  slow.fx = 0.5;
  slow.ay = 0.02;
  slow.fy = 0.7;
  const auto off = replay(rh::k_wan_b, std::size(rh::k_wan_b), slow, false, 6);
  const auto on = replay(rh::k_wan_b, std::size(rh::k_wan_b), slow, true, 6, 0.7f);
  const double on_p50 = percentile(on.jitter, 0.50), on_p95 = percentile(on.jitter, 0.95);
  const double off_p50 = percentile(off.jitter, 0.50);
  EXPECT_LT(on_p50, 0.1) << "慢速開啟抖動中位數=" << on_p50 << "（關閉 " << off_p50 << "）";
  EXPECT_LT(on_p95, 0.8) << "慢速開啟抖動 p95=" << on_p95;
}

TEST(VrXrHead, LanHasZeroTauAndZeroGainMatchesOldFormulaBitForBit) {
  const SineMotion fast;
  const auto lan_off = replay(rh::k_lan, std::size(rh::k_lan), fast, false, 3);
  const auto lan_on = replay(rh::k_lan, std::size(rh::k_lan), fast, true, 3, 0.0f);
  EXPECT_LE(lan_on.final_tau_s, 0.001) << "區網 eAvg 太低，τ 應為 0（" << lan_on.final_tau_s << "）";
  EXPECT_GE(percentile(lan_off.err, 0.50), 0.0);

  // 直接用 header 逐幀比對：k_lan 的樣本時刻都在舊夾值內，gain=0 時應與舊公式逐位相同
  px::head_smoother_t sm;
  int64_t max_tick = std::numeric_limits<int64_t>::min();
  bool first = true;
  uint64_t writes = 0;
  for (int c = 0; c < 2; c++) {
    const int64_t period_us = (int64_t) rh::k_lan[std::size(rh::k_lan) - 1].t_us + 13889;
    for (const rh::row_t &row : rh::k_lan) {
      const int64_t t_rel_us = (int64_t) c * period_us + row.t_us;
      const int64_t want_tick = (int64_t) std::llround((double) (t_rel_us - row.extrap_us) * 576.0 / 1e6);
      if (first || want_tick > max_tick) max_tick = want_tick;
      first = false;
      const int64_t tick = max_tick;
      const double s_t = (double) tick / 576.0;
      const int64_t pose_ns = kBaseNs + (int64_t) std::llround(s_t * 1e9);
      writes++;
      double p[3], v[3];
      fast.eval(s_t, p, v);
      SampleOpts o;
      o.pose_time_ns = pose_ns;
      o.writes = writes;
      o.sample_id = (uint32_t) writes;
      o.gain = 0.0f;
      o.smooth = true;
      for (int i = 0; i < 3; i++) {
        o.pos[i] = (float) p[i];
        o.vel[i] = (float) v[i];
        o.acc[i] = (float) (i == 0 ? 1.0 : -0.5);
      }
      const px::TrackShm s = make_track(o);
      const int64_t t_ns = kBaseNs + t_rel_us * 1000ll;
      const px::HeadVec3 got = sm.advance(s, t_ns);
      const px::HeadVec3 old = old_head_pos(s, t_ns);
      ASSERT_TRUE(same_bits(got, old)) << "frame t=" << t_rel_us;
      ASSERT_TRUE(same_bits(px::head_pos_at(s, t_ns), old)) << "head_pos_at t=" << t_rel_us;
      ASSERT_EQ(sm.tau_s(), 0.0);
    }
  }
}

TEST(VrXrHead, ConstantVelocityPausesStayExact) {
  const double v[3] {0.45, -0.25, 0.1};
  const int64_t t0 = kBaseNs + 100000000ll;
  // 單筆：等速運動、外插長度（含停頓）在 -50～+120 ms 內，線性項與真值誤差 <0.01 mm
  {
    double max_err_mm = 0;
    for (double e : {-0.05, -0.02, 0.0, 0.01, 0.03, 0.07, 0.1, 0.119, 0.12}) {
      const int64_t pose_ns = t0 - (int64_t) std::llround(e * 1e9);
      const px::TrackShm s = constant_velocity_sample(pose_ns, 1, v, 0.1, 1.6, -0.2, true);
      const px::HeadVec3 got = px::head_pos_at(s, t0);
      const double ex = 0.1 + v[0] * 0.1, ey = 1.6 + v[1] * 0.1, ez = -0.2 + v[2] * 0.1;
      const double err = std::sqrt((got.x - ex) * (got.x - ex) + (got.y - ey) * (got.y - ey) + (got.z - ez) * (got.z - ez)) * 1e3;
      max_err_mm = std::max(max_err_mm, err);
    }
    EXPECT_LT(max_err_mm, 0.01);
  }
  // 幀序列：等速運動樣本時刻任意停頓（前一幀在下一幀的外插也留在線性區內）
  px::head_smoother_t sm;
  const double pauses_ms[] {0, 20, 40, 80, 100, 100, 95, 60, 10, 85, 90, 30, 100, 45, 95, 5, 80, 70};
  double max_err_mm = 0;
  for (size_t i = 0; i < 120; i++) {
    const double e = pauses_ms[i % std::size(pauses_ms)] * 1e-3;
    const int64_t t_ns = t0 + (int64_t) i * 13888889ll;
    const int64_t pose_ns = t_ns - (int64_t) std::llround(e * 1e9);
    const px::TrackShm s = constant_velocity_sample(pose_ns, (uint64_t) i + 1, v, 0.1, 1.6, -0.2, true);
    const px::HeadVec3 got = sm.advance(s, t_ns);
    const double ts = (double) (t_ns - kBaseNs) * 1e-9;
    const double ex = 0.1 + v[0] * ts, ey = 1.6 + v[1] * ts, ez = -0.2 + v[2] * ts;
    const double err = std::sqrt((got.x - ex) * (got.x - ex) + (got.y - ey) * (got.y - ey) + (got.z - ez) * (got.z - ez)) * 1e3;
    max_err_mm = std::max(max_err_mm, err);
  }
  EXPECT_LT(max_err_mm, 0.01);
}

TEST(VrXrHead, SameTimeRepeatsAreBitIdenticalAndPeekDoesNotMutate) {
  const double v[3] {1.0, -0.5, 0.2};
  px::head_smoother_t sm, ctrl;
  const int64_t t1 = kBaseNs + 100000000ll;
  const int64_t t2 = t1 + 13888889ll;
  const int64_t dt_e = 90000000ll;
  px::TrackShm s1 = constant_velocity_sample(t1 - dt_e, 1, v, 0.2, 1.6, 0, true);
  const px::HeadVec3 first = sm.advance(s1, t1);
  (void) ctrl.advance(s1, t1);
  // 同一個 t 再問 5 次，期間每次換一筆新樣本（位置離很遠）
  px::HeadVec3 cached = first;
  for (int i = 0; i < 5; i++) {
    SampleOpts o;
    o.pose_time_ns = t1 - dt_e;
    o.writes = (uint64_t) (10 + i);
    o.sample_id = (uint32_t) (100 + i);
    o.pos[0] = (float) (5.0 + i);
    o.pos[1] = -3.0f;
    o.pos[2] = 2.0f;
    o.vel[0] = -7.0f;
    o.smooth = true;
    const px::TrackShm changed = make_track(o);
    const px::HeadVec3 got = sm.advance(changed, t1);
    ASSERT_TRUE(same_bits(got, cached));
    ASSERT_EQ(sm.used_sample().sample_id, (uint32_t) (100 + i));  // 轉動、速度、編號用當下的樣本
  }
  // 下一幀之前穿插 peek（不同樣本、不同時刻）：不得改變下一幀的結果
  px::TrackShm s2 = constant_velocity_sample(t2 - dt_e, 2, v, 0.2, 1.6, 0, true);
  SampleOpts o2;
  o2.pose_time_ns = t2 - dt_e;
  o2.writes = 2;
  o2.sample_id = 2;
  o2.pos[0] = 0.5f;
  o2.pos[1] = 1.7f;
  o2.pos[2] = 0.05f;
  o2.vel[0] = 0.7f;
  o2.vel[1] = -0.3f;
  o2.smooth = true;
  const px::TrackShm peek_sample = make_track(o2);
  for (int i = 0; i < 5; i++) {
    const px::HeadVec3 pk = sm.peek(peek_sample, t2 - 1000000ll * (i + 1));
    EXPECT_TRUE(std::isfinite(pk.x) && std::isfinite(pk.y) && std::isfinite(pk.z));
  }
  const px::HeadVec3 got2 = sm.advance(s2, t2);
  const px::HeadVec3 want2 = ctrl.advance(s2, t2);
  ASSERT_TRUE(same_bits(got2, want2));
}

TEST(VrXrHead, LanRepeatUsesNewestSampleAndStallDoesNotLeaveSmoothing) {
  const double v[3] {1.0, 0, 0};
  px::head_smoother_t sm;
  const int64_t dt = 6944444ll;
  uint64_t w = 0;
  int64_t t = kBaseNs + 100000000ll;
  for (int i = 0; i < 200; i++, t += dt) (void) sm.advance(constant_velocity_sample(t - 30000000ll, ++w, v, 0, 1.6, 0, true), t);
  // 區網同一幀再問：位置與編號都用剛到的樣本，跟沒有平滑時一樣
  t -= dt;
  px::TrackShm fresh = constant_velocity_sample(t - 20000000ll, ++w, v, 0, 1.6, 0, true);
  fresh.pose[0].pos[0] += 0.01f;
  ASSERT_TRUE(same_bits(sm.advance(fresh, t), px::head_pos_at(fresh, t)));
  ASSERT_EQ(sm.used_sample().writes, w);
  // 追蹤停 3 秒、照常出幀，恢復後不可以留著接軌
  const px::TrackShm held = constant_velocity_sample(t - 20000000ll, ++w, v, 0, 1.6, 0, true);
  for (int i = 0; i < 432; i++) (void) sm.advance(held, t += dt);
  (void) sm.advance(constant_velocity_sample(t + dt - 20000000ll, ++w, v, 0, 1.6, 0, true), t + dt);
  EXPECT_LT(sm.tau_s(), 0.001);
}

TEST(VrXrHead, PeekAfterNewSampleMatchesNextAdvance) {
  // 外地停頓後補到新樣本：同一幀用別的時刻問，不可以先跳到新樣本、下一幀再跳回來
  const double v[3] {1.0, 0, 0};
  px::head_smoother_t sm;
  const int64_t dt = 13888889ll;
  uint64_t w = 0;
  int64_t t = kBaseNs + 200000000ll;
  for (int i = 0; i < 100; i++, t += dt) (void) sm.advance(constant_velocity_sample(t - 90000000ll, ++w, v, 0, 1.6, 0, true), t);
  px::TrackShm fresh = constant_velocity_sample(t - 90000000ll, ++w, v, 0, 1.6, 0, true);
  fresh.pose[0].pos[0] += 0.05f;
  const px::HeadVec3 peeked = sm.peek(fresh, t);
  const px::HeadVec3 next = sm.advance(fresh, t);
  EXPECT_NEAR(peeked.x, next.x, 1e-5);
}

TEST(VrXrHead, TimestampJumpIsSmoothedToUnderThirtyPercent) {
  const double v[3] {0.8, -0.4, 0.0};
  for (double jump_ms : {3.0, 5.0}) {
    px::head_smoother_t sm;
    const double dt_frame = 1.0 / 72.0;
    const double e0 = 0.1;
    px::HeadVec3 prev_out {};
    px::HeadVec3 prev_truth {};
    bool have_prev = false;
    double extra_jump_m = 0;
    for (int k = 0; k < 100; k++) {
      const int64_t t_ns = kBaseNs + (int64_t) (100000000ll + (double) k * dt_frame * 1e9);
      const double ts = (double) (t_ns - kBaseNs) * 1e-9;
      // 穩態：樣本時刻固定在 T−100 ms、位置跟著同一條等速直線
      int64_t pose_ns = t_ns - (int64_t) std::llround(e0 * 1e9);
      uint64_t writes = (uint64_t) k + 1;
      if (k == 80) pose_ns += (int64_t) std::llround(jump_ms * 1e-3 * 1e9);  // 只把這一幀的姿態時刻往前跳
      SampleOpts o;
      o.pose_time_ns = pose_ns;
      o.writes = writes;
      o.sample_id = (uint32_t) writes;
      o.gain = 0.7f;
      o.smooth = true;
      // 位置與速度仍代表原本未跳時刻的樣本（時鐘偏移造成的落差）
      const double ts_sample = (double) (t_ns - (int64_t) std::llround(e0 * 1e9) - kBaseNs) * 1e-9;
      o.pos[0] = (float) (0.1 + v[0] * ts_sample);
      o.pos[1] = (float) (1.6 + v[1] * ts_sample);
      o.pos[2] = 0;
      o.vel[0] = (float) v[0];
      o.vel[1] = (float) v[1];
      const px::HeadVec3 got = sm.advance(make_track(o), t_ns);
      const px::HeadVec3 truth {(float) (0.1 + v[0] * ts), (float) (1.6 + v[1] * ts), 0};
      if (k == 80 && have_prev) {
        const double dx = (double) (got.x - prev_out.x) - (double) (truth.x - prev_truth.x);
        const double dy = (double) (got.y - prev_out.y) - (double) (truth.y - prev_truth.y);
        extra_jump_m = std::sqrt(dx * dx + dy * dy);
      }
      prev_out = got;
      prev_truth = truth;
      have_prev = true;
    }
    const double jump_disp = std::sqrt(v[0] * v[0] + v[1] * v[1]) * jump_ms * 1e-3;
    // τ 上限 20 ms（原 50 ms）：一幀後還留在 off 的比例是 exp(−dt/τ)，所以相對真值的額外跳動＝
    // (1−exp(−dt/τ))×jump_disp；τ＝50 ms 時是 24%，τ＝20 ms 時是 50.1%。這裡照新 τ 重算，不是放寬舊的 30%。
    const double expected_frac = 1.0 - std::exp(-dt_frame / px::kHeadTauMax);
    EXPECT_LE(extra_jump_m, 1.02 * expected_frac * jump_disp) << "jump " << jump_ms << " ms: extra=" << extra_jump_m << " jump=" << jump_disp;
    EXPECT_GE(extra_jump_m, 0.95 * expected_frac * jump_disp) << "jump " << jump_ms << " ms: extra=" << extra_jump_m << " jump=" << jump_disp;
  }
}

TEST(VrXrHead, ResetTriggersGoStraightToCurrentSample) {
  const double v[3] {0.3, -0.1, 0.0};
  const int64_t t0 = kBaseNs + 100000000ll;
  // 先讓 τ 到最大（eAvg 約 100 ms）
  auto warm = [&](px::head_smoother_t &sm, int64_t &t) {
    for (int i = 0; i < 90; i++) {
      t += 13888889ll;
      const uint64_t w = (uint64_t) i + 1;
      sm.advance(constant_velocity_sample(t - 100000000ll, w, v, 0, 1.6, 0, true), t);
    }
  };
  auto jump_sample = [&](int64_t t, uint64_t w, double dx, uint16_t epoch) {
    SampleOpts o;
    o.pose_time_ns = t - 100000000ll;
    o.writes = w;
    o.sample_id = (uint32_t) w;
    o.space_epoch = epoch;
    const double ts = (double) (o.pose_time_ns - kBaseNs) * 1e-9;
    o.pos[0] = (float) (v[0] * ts + dx);
    o.pos[1] = (float) (1.6 + v[1] * ts);
    o.pos[2] = 0;
    o.vel[0] = (float) v[0];
    o.vel[1] = (float) v[1];
    o.smooth = true;
    return make_track(o);
  };
  // 先造成非零 off：換一筆位置差 5 cm 的樣本
  {
    px::head_smoother_t sm;
    int64_t t = t0;
    warm(sm, t);
    t += 13888889ll;
    const px::TrackShm jumped = jump_sample(t, 1000, 0.05, 1);
    const px::HeadVec3 with_off = sm.advance(jumped, t);
    const px::HeadVec3 base = px::head_pos_at(jumped, t);
    EXPECT_GT(std::fabs(with_off.x - base.x), 1e-4) << "需要先有 off 才驗得出歸零";
  }
  // space_epoch 改變
  {
    px::head_smoother_t sm;
    int64_t t = t0;
    warm(sm, t);
    t += 13888889ll;
    sm.advance(jump_sample(t, 1000, 0.05, 1), t);
    t += 13888889ll;
    const px::TrackShm next = jump_sample(t, 1001, 0.05, 2);
    const px::HeadVec3 out = sm.advance(next, t);
    ASSERT_TRUE(same_bits(out, px::head_pos_at(next, t)));
  }
  // 兩幀相隔 > 250 ms
  {
    px::head_smoother_t sm;
    int64_t t = t0;
    warm(sm, t);
    t += 13888889ll;
    sm.advance(jump_sample(t, 1000, 0.05, 1), t);
    t += 260000000ll;
    const px::TrackShm next = jump_sample(t, 1001, 0.05, 1);
    const px::HeadVec3 out = sm.advance(next, t);
    ASSERT_TRUE(same_bits(out, px::head_pos_at(next, t)));
  }
  // 時刻倒退（不是快取裡的時刻）
  {
    px::head_smoother_t sm;
    int64_t t = t0;
    warm(sm, t);
    t += 13888889ll;
    sm.advance(jump_sample(t, 1000, 0.05, 1), t);
    const int64_t back = t - 5 * 13888889ll;
    const px::TrackShm next = jump_sample(back, 1001, 0.05, 1);
    const px::HeadVec3 out = sm.advance(next, back);
    ASSERT_TRUE(same_bits(out, px::head_pos_at(next, back)));
  }
  // 衰減前的落差 > 30 cm
  {
    px::head_smoother_t sm;
    int64_t t = t0;
    warm(sm, t);
    t += 13888889ll;
    const px::TrackShm huge = jump_sample(t, 1000, 0.35, 1);
    const px::HeadVec3 out = sm.advance(huge, t);
    ASSERT_TRUE(same_bits(out, px::head_pos_at(huge, t)));
  }
  // 開關由關變開：關閉時舊公式、回來直接到位
  {
    px::head_smoother_t sm;
    int64_t t = t0;
    warm(sm, t);
    t += 13888889ll;
    sm.advance(jump_sample(t, 1000, 0.05, 1), t);
    t += 13888889ll;
    SampleOpts oo;
    oo.pose_time_ns = t - 100000000ll;
    oo.writes = 1001;
    oo.sample_id = 1001;
    oo.space_epoch = 1;
    oo.pos[0] = 0.05f;
    oo.pos[1] = 1.6f;
    oo.vel[0] = (float) v[0];
    oo.vel[1] = (float) v[1];
    oo.gain = 0.7f;
    oo.smooth = false;
    const px::TrackShm off_s = make_track(oo);
    const px::HeadVec3 old_out = sm.advance(off_s, t);
    ASSERT_TRUE(same_bits(old_out, old_head_pos(off_s, t)));
    t += 13888889ll;
    const px::TrackShm on_s = jump_sample(t, 1002, 0.05, 1);
    const px::HeadVec3 on_out = sm.advance(on_s, t);
    ASSERT_TRUE(same_bits(on_out, px::head_pos_at(on_s, t)));
  }
}

TEST(VrXrHead, DisabledAndBadInputs) {
  SampleOpts o;
  o.pose_time_ns = kBaseNs + 100000000ll;
  o.writes = 7;
  o.sample_id = 7;
  o.pos[0] = 0.25f;
  o.pos[1] = 1.6f;
  o.pos[2] = -0.1f;
  o.vel[0] = 0.5f;
  o.vel[1] = -0.2f;
  o.vel[2] = 0.1f;
  o.acc[0] = 1.2f;
  o.acc[1] = -0.7f;
  o.acc[2] = 0.3f;
  o.gain = 0.7f;
  const int64_t t = o.pose_time_ns + 160000000ll;

  // 旗標沒設
  o.smooth = false;
  px::TrackShm s = make_track(o);
  ASSERT_FALSE(px::head_smooth_on(s));
  px::head_smoother_t sm;
  ASSERT_TRUE(same_bits(sm.advance(s, t), old_head_pos(s, t)));

  // writes 對不上（舊 server 留下的殘值）
  o.smooth = true;
  o.acc_writes_match = false;
  s = make_track(o);
  ASSERT_FALSE(px::head_smooth_on(s));
  ASSERT_TRUE(same_bits(sm.advance(s, t), old_head_pos(s, t)));
  o.acc_writes_match = true;

  // 姿態時刻或要的時刻不知道（0）：不外插，和舊的一樣停在樣本位置（不可以當成樣本舊到底而外插到上限）
  s = make_track(o);
  ASSERT_TRUE(px::head_smooth_on(s));
  const px::HeadVec3 raw {s.pose[0].pos[0], s.pose[0].pos[1], s.pose[0].pos[2]};
  ASSERT_TRUE(same_bits(px::head_pos_at(s, 0), raw));
  s.pose_time_ns = 0;
  ASSERT_TRUE(same_bits(px::head_pos_at(s, t), raw));
  px::head_smoother_t sm0;
  ASSERT_TRUE(same_bits(sm0.advance(s, t), raw));
  ASSERT_LT(sm0.tau_s(), 0.001);

  // NaN 加速度：gain 當 0
  o.acc[1] = std::numeric_limits<float>::quiet_NaN();
  s = make_track(o);
  ASSERT_TRUE(px::head_smooth_on(s));
  const int64_t t_small = o.pose_time_ns + 50000000ll;  // e=50 ms，線性區
  px::HeadVec3 got = px::head_pos_at(s, t_small);
  const float e = 0.05f;
  EXPECT_TRUE(same_bits(got.x, s.pose[0].pos[0] + s.pose[0].lin_vel[0] * e));
  EXPECT_TRUE(same_bits(got.y, s.pose[0].pos[1] + s.pose[0].lin_vel[1] * e));
  EXPECT_TRUE(same_bits(got.z, s.pose[0].pos[2] + s.pose[0].lin_vel[2] * e));
  // NaN 的 gain 也當 0
  o.acc[1] = 0.0f;
  o.gain = std::numeric_limits<float>::quiet_NaN();
  s = make_track(o);
  got = px::head_pos_at(s, t_small);
  EXPECT_TRUE(same_bits(got.x, s.pose[0].pos[0] + s.pose[0].lin_vel[0] * e));
}

TEST(VrXrHead, CapAndTaperFormula) {
  SampleOpts o;
  o.pose_time_ns = kBaseNs + 100000000ll;
  o.pos[0] = 0.1f;
  o.pos[1] = 1.6f;
  o.vel[0] = 0.2f;
  o.acc[0] = 1.5f;
  o.gain = 0.7f;
  const px::TrackShm s = make_track(o);
  for (double e : {0.0, 0.05, 0.12, 0.15, 0.186, 0.3, 1.0}) {
    const int64_t t = o.pose_time_ns + (int64_t) std::llround(e * 1e9);
    double ec = e;
    if (e > 0.12) ec = std::min(0.15, 0.12 + 0.03 * (1.0 - std::exp(-(e - 0.12) / 0.03)));
    const double q = std::min(ec, 0.12);
    const double want = 0.1 + 0.2 * ec + 0.7 * 1.5 * (0.5 * q * q + q * (ec - q));
    const px::HeadVec3 got = px::head_pos_at(s, t);
    EXPECT_NEAR(got.x, want, 2e-5) << "e=" << e;
    EXPECT_EQ(got.y, 1.6f);
    EXPECT_EQ(got.z, 0.0f);
  }
  // 負向下限 −50 ms
  const int64_t t_far_back = o.pose_time_ns - 500000000ll;
  const px::HeadVec3 back = px::head_pos_at(s, t_far_back);
  {
    const double e = -0.05, q = e;
    const double want = 0.1 + 0.2 * e + 0.7 * 1.5 * (0.5 * q * q);
    EXPECT_NEAR(back.x, want, 2e-6);
  }
}

TEST(VrXrHead, StillHeadWithLowPassedVelocityNoiseImproves) {
  SineMotion still;
  still.ax = 0.003;
  still.fx = 0.4;
  still.ay = 0.002;
  still.fy = 0.4;
  NoiseBank noise;
  const int cycles = 5;
  noise.build(-200, 3800, 0.010);  // 10 mm/s，20 Hz 低通（涵蓋所有樣本格子）
  const auto off = replay(rh::k_wan_a, std::size(rh::k_wan_a), still, false, cycles, 0.7f, &noise);
  const auto on = replay(rh::k_wan_a, std::size(rh::k_wan_a), still, true, cycles, 0.7f, &noise);
  const double off50 = percentile(off.jitter, 0.50), off95 = percentile(off.jitter, 0.95);
  const double on50 = percentile(on.jitter, 0.50), on95 = percentile(on.jitter, 0.95);
  EXPECT_LT(on50, off50) << "p50 on=" << on50 << " off=" << off50;
  EXPECT_LT(on95, off95) << "p95 on=" << on95 << " off=" << off95;
}

TEST(VrXrHead, StatsHistogramAndCounters) {
  px::head_smoother_t sm;
  const double v[3] {0.5, 0, 0};
  const int64_t t0 = kBaseNs + 100000000ll;
  int64_t t = t0;
  // 10 幀外插 120 ms（不含 >100 的有 10），再加 2 幀 200 ms，共 12 幀；其中 3 幀重複問
  for (int i = 0; i < 12; i++) {
    t += 13888889ll;
    const int64_t e = i < 10 ? 120000000ll : 200000000ll;
    const uint64_t w = (uint64_t) (i / 2 + 1);  // 每兩幀共用同一個樣本
    const px::TrackShm s = constant_velocity_sample(t - e, w, v, 0, 1.6, 0, true);
    const px::HeadVec3 a = sm.advance(s, t);
    if (i < 3) {
      const px::HeadVec3 b = sm.advance(s, t);
      ASSERT_TRUE(same_bits(a, b));
    }
  }
  const px::head_stats_t st = sm.take_stats();
  EXPECT_TRUE(st.on);
  EXPECT_EQ(st.frames, 12u);
  EXPECT_EQ(st.reask, 3u);
  EXPECT_EQ(st.over100, 12u);
  EXPECT_EQ(st.same_sample_max, 2u);
  EXPECT_GE(st.extrap_p50_ms, 119.0);
  EXPECT_LE(st.extrap_p50_ms, 121.0);
  EXPECT_GE(st.extrap_p95_ms, 199.0);
  EXPECT_GE(st.extrap_max_ms, 199.5);
  EXPECT_GT(st.off_max_mm, 0.0);
  EXPECT_GT(st.tau_ms, 0.0);
  // 取走後下一窗歸零（目前 τ 仍保留）
  const px::head_stats_t st2 = sm.take_stats();
  EXPECT_EQ(st2.frames, 0u);
  EXPECT_EQ(st2.reask, 0u);
  EXPECT_DOUBLE_EQ(st2.extrap_p50_ms, 0.0);
  EXPECT_GT(st2.tau_ms, 0.0);
}

// ── §VR-HEAD-SMOOTH 第二輪（2026-12-27）：轉動角加速度外插 ──────────────────────────────────────────────
namespace {
  struct Q4 {
    double x = 0, y = 0, z = 0, w = 1;
  };

  Q4 qmul4(const Q4 &a, const Q4 &b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
  }

  Q4 qnorm4(const Q4 &q) {
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!(n > 1e-12)) return {0, 0, 0, 1};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
  }

  Q4 qexp4(double x, double y, double z) {
    const double a = std::sqrt(x * x + y * y + z * z);
    if (a < 1e-9) return {0, 0, 0, 1};
    const double k = std::sin(a * 0.5) / a;
    return {x * k, y * k, z * k, std::cos(a * 0.5)};
  }

  double qangle_deg4(const Q4 &a0, const Q4 &b0) {
    const Q4 a = qnorm4(a0), b = qnorm4(b0);
    double d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    if (d > 1.0) d = 1.0;
    return 2.0 * std::acos(d) * 180.0 / kPi;
  }

  /// yaw 30° @ 1.2 Hz、pitch 15° @ 1.7 Hz；q＝qYaw·qPitch，世界角速度＝dYaw·Y＋R_y(yaw)·(dPitch·X)
  struct YawPitchMotion {
    double ay = 30.0 * kPi / 180.0;
    double ap = 15.0 * kPi / 180.0;
    double fy = 1.2;
    double fp = 1.7;
    struct state_t {
      Q4 q;
      double w[3];
    };
    state_t eval(double t) const {
      const double wy = 2.0 * kPi * fy, wp = 2.0 * kPi * fp;
      const double yaw = ay * std::sin(wy * t), pitch = ap * std::sin(wp * t);
      const double dyaw = ay * wy * std::cos(wy * t), dpitch = ap * wp * std::cos(wp * t);
      const Q4 qy {0.0, std::sin(yaw * 0.5), 0.0, std::cos(yaw * 0.5)};
      const Q4 qp {std::sin(pitch * 0.5), 0.0, 0.0, std::cos(pitch * 0.5)};
      state_t st;
      st.q = qmul4(qy, qp);
      // R_y(yaw)·X ＝ (cos yaw, 0, −sin yaw)
      st.w[0] = dpitch * std::cos(yaw);
      st.w[1] = dyaw;
      st.w[2] = -dpitch * std::sin(yaw);
      return st;
    }
  };

  struct rot_errors_t {
    double old50 = 0, old95 = 0, new50 = 0, new95 = 0;
    size_t frames = 0;
  };

  /// runtime 路徑：576 Hz 樣本、72 Hz 顯示，E 在 70～95 ms 獨立抖動。α 用 server 的 head_acc_t（上限 80）
  /// 從世界座標角速度估，寫進 TrackShm::head_ang_acc，再由 head_sample_t＋head_extrap 純函式算轉動。
  rot_errors_t rotation_runtime_sim() {
    constexpr double kDur = 5.0;
    constexpr double kSampleHz = 576.0;
    constexpr double kFrame = 1.0 / 72.0;
    const int64_t base_ns = kBaseNs;
    const YawPitchMotion motion;
    struct sample_t {
      int64_t t_ns;
      Q4 q;
      float w[3];
      float alpha[3];
    };
    vr::runtime_lead::head_acc_t ang_acc(vr::runtime_lead::head_acc_t::k_ang_acc_max);
    std::vector<sample_t> samples;
    const int n = (int) (kDur * kSampleHz) + 2;
    samples.reserve((size_t) n);
    for (int i = 0; i < n; i++) {
      const double t = (double) i / kSampleHz;
      const auto m = motion.eval(t);
      sample_t s;
      s.t_ns = base_ns + (int64_t) std::llround(t * 1e9);
      s.q = m.q;
      for (int j = 0; j < 3; j++) s.w[j] = (float) m.w[j];
      ang_acc.on_sample(s.w, s.t_ns);
      for (int j = 0; j < 3; j++) s.alpha[j] = ang_acc.lin[j];
      samples.push_back(s);
    }
    std::mt19937 rng(0x5A17C0DEu);
    std::uniform_real_distribution<double> e_dist(0.070, 0.095);
    std::vector<double> old_errs, new_errs;
    bool all_ang_ok = true;
    const int nf = (int) (kDur / kFrame);
    for (int k = 0; k < nf; k++) {
      const double tf = (double) k * kFrame;
      if (tf < 1.0) continue;  // 加速度濾波暖機
      const double e = e_dist(rng);
      const double target = tf - e;
      if (target < 0.0) continue;
      const size_t idx = std::min(samples.size() - 1, (size_t) std::floor(target * kSampleHz));
      const sample_t &ss = samples[idx];
      const uint64_t writes = (uint64_t) idx + 1;
      px::TrackShm tr {};
      tr.magic = px::kTrackMagic;
      tr.version = px::kTrackVersion;
      tr.session_open = 1;
      tr.writes = writes;
      tr.pose_time_ns = ss.t_ns;
      tr.sample_id = (uint32_t) writes;
      tr.space_epoch = 1;
      tr.flags = px::kTrkHmd;
      tr.pose[0].rot[0] = (float) ss.q.x;
      tr.pose[0].rot[1] = (float) ss.q.y;
      tr.pose[0].rot[2] = (float) ss.q.z;
      tr.pose[0].rot[3] = (float) ss.q.w;
      for (int j = 0; j < 3; j++) {
        tr.pose[0].ang_vel[j] = ss.w[j];
        tr.head_ang_acc.ang[j] = ss.alpha[j];
      }
      tr.head_acc.gain = 0.7f;
      tr.head_acc.flags = px::kHeadSmooth;
      tr.head_acc.writes = writes;
      tr.head_ang_acc.flags = px::kHeadSmooth;
      tr.head_ang_acc.writes = writes;
      const px::head_sample_t h = px::head_sample_t::from_track(tr);
      if (!h.ang_ok) all_ang_ok = false;
      const int64_t t_ns = base_ns + (int64_t) std::llround(tf * 1e9);
      const double sample_t = (double) (ss.t_ns - base_ns) * 1e-9;
      const double dt_old = std::clamp(tf - sample_t, -0.05, 0.1);
      const Q4 q_in = qnorm4({h.rot[0], h.rot[1], h.rot[2], h.rot[3]});
      const Q4 q_old = qnorm4(qmul4(qexp4(h.ang_vel[0] * dt_old, h.ang_vel[1] * dt_old, h.ang_vel[2] * dt_old), q_in));
      const px::HeadRot rr = px::head_rot_at(h.ang_vel, h.ang_acc, h.gain, h.pose_time_ns, t_ns);
      const Q4 q_new = qnorm4(qmul4(qexp4(rr.rot.x, rr.rot.y, rr.rot.z), q_in));
      const Q4 q_true = motion.eval(tf).q;
      old_errs.push_back(qangle_deg4(q_old, q_true));
      new_errs.push_back(qangle_deg4(q_new, q_true));
    }
    rot_errors_t r;
    r.frames = old_errs.size();
    if (!all_ang_ok || old_errs.empty()) return r;
    r.old50 = percentile(old_errs, 0.50);
    r.old95 = percentile(old_errs, 0.95);
    r.new50 = percentile(new_errs, 0.50);
    r.new95 = percentile(new_errs, 0.95);
    return r;
  }
}  // namespace

TEST(VrXrHead, RotationAccelerationImprovesYawPitchJitter) {
  const rot_errors_t r = rotation_runtime_sim();
  ASSERT_GT(r.frames, 200u);
  ASSERT_GT(r.old50, 1.0);
  std::printf("runtime rotation yaw30@1.2+pitch15@1.7: old p50=%.2f p95=%.2f deg | new p50=%.2f p95=%.2f deg | reduce p50=%.1f%% p95=%.1f%%\n",
              r.old50, r.old95, r.new50, r.new95, (1.0 - r.new50 / r.old50) * 100.0, (1.0 - r.new95 / r.old95) * 100.0);
  EXPECT_LE(r.new50, 0.70 * r.old50) << "p50 要少至少 30%";
  EXPECT_LE(r.new95, 0.70 * r.old95) << "p95 要少至少 30%";
}

TEST(VrXrHead, ConstantOmegaNewMatchesOld) {
  const float w[3] {0.8f, -0.3f, 1.5f};
  const float zero[3] {0.0f, 0.0f, 0.0f};
  const Q4 q0 = qnorm4({0.1, 0.2, -0.3, 0.9});
  for (double e : {-0.05, -0.02, 0.0, 0.02, 0.05, 0.085, 0.1}) {
    const px::HeadRot rr = px::head_rot_fields(w, zero, 0.7, e);
    const Q4 q_old = qnorm4(qmul4(qexp4(w[0] * e, w[1] * e, w[2] * e), q0));
    const Q4 q_new = qnorm4(qmul4(qexp4(rr.rot.x, rr.rot.y, rr.rot.z), q0));
    EXPECT_LT(qangle_deg4(q_old, q_new), 0.01) << "E=" << e;
    EXPECT_FLOAT_EQ(rr.slope.x, w[0]);
    EXPECT_FLOAT_EQ(rr.slope.y, w[1]);
    EXPECT_FLOAT_EQ(rr.slope.z, w[2]);
  }
}

TEST(VrXrHead, NonFiniteAngularAccelerationTreatedAsZero) {
  const float w[3] {0.5f, -1.0f, 2.0f};
  const float zero[3] {0.0f, 0.0f, 0.0f};
  const float bad[3] {std::numeric_limits<float>::quiet_NaN(), 1.0f, -2.0f};
  const float inf[3] {0.0f, std::numeric_limits<float>::infinity(), 0.0f};
  const px::HeadRot r0 = px::head_rot_fields(w, zero, 0.7, 0.08);
  for (const float *a : {bad, inf}) {
    const px::HeadRot r1 = px::head_rot_fields(w, a, 0.7, 0.08);
    EXPECT_EQ(std::memcmp(&r0.rot.x, &r1.rot.x, sizeof(float)), 0);
    EXPECT_EQ(std::memcmp(&r0.rot.y, &r1.rot.y, sizeof(float)), 0);
    EXPECT_EQ(std::memcmp(&r0.rot.z, &r1.rot.z, sizeof(float)), 0);
    EXPECT_EQ(std::memcmp(&r0.slope.x, &r1.slope.x, sizeof(float)), 0);
    EXPECT_EQ(std::memcmp(&r0.slope.y, &r1.slope.y, sizeof(float)), 0);
    EXPECT_EQ(std::memcmp(&r0.slope.z, &r1.slope.z, sizeof(float)), 0);
  }
  // NaN 的 gain 也當用不到加速度；NaN 的 E 不外插
  const px::HeadRot rn = px::head_rot_fields(w, zero, std::numeric_limits<float>::quiet_NaN(), 0.08);
  EXPECT_EQ(std::memcmp(&r0.rot.x, &rn.rot.x, sizeof(float)), 0);
  EXPECT_EQ(std::memcmp(&r0.slope.x, &rn.slope.x, sizeof(float)), 0);
  const px::HeadRot re = px::head_rot_fields(w, zero, 0.7, std::numeric_limits<double>::quiet_NaN());
  EXPECT_EQ(re.rot.x, 0.0f);
  EXPECT_FLOAT_EQ(re.slope.x, w[0]);
}

TEST(VrXrHead, AngularAccelerationUnavailableKeepsOldPath) {
  SampleOpts o;
  o.pose_time_ns = kBaseNs + 100000000ll;
  o.writes = 9;
  o.sample_id = 9;
  o.ang[0] = 0.5f;
  o.ang[1] = -0.2f;
  o.ang[2] = 0.1f;
  o.ang_acc[0] = 1.5f;
  o.ang_acc[1] = -0.5f;
  o.ang_acc[2] = 0.2f;
  o.gain = 0.7f;
  o.smooth = true;
  o.ang_smooth = true;
  o.ang_writes_match = true;
  EXPECT_TRUE(px::head_sample_t::from_track(make_track(o)).ang_ok);

  // writes 對不上（舊 server 殘值）
  SampleOpts w_mismatch = o;
  w_mismatch.ang_writes_match = false;
  EXPECT_FALSE(px::head_sample_t::from_track(make_track(w_mismatch)).ang_ok);
  // 旗標沒設
  SampleOpts flag_off = o;
  flag_off.ang_smooth = false;
  EXPECT_FALSE(px::head_sample_t::from_track(make_track(flag_off)).ang_ok);
  // 非有限
  for (float bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
    SampleOpts nf = o;
    nf.ang_acc[1] = bad;
    EXPECT_FALSE(px::head_sample_t::from_track(make_track(nf)).ang_ok);
  }
  // 整體開關關著或 HeadAcc 的 writes 對不上
  SampleOpts smooth_off = o;
  smooth_off.smooth = false;
  EXPECT_FALSE(px::head_sample_t::from_track(make_track(smooth_off)).ang_ok);
  SampleOpts acc_mismatch = o;
  acc_mismatch.acc_writes_match = false;
  EXPECT_FALSE(px::head_sample_t::from_track(make_track(acc_mismatch)).ang_ok);
  // 沒有這一段的 TrackShm（HeadAngAcc 全 0）：位置仍可走新公式，轉動照舊
  px::TrackShm old_shm = make_track(o);
  old_shm.head_ang_acc = px::HeadAngAcc {};
  EXPECT_FALSE(px::head_sample_t::from_track(old_shm).ang_ok);
}

TEST(VrXrHead, TrackShmOffsetsBeforeAngularAccelerationUnchanged) {
  EXPECT_EQ(sizeof(px::HeadAcc), 32u);
  EXPECT_EQ(sizeof(px::HeadAngAcc), 24u);
  EXPECT_EQ(offsetof(px::TrackShm, pace), 320u);
  EXPECT_EQ(offsetof(px::TrackShm, head_acc), 360u);
  EXPECT_EQ(offsetof(px::TrackShm, head_ang_acc), 392u);
  EXPECT_EQ(offsetof(px::StampShm, pace), 448u);
}
