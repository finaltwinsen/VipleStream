/**
 * @file tests/unit/test_pose_recover.cpp
 * @brief VipleStream §VR-RECOVER-SMOOTH（2026-12-07）：上行停頓恢復後，控制器回報的速度不再瞬間衝高。
 *
 * 2026-12-07 配戴（桌球，家用 Wi-Fi＋頭盔熱點同一顆無線電）：最快的四顆球（11～21 m/s，平常約 6.3）都在上行停頓恢復後
 * 4～5 ms 擊出，空窗 42.4／54.9／58.4／76.2 ms。這裡照 tracking.cpp 的順序（ctrl_predictor_t → stale_blender_t 的 coast）
 * 模擬一次揮拍中間的停頓，遊戲每 1/144 s 取一次「現在＋預測時間」的姿態，比對：
 *   - 恢復後 60 ms 內遊戲看到的拍子速度（API 的速度與相鄰兩格位置差分）比沒有空窗的同一次揮拍多出多少；
 *   - 恢復 100 ms 之後顯示位置已經回到沒有空窗時的軌跡（手不會因此晚超過約 0.1 秒）；
 *   - 沒有停頓時輸出和舊版逐位元相同。
 * pose_policy.h 是純標頭（只依賴 vr_math.h），獨立編譯：scripts/ut/ut_build.cmd test_pose_recover
 */
#include "../tests_common.h"

#include <src/platform/windows/steamvr_driver/pose_policy.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

#include <src/vr/vr_ipc_abi.h>

namespace {
  namespace vm = vrdrv::math;

  struct sim_cfg_t {
    double gap_ms = 0.0;  ///< 0＝沒有停頓（對照組）
    bool batch = false;  ///< true＝空窗裡的樣本晚到、空窗結束時一次全到；false＝掉了
    bool smooth = true;  ///< §VR-RECOVER-SMOOTH 開（false＝這項修正之前）
    double vpeak = 6.0;  ///< 揮拍的峰值速度（m/s）
    double gap_lead_s = 0.010;  ///< 揮拍開始後多久進入空窗
  };

  struct frame_t {
    double t = 0.0;
    double disp = 0.0;  ///< 遊戲看到的拍子位置（SteamVR 外插到 現在＋預測時間）
    double api_v = 0.0;  ///< 遊戲從 API 拿到的速度
  };

  struct sim_out_t {
    std::vector<frame_t> frames;
    double recover_t = -1.0;  ///< 空窗後第一筆樣本到達的時刻
    double jump_mm = 0.0;
    double recover_ms = 0.0;
  };

  constexpr double kPi = 3.14159265358979323846;
  constexpr int64_t kQpf = 10'000'000;
  constexpr double kSampleDt = 1.0 / 576.0;
  constexpr double kAhead = 0.024;  ///< 頭盔把姿態預測到多久之後（樣本的目標時刻＝取樣＋這個值）
  constexpr double kUplink = 0.005;
  constexpr double kHorizon = 0.040;  ///< SteamVR 替遊戲預測姿態的時間
  constexpr double kFrame = 1.0 / 144.0;
  constexpr double kSwingStart = 0.300;
  constexpr double kSwingLen = 0.160;
  constexpr double kV0 = 0.5;

  /// 揮拍：kV0 起、sin² 加速到 vpeak 再降回 kV0（峰值加速度約 (vpeak − kV0)·π／kSwingLen ≈ 108 m/s²）
  double v_at(double t, double vp) {
    if (t <= kSwingStart || t >= kSwingStart + kSwingLen) {
      return kV0;
    }
    const double s = std::sin(kPi * (t - kSwingStart) / kSwingLen);
    return kV0 + (vp - kV0) * s * s;
  }

  double x_at(double t, double vp) {
    double x = kV0 * t;
    const double u = std::clamp((t - kSwingStart) / kSwingLen, 0.0, 1.0);
    x += (vp - kV0) * kSwingLen * (u / 2.0 - std::sin(2.0 * kPi * u) / (4.0 * kPi));
    return x;
  }

  /// 每一筆樣本固定的速度雜訊（±0.15 m/s；對照組與測試組同一筆樣本拿到同一個值）
  double noise(int64_t idx) {
    const uint32_t h = (uint32_t) (idx * 2654435761u) >> 8;
    return ((double) (h % 1000) / 1000.0 - 0.5) * 0.3;
  }

  sim_out_t simulate(const sim_cfg_t &c) {
    sim_out_t out;
    vrdrv::ctrl_predictor_t pred;
    vrdrv::stale_blender_t bl;
    pred.recover_smooth = c.smooth;
    bl.coast_recover_vmax = c.smooth ? vrdrv::k_coast_recover_vmax : 0.0;

    const double gap_start = kSwingStart + c.gap_lead_s;
    const double gap_end = gap_start + c.gap_ms / 1000.0;
    int64_t next_idx = 0;
    double last_fresh_arrival = -1.0, last_target = 0.0, next_wake = 1e9, next_frame = 0.0;
    bool have_rep = false, gap_seen = false;
    double rep_t = 0, rep_off = 0, rep_pos = 0, rep_vel = 0;
    std::vector<int64_t> held;

    auto step = [&](double now, bool fresh, int64_t idx) {
      float pos[3] = {0, 0, 0}, rot[4] = {0, 0, 0, 1}, vel[3] = {0, 0, 0}, ang[3] = {0, 0, 0};
      const int64_t now_qpc = (int64_t) std::llround(now * (double) kQpf);
      if (fresh) {
        const double ts = idx * kSampleDt;
        last_target = ts + kAhead;
        last_fresh_arrival = now;
        pos[0] = (float) x_at(last_target, c.vpeak);
        vel[0] = (float) (v_at(last_target, c.vpeak) + noise(idx));
      }
      vrdrv::pose_policy_in_t in;
      in.age_us = (int64_t) std::llround((now - last_fresh_arrival) * 1e6);
      in.zero_vel_us = 25000;
      in.stale_blend = true;
      in.stale_coast = true;
      in.ctrl_offset = true;
      in.raw_off_s = last_target - now;
      const auto p = vrdrv::decide_pose_policy(in);
      if (!fresh && !p.stale) {
        next_wake = now + 0.026;
        return;
      }
      if (fresh) {
        const int64_t tgt_qpc = (int64_t) std::llround(last_target * (double) kQpf);
        pred.on_fresh(pos, rot, vel, ang, tgt_qpc, vrdrv::steamvr_extrap_s(kHorizon, p.ctrl_off_s), false, now_qpc, kQpf);
      }
      pred.apply(pos, rot, vel, ang);
      const auto o = bl.process(fresh, pos, rot, vel, ang, p, p.ctrl_off_s, now_qpc, kQpf, kHorizon, -1.0, in.raw_off_s, 0.3);
      if (o.log_recover) {
        out.jump_mm = o.recover_jump_mm;
        out.recover_ms = o.recover_ms;
      }
      rep_t = now;
      rep_off = o.off_s;
      rep_pos = o.pos.x;
      rep_vel = o.lin_vel.x;
      have_rep = true;
      next_wake = now + (p.stale ? 0.005 : 0.026) + 0.0002;
    };

    for (int s = 0; s < 8000; ++s) {  // 0.1 ms 步進、0.8 s
      const double now = s * 0.0001;
      std::vector<int64_t> arrivals;
      while (next_idx * kSampleDt + kUplink <= now + 1e-9) {
        const double ts = next_idx * kSampleDt;
        const bool in_gap = c.gap_ms > 0.0 && ts >= gap_start && ts < gap_end;
        if (!in_gap && held.empty()) {
          arrivals.push_back(next_idx);
        } else if (c.batch) {  // 空窗裡、或前面還積著（先進先出：新的排在積著的後面）
          held.push_back(next_idx);
        }
        ++next_idx;
      }
      // 晚到的樣本在空窗結束時陸續湧進（每 0.1 ms 一筆，約為平常的 17 倍速），舊的在前
      if (!held.empty() && now + 1e-9 >= gap_end + kUplink) {
        arrivals.insert(arrivals.begin(), held.front());
        held.erase(held.begin());
      }
      if (c.gap_ms > 0.0 && !gap_seen && !arrivals.empty() && now >= gap_end) {
        gap_seen = true;
        out.recover_t = now;
      }
      // driver 每次醒來只讀最新的一筆（tracking.cpp 的 read_latest_tracking）
      if (!arrivals.empty()) {
        step(now, true, arrivals.back());
      }
      if (arrivals.empty() && last_fresh_arrival >= 0.0 && now + 1e-9 >= next_wake) {
        step(now, false, 0);
      }
      if (have_rep && now + 1e-9 >= next_frame) {
        next_frame += kFrame;
        const double tau = now + kHorizon;
        frame_t f;
        f.t = now;
        f.disp = rep_pos + rep_vel * (tau - (rep_t + rep_off));
        f.api_v = rep_vel;
        out.frames.push_back(f);
      }
    }
    return out;
  }

  struct window_t {
    double api_peak = 0.0;
    double diff_peak = 0.0;
  };

  /// [t0, t1) 內的 API 速度峰值與相鄰兩格位置差分的峰值
  window_t peaks(const std::vector<frame_t> &fr, double t0, double t1) {
    window_t w;
    for (size_t i = 1; i < fr.size(); ++i) {
      if (fr[i].t < t0 || fr[i].t >= t1) {
        continue;
      }
      w.api_peak = (std::max)(w.api_peak, std::abs(fr[i].api_v));
      w.diff_peak = (std::max)(w.diff_peak, std::abs(fr[i].disp - fr[i - 1].disp) / (fr[i].t - fr[i - 1].t));
    }
    return w;
  }

  /// [t0, t1) 內和對照組的顯示位置最大差（mm）。兩組的格子時刻相同（同一個起點、同一個週期）
  double max_dev_mm(const std::vector<frame_t> &a, const std::vector<frame_t> &b, double t0, double t1) {
    double m = 0.0;
    const size_t n = (std::min)(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
      if (a[i].t >= t0 && a[i].t < t1) {
        m = (std::max)(m, std::abs(a[i].disp - b[i].disp) * 1000.0);
      }
    }
    return m;
  }
}  // namespace

TEST(PoseRecoverSmooth, RecoverDurationFollowsJump) {
  EXPECT_DOUBLE_EQ(vrdrv::coast_recover_s(0.0229, 1.0), 0.040);  // 配戴最大的那一顆球：落差 22.9 mm，照舊 40 ms
  EXPECT_NEAR(vrdrv::coast_recover_s(0.070, 1.0), 0.070, 1e-12);
  EXPECT_DOUBLE_EQ(vrdrv::coast_recover_s(0.2535, 1.0), 0.100);  // 配戴最大的落差 253 mm：100 ms（原本 40 ms＝多 6.3 m/s）
  EXPECT_DOUBLE_EQ(vrdrv::coast_recover_s(0.2535, 0.0), 0.040);  // 關掉＝舊行為
  EXPECT_DOUBLE_EQ(vrdrv::coast_recover_s(NAN, 1.0), 0.040);
}

TEST(PoseRecoverSmooth, PredictorRampsAccelerationAfterArrivalGap) {
  float pos[3] = {0, 0, 0}, rot[4] = {0, 0, 0, 1}, ang[3] = {0, 0, 0};
  const int64_t ms = kQpf / 1000;
  int64_t now = 0, tgt = 0;
  double v = 0.0;
  // 每一筆樣本的時刻比上一筆晚 2 ms（停頓時樣本是晚到，不是沒有）
  auto feed = [&](vrdrv::ctrl_predictor_t &pr, double dv) {
    float vel[3] = {(float) v, 0, 0};
    pr.on_fresh(pos, rot, vel, ang, tgt + 24 * ms, 0.020, false, now, kQpf);
    v += dv;
    tgt += 2 * ms;
  };

  // 加速中（100 m/s²）：停頓 40 ms 之後 20 ms 內不加 a·K，60 ms 加回
  vrdrv::ctrl_predictor_t p;
  for (int i = 0; i < 100; ++i, now += 2 * ms) {
    feed(p, 0.2);
  }
  EXPECT_DOUBLE_EQ(p.acc_weight(), 1.0);
  now += 40 * ms;
  feed(p, 0.2);
  EXPECT_DOUBLE_EQ(p.acc_weight(), 0.0);
  now += 19 * ms;
  feed(p, 0.2);
  EXPECT_DOUBLE_EQ(p.acc_weight(), 0.0);
  now += 21 * ms;  // 恢復後 40 ms：權重 0.5；a·K＝100×0.02×0.5＝1 m/s，剛好在上限
  feed(p, 0.2);
  EXPECT_GT(p.acc_weight(), 0.0);
  EXPECT_LE(p.acc_weight(), 0.5 + 1e-6);
  now += 21 * ms;
  feed(p, 0.2);
  EXPECT_DOUBLE_EQ(p.acc_weight(), 1.0);

  // 減速中：a·K 讓速度變小，不壓
  vrdrv::ctrl_predictor_t d;
  now = tgt = 0;
  v = 20.0;
  for (int i = 0; i < 50; ++i, now += 2 * ms) {
    feed(d, -0.2);
  }
  now += 40 * ms;
  feed(d, -0.2);
  EXPECT_DOUBLE_EQ(d.acc_weight(), 1.0);

  // 關掉：停頓之後照常
  vrdrv::ctrl_predictor_t q;
  q.recover_smooth = false;
  now = tgt = 0;
  v = 0.0;
  for (int i = 0; i < 50; ++i, now += 2 * ms) {
    feed(q, 0.2);
  }
  now += 40 * ms;
  feed(q, 0.2);
  EXPECT_DOUBLE_EQ(q.acc_weight(), 1.0);
}

TEST(PoseRecoverSmooth, NoGapIsUnchanged) {
  sim_cfg_t a;
  a.gap_ms = 0.0;
  sim_cfg_t b = a;
  b.smooth = false;
  const auto ra = simulate(a), rb = simulate(b);
  ASSERT_EQ(ra.frames.size(), rb.frames.size());
  for (size_t i = 0; i < ra.frames.size(); ++i) {
    ASSERT_EQ(ra.frames[i].disp, rb.frames[i].disp) << i;
    ASSERT_EQ(ra.frames[i].api_v, rb.frames[i].api_v) << i;
  }
}

// 配戴的四個實例（空窗 42.4／54.9／58.4／76.2 ms），空窗裡的樣本掉了或晚到兩種都跑
TEST(PoseRecoverSmooth, WornCasesPeakDropsAndHandCatchesUp) {
  const double gaps[] = {42.4, 54.9, 58.4, 76.2};
  sim_cfg_t rc;
  rc.gap_ms = 0.0;
  const auto ref = simulate(rc);
  double sum_old = 0.0, sum_new = 0.0;
  for (const bool batch : {false, true}) {
    for (const double g : gaps) {
      sim_cfg_t c;
      c.gap_ms = g;
      c.batch = batch;
      const auto nw = simulate(c);
      c.smooth = false;
      const auto od = simulate(c);
      ASSERT_GT(nw.recover_t, 0.0);
      const double t0 = nw.recover_t, t1 = t0 + 0.060;
      const auto pr = peaks(ref.frames, t0, t1);
      const auto pn = peaks(nw.frames, t0, t1);
      const auto po = peaks(od.frames, t0, t1);
      // 手晚多久：恢復 100 ms 之後顯示位置和沒有空窗時的差（舊版與新版的空窗期間一樣，只看恢復之後）
      const double dev_new = max_dev_mm(nw.frames, ref.frames, t0 + 0.100, t0 + 0.300);
      const double dev_old = max_dev_mm(od.frames, ref.frames, t0 + 0.100, t0 + 0.300);
      std::printf("gap=%5.1fms %-5s | api peak ref=%5.2f old=%5.2f new=%5.2f | diff peak ref=%5.2f old=%5.2f new=%5.2f | jump=%5.1fmm rec=%3.0fms | dev@100ms old=%.2fmm new=%.2fmm\n",
                  g, batch ? "batch" : "loss", pr.api_peak, po.api_peak, pn.api_peak, pr.diff_peak, po.diff_peak, pn.diff_peak, nw.jump_mm,
                  nw.recover_ms, dev_old, dev_new);
      const char *tag = batch ? " batch" : " loss";
      // 遊戲看到的拍子速度（相鄰兩格的位置差分）：恢復後 60 ms 內不高於舊版，比沒有空窗的同一次揮拍多不到 2 m/s
      // （舊版晚到成批時多 10～20 m/s；剩下的是追回落差的速度，上限 1 m/s，加上空窗裡沒有資料的加速度誤差）
      EXPECT_LE(pn.diff_peak, pr.diff_peak + 2.0) << g << tag;
      EXPECT_LE(pn.diff_peak, po.diff_peak + 0.05) << g << tag;
      // API 的速度：不高於舊版，比沒有空窗時多不到 1 m/s
      EXPECT_LE(pn.api_peak, po.api_peak + 1e-6) << g << tag;
      EXPECT_LE(pn.api_peak, pr.api_peak + 1.0) << g << tag;
      // 恢復 100 ms 之後已經回到原本的軌跡（手不會晚超過約 0.1 秒）
      EXPECT_LT(dev_new, 3.0) << g << tag;
      sum_old += po.diff_peak - pr.diff_peak;
      sum_new += pn.diff_peak - pr.diff_peak;
    }
  }
  std::printf("mean paddle-speed overshoot in the first 60 ms after recovery: old=%.2f m/s new=%.2f m/s\n", sum_old / 8.0, sum_new / 8.0);
  EXPECT_LT(sum_new, sum_old);
}

// 配戴最大的落差（空窗 129 ms、落差 253 mm）那一類：落差大時追回的速度受限（最長 100 ms 追完），不再 40 ms 內一口氣補上
TEST(PoseRecoverSmooth, LargeJumpCatchUpIsSlower) {
  sim_cfg_t c;
  c.gap_ms = 129.0;
  c.gap_lead_s = 0.000;
  c.vpeak = 9.0;
  const auto nw = simulate(c);
  c.smooth = false;
  const auto od = simulate(c);
  sim_cfg_t rc = c;
  rc.gap_ms = 0.0;
  const auto ref = simulate(rc);
  ASSERT_GT(nw.recover_t, 0.0);
  const double t0 = nw.recover_t;
  const auto pr = peaks(ref.frames, t0, t0 + 0.100);
  const auto pn = peaks(nw.frames, t0, t0 + 0.100);
  const auto po = peaks(od.frames, t0, t0 + 0.100);
  const double dev_new = max_dev_mm(nw.frames, ref.frames, t0 + 0.110, t0 + 0.300);
  std::printf("gap=129ms jump=%.1fmm rec=%.0fms | diff peak ref=%.2f old=%.2f new=%.2f | dev@110ms new=%.2fmm\n", nw.jump_mm, nw.recover_ms, pr.diff_peak,
              po.diff_peak, pn.diff_peak, dev_new);
  EXPECT_LT(pn.diff_peak, po.diff_peak);
  EXPECT_LE(nw.recover_ms, 100.0 + 1e-9);
  EXPECT_LT(dev_new, 3.0);
}

// ── §VR-HEAD-PREDICT（2026-12-27）：SteamVR 場次的 HMD 加速度外插、預推與接軌 ────────────────────────────
namespace hmd_test {
  constexpr double kPi = 3.14159265358979323846;
  constexpr int64_t kQpf = 10'000'000;

  double motion_x(double t) {
    return 0.25 * std::sin(2.0 * kPi * 0.8 * t) + 0.015 * std::sin(2.0 * kPi * 2.0 * t);
  }
  double motion_v(double t) {
    return 0.25 * 2.0 * kPi * 0.8 * std::cos(2.0 * kPi * 0.8 * t) + 0.015 * 2.0 * kPi * 2.0 * std::cos(2.0 * kPi * 2.0 * t);
  }

  struct sim_cfg_t {
    bool predict = true;
    bool trajectory_smooth = true;
    double noise_sigma = 0.0;
    bool lowpass_noise = false;
    double pred_s = 0.05;
    double T = 8.0;
    uint32_t seed = 2;
    bool pauses = true;
    double delay = 0.025;
    bool static_head = false;
  };

  struct sim_result_t {
    std::vector<double> disp;
    std::vector<double> t_true;
    double p50_mm = 0.0;
    double p95_mm = 0.0;
    double rms_mm = 0.0;
  };

  double percentile(std::vector<double> v, double p) {
    if (v.empty()) {
      return 0.0;
    }
    std::sort(v.begin(), v.end());
    const size_t i = (size_t) (p * (double) (v.size() - 1));
    return v[i];
  }

  sim_result_t simulate(const sim_cfg_t &c) {
    const int n = (int) (c.T * 144.0) + 10;
    std::vector<std::array<double, 2>> noise((size_t) n, {0.0, 0.0});
    if (c.noise_sigma > 0.0) {
      std::mt19937 nrng(c.seed * 7919u + 99u);
      std::normal_distribution<double> nd(0.0, 1.0);
      if (c.lowpass_noise) {
        std::vector<double> y((size_t) n);
        const double a = 1.0 - std::exp(-2.0 * kPi * 20.0 / 144.0);
        double st = 0.0;
        for (int i = 0; i < n; ++i) {
          st += (nd(nrng) - st) * a;
          y[(size_t) i] = st;
        }
        double m = 0.0;
        for (double v : y) {
          m += v;
        }
        m /= (double) n;
        double var = 0.0;
        for (double v : y) {
          var += (v - m) * (v - m);
        }
        const double sd = std::sqrt(var / (double) n);
        for (int i = 0; i < n; ++i) {
          noise[(size_t) i][0] = (y[(size_t) i] - m) / (sd > 0.0 ? sd : 1.0) * c.noise_sigma;
        }
      } else {
        for (int i = 0; i < n; ++i) {
          noise[(size_t) i][0] = nd(nrng) * c.noise_sigma;
        }
      }
    }

    struct ev_t {
      double arr = 0.0;
      double ts = 0.0;
      int idx = 0;
    };
    std::vector<ev_t> events;
    std::mt19937 rng(c.seed);
    std::uniform_real_distribution<double> ur(0.0, 0.015);
    for (int i = 0; i < n; ++i) {
      const double ts = (double) i / 144.0;
      double arr = ts + c.delay + ur(rng);
      if (c.pauses) {
        for (double pa = 0.5; pa < c.T; pa += 1.5) {
          if (ts >= pa && ts < pa + 0.06) {
            arr = pa + 0.06 + c.delay + ur(rng);
            break;
          }
        }
      }
      events.push_back(ev_t {arr, ts, i});
    }
    std::sort(events.begin(), events.end(), [](const ev_t &a, const ev_t &b) {
      if (a.arr != b.arr) {
        return a.arr < b.arr;
      }
      return a.ts < b.ts;
    });

    vrdrv::hmd_predictor_t pred;
    pred.trajectory_smooth = c.trajectory_smooth;
    const float rot[4] {0.0f, 0.0f, 0.0f, 1.0f};
    const float ang[3] {0.0f, 0.0f, 0.0f};
    struct rep_t {
      bool have = false;
      double arr = 0.0;
      double pos = 0.0;
      double vel = 0.0;
      double off = 0.0;
    } rep;
    size_t ev_i = 0;
    const int nframes = (int) (c.T * 72.0);
    sim_result_t out;
    for (int k = 0; k < nframes; ++k) {
      const double tf = (double) k / 72.0;
      while (ev_i < events.size() && events[ev_i].arr <= tf) {
        const ev_t &e = events[ev_i++];
        const double pos = c.static_head ? 0.0 : motion_x(e.ts);
        const double vel = (c.static_head ? 0.0 : motion_v(e.ts)) + noise[(size_t) e.idx][0];
        const double off = std::clamp(e.ts - e.arr, -0.05, 0.05);
        float p[3] {(float) pos, 0.0f, 0.0f};
        float v[3] {(float) vel, 0.0f, 0.0f};
        double off_out = off;
        if (c.predict) {
          float rr[4] {0.0f, 0.0f, 0.0f, 1.0f};
          float aa[3] {0.0f, 0.0f, 0.0f};
          const int64_t sample_qpc = (int64_t) std::llround(e.ts * (double) kQpf);
          const int64_t now_qpc = (int64_t) std::llround(e.arr * (double) kQpf);
          if (pred.on_fresh(p, rr, v, aa, sample_qpc, off, c.pred_s, 0.7, 1, now_qpc, kQpf)) {
            pred.apply(p, rr, v, aa);
            off_out = off + pred.pre_shift_s();
          }
        }
        rep.have = true;
        rep.arr = e.arr;
        rep.pos = p[0];
        rep.vel = v[0];
        rep.off = off_out;
      }
      if (!rep.have) {
        continue;
      }
      const double E = tf + c.pred_s - (rep.arr + rep.off);
      const double disp = rep.pos + rep.vel * std::clamp(E, 0.0, 0.1);
      out.disp.push_back(disp);
      out.t_true.push_back(tf + c.pred_s);
    }
    if (c.static_head) {
      double m = 0.0;
      for (double d : out.disp) {
        m += d;
      }
      m /= (double) (out.disp.size() > 0 ? out.disp.size() : 1);
      double ss = 0.0;
      std::vector<double> a;
      for (double d : out.disp) {
        ss += (d - m) * (d - m);
        a.push_back(std::abs(d - m));
      }
      out.rms_mm = std::sqrt(ss / (double) (out.disp.size() > 0 ? out.disp.size() : 1)) * 1000.0;
      out.p50_mm = percentile(a, 0.50) * 1000.0;
      out.p95_mm = percentile(a, 0.95) * 1000.0;
    } else {
      std::vector<double> errs;
      for (size_t i = 0; i < out.disp.size(); ++i) {
        errs.push_back(out.disp[i] - motion_x(out.t_true[i]));
      }
      double m = 0.0;
      for (double e : errs) {
        m += e;
      }
      m /= (double) (errs.size() > 0 ? errs.size() : 1);
      std::vector<double> a;
      for (double e : errs) {
        a.push_back(std::abs(e - m));
      }
      out.p50_mm = percentile(a, 0.50) * 1000.0;
      out.p95_mm = percentile(a, 0.95) * 1000.0;
    }
    return out;
  }

  bool same_bits(const float a[3], const float b[3]) {
    return std::memcmp(a, b, sizeof(float) * 3) == 0;
  }
}  // namespace hmd_test

TEST(HmdPredictSmooth, ReducesCurveDeviationAtOneHundredFortyFourHz) {
  hmd_test::sim_cfg_t base;
  base.T = 8.0;
  base.seed = 2;
  base.predict = false;
  const auto old = hmd_test::simulate(base);
  base.predict = true;
  const auto nw = hmd_test::simulate(base);
  std::printf("HMD predict curve: old p50=%.2f p95=%.2f mm | new p50=%.2f p95=%.2f mm | reduce p50=%.1f%% p95=%.1f%%\n",
              old.p50_mm, old.p95_mm, nw.p50_mm, nw.p95_mm, (1.0 - nw.p50_mm / old.p50_mm) * 100.0,
              (1.0 - nw.p95_mm / old.p95_mm) * 100.0);
  ASSERT_GT(old.p50_mm, 1.0);
  // 拿掉加速度／預推規則（舊路徑）會超過這裡的門檻；新規則 p50、p95 都要少至少四成
  EXPECT_LE(nw.p50_mm, 0.60 * old.p50_mm);
  EXPECT_LE(nw.p95_mm, 0.60 * old.p95_mm);

  // 速度雜訊 0.03 m/s（20 Hz 低通滑鼠雜訊，與 runtime head 對照相同量級）：新規則不可比舊規則差
  hmd_test::sim_cfg_t noisy = base;
  noisy.noise_sigma = 0.03;
  noisy.lowpass_noise = true;
  noisy.predict = false;
  const auto old_n = hmd_test::simulate(noisy);
  noisy.predict = true;
  const auto new_n = hmd_test::simulate(noisy);
  std::printf("HMD predict noise 0.03: old p50=%.2f p95=%.2f | new p50=%.2f p95=%.2f mm\n", old_n.p50_mm, old_n.p95_mm,
              new_n.p50_mm, new_n.p95_mm);
  EXPECT_LE(new_n.p50_mm, old_n.p50_mm * 1.02);
  EXPECT_LE(new_n.p95_mm, old_n.p95_mm * 1.02);
}

TEST(HmdPredictSmooth, ConstantVelocityMatchesAndStaticNoiseDoesNotGrow) {
  // 等速運動：E 在 −50～+100 ms（含跨過 >90 ms 的預推門檻）時，新舊顯示位置相同（<0.01 mm）
  float v[3] {0.45f, -0.25f, 0.1f};
  const double t0 = 1.0;
  for (double e_raw : {0.02, 0.05, 0.08, 0.095}) {
    vrdrv::hmd_predictor_t pred;
    float p[3] {(float) (0.1 + v[0] * t0), (float) (1.6 + v[1] * t0), (float) (-0.2 + v[2] * t0)};
    float r[4] {0, 0, 0, 1};
    float a[3] {0, 0, 0};
    const double off = -0.01;
    const double pred_s = e_raw + off;  // E = pred_s - off = e_raw
    const int64_t sample_qpc = (int64_t) std::llround(t0 * hmd_test::kQpf);
    ASSERT_TRUE(pred.on_fresh(p, r, v, a, sample_qpc, off, pred_s, 0.7, 1, sample_qpc, hmd_test::kQpf));
    pred.apply(p, r, v, a);
    const double off_out = off + pred.pre_shift_s();
    const double rem = std::clamp(pred_s - off_out, 0.0, 0.1);
    const double disp_new = (double) p[0] + (double) v[0] * rem;
    const double disp_old = (0.1 + 0.45 * t0) + 0.45 * std::clamp(e_raw, 0.0, 0.1);
    EXPECT_NEAR(disp_new, disp_old, 1e-5) << "E=" << e_raw;  // 0.01 mm
  }

  // 靜止＋速度雜訊：頭盔靜置實測約 0.0005 m/s（2026-12-27），這裡取四倍、外插 75 ms。加速度項會把雜訊放大（比值約 1.8），
  // 所以驗的是絕對量：多出來的抖動要在 0.15 mm 以內（看不到）
  hmd_test::sim_cfg_t st;
  st.static_head = true;
  st.noise_sigma = 0.002;
  st.lowpass_noise = true;
  st.pred_s = 0.075;
  st.delay = 0.0;
  st.pauses = false;
  st.T = 8.0;
  st.seed = 3;
  st.predict = false;
  const auto old_st = hmd_test::simulate(st);
  st.predict = true;
  const auto new_st = hmd_test::simulate(st);
  std::printf("HMD static noise 0.002 (E=75ms): old rms=%.3f mm new rms=%.3f mm ratio=%.3f\n", old_st.rms_mm, new_st.rms_mm,
              new_st.rms_mm / old_st.rms_mm);
  EXPECT_LE(new_st.rms_mm, old_st.rms_mm + 0.15);
  // 拿掉加速度修正（舊路徑）時等速當然相同、靜止雜訊也一樣；至少確認兩條路徑不是同一個輸出（有修正）
  EXPECT_GT(std::fabs(new_st.rms_mm - old_st.rms_mm), 1e-6);
}

TEST(HmdPredictSmooth, FlagOffAndSafeFallbacksLeaveInputBitIdentical) {
  // 旗標常數（vr_ipc_abi.h pose_flags bit6；版面與 ABI 版號不變）
  EXPECT_EQ(VRIPC_POSE_F_HEAD_PREDICT, 0x40u);
  EXPECT_EQ(VRIPC_POSE_F_CTRL_PREDICT | VRIPC_POSE_F_HEAD_PREDICT, 0x60u);

  // 旗標關時 tracking 不呼叫 predictor；pred_s=0、NaN 輸入、reset 之後 apply 都完全不動輸入（逐位相同）
  vrdrv::hmd_predictor_t pred;
  const float pin[3] {0.25f, 1.6f, -0.1f};
  const float rin[4] {0.0f, 0.0f, 0.0f, 1.0f};
  const float vin[3] {0.5f, -0.2f, 0.1f};
  const float ain[3] {0.0f, 0.0f, 0.0f};
  float p[3] {pin[0], pin[1], pin[2]};
  float r[4] {0, 0, 0, 1};
  float v[3] {vin[0], vin[1], vin[2]};
  float a[3] {0, 0, 0};
  const int64_t qpf = hmd_test::kQpf;
  EXPECT_FALSE(pred.on_fresh(p, r, v, a, 1'000'000, 0.01, 0.0, 0.7, 1, 1'000'000, qpf));  // pred_s=0
  EXPECT_FALSE(pred.valid());
  pred.apply(p, r, v, a);
  EXPECT_TRUE(hmd_test::same_bits(p, pin));
  EXPECT_TRUE(hmd_test::same_bits(v, vin));
  EXPECT_EQ(std::memcmp(r, rin, sizeof(r)), 0);
  EXPECT_EQ(std::memcmp(a, ain, sizeof(a)), 0);

  // 非有限加速度（velocity/pose 任一軸 NaN）也安全退回
  float pn[3] {pin[0], pin[1], pin[2]};
  float rn[4] {0, 0, 0, 1};
  float vn[3] {std::numeric_limits<float>::quiet_NaN(), -0.2f, 0.1f};
  float an[3] {0, 0, 0};
  EXPECT_FALSE(pred.on_fresh(pn, rn, vn, an, 2'000'000, 0.01, 0.06, 0.7, 1, 2'000'000, qpf));
  pred.apply(pn, rn, vn, an);
  EXPECT_TRUE(hmd_test::same_bits(pn, pin));

  // 先有效、再 pred_s=0：不可沿用上一筆的修正
  float p2[3] {pin[0], pin[1], pin[2]};
  float r2[4] {0, 0, 0, 1};
  float v2[3] {vin[0], vin[1], vin[2]};
  float a2[3] {0, 0, 0};
  ASSERT_TRUE(pred.on_fresh(p2, r2, v2, a2, 3'000'000, -0.05, 0.07, 0.7, 1, 3'000'000, qpf));
  EXPECT_TRUE(pred.valid());
  pred.apply(p2, r2, v2, a2);
  EXPECT_NE(p2[0], pin[0]);
  float p2b[3] {pin[0], pin[1], pin[2]};
  float r2b[4] {0, 0, 0, 1};
  float v2b[3] {vin[0], vin[1], vin[2]};
  float a2b[3] {0, 0, 0};
  EXPECT_FALSE(pred.on_fresh(p2b, r2b, v2b, a2b, 3'069'444, 0.01, 0.0, 0.7, 1, 3'069'444, qpf));
  pred.apply(p2b, r2b, v2b, a2b);
  EXPECT_TRUE(hmd_test::same_bits(p2b, pin));

  // tracking 中斷／重新置中呼叫 reset 之後也完全照舊
  pred.reset();
  EXPECT_FALSE(pred.valid());
  pred.apply(p2b, r2b, v2b, a2b);
  EXPECT_TRUE(hmd_test::same_bits(p2b, pin));
}

TEST(HmdPredictSmooth, ExtrapolationOverOneHundredMsIsNotFrozen) {
  // E > 100 ms：舊路徑被 SteamVR clamp 在 0.1 s 不動；新路徑先推 s 讓剩餘外插 ≤60 ms，顯示位置繼續前進
  vrdrv::hmd_predictor_t pred_a, pred_b;
  const double vx = 0.5;
  auto display_at = [&](vrdrv::hmd_predictor_t &pr, double E, bool use_predict) {
    float p[3] {0.0f, 0.0f, 0.0f};
    float r[4] {0, 0, 0, 1};
    float v[3] {(float) vx, 0.0f, 0.0f};
    float a[3] {0, 0, 0};
    const double off = -0.05;
    const double pred_s = E + off;
    const double t = 2.0;
    const int64_t sq = (int64_t) std::llround(t * hmd_test::kQpf);
    if (use_predict && pr.on_fresh(p, r, v, a, sq, off, pred_s, 0.7, 1, sq, hmd_test::kQpf)) {
      pr.apply(p, r, v, a);
      const double off_out = off + pr.pre_shift_s();
      return (double) p[0] + (double) v[0] * std::clamp(pred_s - off_out, 0.0, 0.1);
    }
    return (double) p[0] + (double) v[0] * std::clamp(E, 0.0, 0.1);
  };
  const double old_a = display_at(pred_a, 0.11, false);
  const double old_b = display_at(pred_a, 0.12, false);
  vrdrv::hmd_predictor_t pa, pb;
  const double new_a = display_at(pa, 0.11, true);
  const double new_b = display_at(pb, 0.12, true);
  EXPECT_NEAR(old_b - old_a, 0.0, 1e-9);  // 舊規則：夾在 100 ms，凍住
  EXPECT_GT(new_b - new_a, 0.0045);  // 新規則：0.12−0.11 = 10 ms × 0.5 m/s = 5 mm
  EXPECT_NEAR(new_a, vx * 0.11, 1e-5);
  EXPECT_NEAR(new_b, vx * 0.12, 1e-5);
  EXPECT_GT(pa.pre_shift_s(), 0.0);
  // 拿掉預推（舊）時上面的 new delta 檢查會失敗
}

TEST(HmdPredictSmooth, RotationPreShiftMatchesOneShotExtrapolation) {
  vrdrv::hmd_predictor_t pred;
  const float q0[4] {0.1f, 0.2f, -0.3f, 0.9f};
  const float w[3] {0.5f, -1.2f, 2.0f};
  const float p[3] {0.2f, 1.6f, -0.1f};
  const float v[3] {0.3f, -0.1f, 0.2f};
  float pp[3] {p[0], p[1], p[2]};
  float rr[4] {q0[0], q0[1], q0[2], q0[3]};
  float vv[3] {v[0], v[1], v[2]};
  float aa[3] {w[0], w[1], w[2]};
  const double off = -0.05;
  const double pred_s = 0.07;  // E = 0.12 > 0.09 → 預推 s = 0.06
  const int64_t sq = (int64_t) std::llround(3.0 * hmd_test::kQpf);
  ASSERT_TRUE(pred.on_fresh(pp, rr, vv, aa, sq, off, pred_s, 0.7, 1, sq, hmd_test::kQpf));
  pred.apply(pp, rr, vv, aa);
  const double s = pred.pre_shift_s();
  ASSERT_NEAR(s, 0.06, 1e-9);
  const double off_out = off + s;
  const double rem = std::clamp(pred_s - off_out, 0.0, 0.1);
  // 世界座標角速度：q(t) = exp(w·t)·q（同 pose_history／stale_blender）
  const vrdrv::math::vec3_t wv {w[0], w[1], w[2]};
  const vrdrv::math::quat_t q_base {rr[0], rr[1], rr[2], rr[3]};
  const vrdrv::math::quat_t q_disp = vm::normalize(vm::mul(vm::quat_from_angvel(wv, rem), q_base));
  const vrdrv::math::quat_t q_expected = vm::normalize(vm::mul(vm::quat_from_angvel(wv, pred_s - off), vm::normalize(vrdrv::math::quat_t {q0[0], q0[1], q0[2], q0[3]})));
  const double err_deg = vm::angle_deg(q_disp, q_expected);
  std::printf("HMD rotation pre-shift: s=%.4f rem=%.4f err=%.5f deg\n", s, rem, err_deg);
  EXPECT_LT(err_deg, 0.01);
  // 拿掉預推（方向錯／沒有推 s）：會差一個 exp(w·s) ≈ 8 度
  const vrdrv::math::quat_t q_wrong = vm::normalize(vm::mul(vm::quat_from_angvel(vrdrv::math::vec3_t {-w[0], -w[1], -w[2]}, s), vrdrv::math::normalize(vrdrv::math::quat_t {q0[0], q0[1], q0[2], q0[3]})));
  EXPECT_GT(vm::angle_deg(q_wrong, q_expected), 1.0);
}

TEST(HmdPredictSmooth, SampleReplacementSmoothingAndResetRules) {
  // 先暖機到遠端 τ 上限（§VR-HEAD-SMOOTH 第二輪起 20 ms，原本 50 ms；E≈80 ms），再換一筆位置跳 5 cm 的樣本：平滑位移要出現並衰減
  auto warm_feed = [](vrdrv::hmd_predictor_t &pr, int64_t &q, float pos[3], float vel[3], float rot[4], float ang[3], uint16_t epoch,
                      double off = -0.02, double pred_s = 0.06) {
    for (int i = 0; i < 160; ++i) {
      pos[0] = (float) (0.1 + 0.5 * ((double) q / (double) hmd_test::kQpf));
      vel[0] = 0.5f;
      (void) pr.on_fresh(pos, rot, vel, ang, q, off, pred_s, 0.7, epoch, q, hmd_test::kQpf);
      q += 69444;  // 1/144 s
    }
  };
  float pos[3] {0.0f, 0.0f, 0.0f};
  float vel[3] {0.5f, 0.0f, 0.0f};
  float rot[4] {0, 0, 0, 1};
  float ang[3] {0, 0, 0};
  int64_t q = 1000000;
  vrdrv::hmd_predictor_t pr;
  warm_feed(pr, q, pos, vel, rot, ang, 1);
  // τ 上限 50→20 ms（2026-12-27 第二輪）：舊期望 0.05 是舊常數，這裡照新 τ 改成 0.02
  EXPECT_NEAR(pr.tau_s(), 0.02, 1e-3);
  // 位置跳 5 cm（同一 epoch、時間連續）
  pos[0] += 0.05f;
  ASSERT_TRUE(pr.on_fresh(pos, rot, vel, ang, q, -0.02, 0.06, 0.7, 1, q, hmd_test::kQpf));
  const double off_len = pr.smooth_offset_m();
  std::printf("HMD smooth jump 5cm: tau=%.1f ms off=%.2f mm\n", pr.tau_s() * 1000.0, off_len * 1000.0);
  EXPECT_GT(off_len, 0.02);
  EXPECT_LT(off_len, 0.05);
  // 拿掉接軌規則（trajectory_smooth=false）時同一筆就沒有平滑位移、輸出直接跳到新樣本
  vrdrv::hmd_predictor_t pr_off;
  pr_off.trajectory_smooth = false;
  int64_t q2 = 1000000;
  float pos2[3] {0.0f, 0.0f, 0.0f};
  warm_feed(pr_off, q2, pos2, vel, rot, ang, 1);
  pos2[0] += 0.05f;
  ASSERT_TRUE(pr_off.on_fresh(pos2, rot, vel, ang, q2, -0.02, 0.06, 0.7, 1, q2, hmd_test::kQpf));
  EXPECT_DOUBLE_EQ(pr_off.smooth_offset_m(), 0.0);

  // 換 space_epoch：直接到位（平滑位移歸零）
  vrdrv::hmd_predictor_t ep;
  int64_t qe = 1000000;
  float pe[3] {0.0f, 0.0f, 0.0f};
  warm_feed(ep, qe, pe, vel, rot, ang, 1);
  pe[0] += 0.05f;
  ASSERT_TRUE(ep.on_fresh(pe, rot, vel, ang, qe, -0.02, 0.06, 0.7, 2, qe, hmd_test::kQpf));
  EXPECT_DOUBLE_EQ(ep.smooth_offset_m(), 0.0);
  EXPECT_NEAR(ep.tau_s(), 0.02, 1e-3);  // 新 epoch 重新暖機會恢復 τ 上限（2026-12-27 起 20 ms；但這一筆已直接到位）

  // 跳 >0.30 m：直接到位
  vrdrv::hmd_predictor_t big;
  int64_t qb = 1000000;
  float pb[3] {0.0f, 0.0f, 0.0f};
  warm_feed(big, qb, pb, vel, rot, ang, 1);
  pb[0] += 0.40f;
  ASSERT_TRUE(big.on_fresh(pb, rot, vel, ang, qb, -0.02, 0.06, 0.7, 1, qb, hmd_test::kQpf));
  EXPECT_DOUBLE_EQ(big.smooth_offset_m(), 0.0);

  // 區網（E≈20 ms <35 ms）：τ=0，不做接軌
  vrdrv::hmd_predictor_t lan2;
  int64_t ql2 = 1000000;
  float pl2[3] {0.0f, 0.0f, 0.0f};
  for (int i = 0; i < 120; ++i) {
    pl2[0] = (float) (0.1 + 0.5 * ((double) ql2 / (double) hmd_test::kQpf));
    (void) lan2.on_fresh(pl2, rot, vel, ang, ql2, 0.0, 0.02, 0.7, 1, ql2, hmd_test::kQpf);  // E=20 ms
    ql2 += 69444;
  }
  EXPECT_LT(lan2.tau_s(), 0.001);
  pl2[0] += 0.05f;
  ASSERT_TRUE(lan2.on_fresh(pl2, rot, vel, ang, ql2, 0.0, 0.02, 0.7, 1, ql2, hmd_test::kQpf));
  EXPECT_DOUBLE_EQ(lan2.smooth_offset_m(), 0.0);

  // 空窗 >250 ms：直接到位
  vrdrv::hmd_predictor_t gap;
  int64_t qg = 1000000;
  float pg[3] {0.0f, 0.0f, 0.0f};
  warm_feed(gap, qg, pg, vel, rot, ang, 1);
  qg += 2'600'000;  // 260 ms（qpf=10M；>250 ms 直接到位）
  pg[0] += 0.05f;
  ASSERT_TRUE(gap.on_fresh(pg, rot, vel, ang, qg, -0.02, 0.06, 0.7, 1, qg, hmd_test::kQpf));
  EXPECT_DOUBLE_EQ(gap.smooth_offset_m(), 0.0);
}

// ── §VR-HEAD-SMOOTH 第二輪（2026-12-27）：SteamVR 路徑的轉動角加速度外插 ──────────────────────────────────
namespace hmd_rot_test {
  using namespace vrdrv::math;

  constexpr double kPi = 3.14159265358979323846;
  constexpr double kQpf = 10'000'000.0;

  /// yaw 30° @ 1.2 Hz、pitch 15° @ 1.7 Hz；q＝qYaw·qPitch，世界角速度＝dYaw·Y＋R_y(yaw)·(dPitch·X)
  struct yaw_pitch_t {
    double ay = 30.0 * kPi / 180.0;
    double ap = 15.0 * kPi / 180.0;
    double fy = 1.2;
    double fp = 1.7;
    struct state_t {
      quat_t q;
      vec3_t w;
    };
    state_t eval(double t) const {
      const double wy = 2.0 * kPi * fy, wp = 2.0 * kPi * fp;
      const double yaw = ay * std::sin(wy * t), pitch = ap * std::sin(wp * t);
      const double dyaw = ay * wy * std::cos(wy * t), dpitch = ap * wp * std::cos(wp * t);
      const quat_t qy {0.0, std::sin(yaw * 0.5), 0.0, std::cos(yaw * 0.5)};
      const quat_t qp {std::sin(pitch * 0.5), 0.0, 0.0, std::cos(pitch * 0.5)};
      state_t st;
      st.q = mul(qy, qp);
      st.w = vec3_t {dpitch * std::cos(yaw), dyaw, -dpitch * std::sin(yaw)};
      return st;
    }
  };

  struct result_t {
    double old50 = 0, old95 = 0, new50 = 0, new95 = 0;
    size_t frames = 0;
  };

  /// SteamVR 模型：回報 q'／ω'，SteamVR 用等角速度外插 clamp(E,0,0.1)；樣本 576 Hz、延遲 0～24 ms
  /// （pred_s＝70 ms，所以 E_raw＝70～94 ms 抖動），顯示 72 Hz。
  result_t simulate(double dur, uint32_t seed, double delay_max, double pred_s) {
    yaw_pitch_t motion;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> delay_dist(0.0, delay_max);
    struct ev_t {
      double arr = 0, ts = 0;
    };
    std::vector<ev_t> events;
    const int ns = (int) (dur * 576.0) + 4;
    for (int i = 0; i < ns; i++) {
      const double ts = (double) i / 576.0;
      const double arr = ts + delay_dist(rng);
      if (arr > dur) break;
      events.push_back(ev_t {arr, ts});
    }
    std::sort(events.begin(), events.end(), [](const ev_t &a, const ev_t &b) {
      if (a.arr != b.arr) return a.arr < b.arr;
      return a.ts < b.ts;
    });
    vrdrv::hmd_predictor_t pred;
    struct rep_t {
      bool have = false;
      double ts = 0, s = 0;
      quat_t q_in;
      vec3_t w_in;
      quat_t q_out;
      vec3_t w_out;
    } rep;
    size_t ei = 0;
    std::vector<double> old_errs, new_errs;
    const double fdt = 1.0 / 72.0;
    const int nf = (int) (dur / fdt);
    for (int k = 0; k < nf; k++) {
      const double tf = (double) k * fdt;
      while (ei < events.size() && events[ei].arr <= tf) {
        const ev_t &ev = events[ei++];
        const auto st = motion.eval(ev.ts);
        const double off = std::clamp(ev.ts - ev.arr, -0.05, 0.05);
        const int64_t sq = (int64_t) std::llround(ev.ts * kQpf);
        const int64_t nq = (int64_t) std::llround(ev.arr * kQpf);
        float p[3] {0.0f, 0.0f, 0.0f};
        float rot[4] {(float) st.q.x, (float) st.q.y, (float) st.q.z, (float) st.q.w};
        float lin[3] {0.0f, 0.0f, 0.0f};
        float ang[3] {(float) st.w.x, (float) st.w.y, (float) st.w.z};
        if (!pred.on_fresh(p, rot, lin, ang, sq, off, pred_s, 0.7, 1, nq, (int64_t) kQpf)) {
          continue;
        }
        pred.apply(p, rot, lin, ang);
        rep.have = true;
        rep.ts = ev.ts;
        rep.s = pred.pre_shift_s();
        rep.q_in = st.q;
        rep.w_in = st.w;
        rep.q_out = normalize(quat_t {rot[0], rot[1], rot[2], rot[3]});
        rep.w_out = vec3_t {ang[0], ang[1], ang[2]};
      }
      if (!rep.have || tf < 1.0) continue;
      const auto truth = motion.eval(tf + pred_s);
      const double e_old = std::clamp(tf + pred_s - rep.ts, 0.0, 0.1);
      const quat_t q_old = normalize(mul(quat_from_angvel(rep.w_in, e_old), rep.q_in));
      const double e_new = std::clamp(tf + pred_s - (rep.ts + rep.s), 0.0, 0.1);
      const quat_t q_new = normalize(mul(quat_from_angvel(rep.w_out, e_new), rep.q_out));
      old_errs.push_back(angle_deg(q_old, truth.q));
      new_errs.push_back(angle_deg(q_new, truth.q));
    }
    result_t r;
    r.frames = old_errs.size();
    if (old_errs.empty()) return r;
    r.old50 = hmd_test::percentile(old_errs, 0.50);
    r.old95 = hmd_test::percentile(old_errs, 0.95);
    r.new50 = hmd_test::percentile(new_errs, 0.50);
    r.new95 = hmd_test::percentile(new_errs, 0.95);
    return r;
  }
}  // namespace hmd_rot_test

TEST(HmdPredictSmooth, RotationAccelerationImprovesYawPitchJitter) {
  const auto r = hmd_rot_test::simulate(8.0, 12345u, 0.024, 0.070);
  ASSERT_GT(r.frames, 300u);
  ASSERT_GT(r.old50, 1.0);
  std::printf("SteamVR rotation yaw30@1.2+pitch15@1.7: old p50=%.2f p95=%.2f deg | new p50=%.2f p95=%.2f deg | reduce p50=%.1f%% p95=%.1f%%\n",
              r.old50, r.old95, r.new50, r.new95, (1.0 - r.new50 / r.old50) * 100.0, (1.0 - r.new95 / r.old95) * 100.0);
  EXPECT_LE(r.new50, 0.70 * r.old50) << "p50 要少至少 30%";
  EXPECT_LE(r.new95, 0.70 * r.old95) << "p95 要少至少 30%";
}

TEST(HmdPredictSmooth, RotationConstantOmegaMatchesAndPreshiftIsContinuous) {
  using namespace vrdrv::math;
  const quat_t q0 = normalize(quat_t {0.1, 0.2, -0.3, 0.9});
  const vec3_t w {0.5, -1.2, 2.0};
  const double pred_s = 0.1;
  const int64_t ts_qpc = 1'000'000;  // 0.1 s
  auto run = [&](double E, quat_t &q_disp, quat_t &q_old, double &s_out) -> bool {
    vrdrv::hmd_predictor_t pred;
    float p[3] {0.2f, 1.6f, -0.1f};
    float rot[4] {(float) q0.x, (float) q0.y, (float) q0.z, (float) q0.w};
    float lin[3] {0.0f, 0.0f, 0.0f};
    float ang[3] {(float) w.x, (float) w.y, (float) w.z};
    const double off = pred_s - E;
    const double now_t = (double) ts_qpc / hmd_rot_test::kQpf - off;
    const int64_t now_qpc = (int64_t) std::llround(now_t * hmd_rot_test::kQpf);
    if (!pred.on_fresh(p, rot, lin, ang, ts_qpc, off, pred_s, 0.7, 1, now_qpc, (int64_t) hmd_rot_test::kQpf)) {
      return false;
    }
    pred.apply(p, rot, lin, ang);
    s_out = pred.pre_shift_s();
    const quat_t q_out = normalize(quat_t {rot[0], rot[1], rot[2], rot[3]});
    const vec3_t w_out {ang[0], ang[1], ang[2]};
    // 顯示時刻＝現在＋pred_s＝樣本時刻＋E；SteamVR 從回報姿態（時刻樣本＋s）等速外插剩下的 E−s，夾在 0～100 ms
    const double e_rem = std::clamp(E - s_out, 0.0, 0.1);
    q_disp = normalize(mul(quat_from_angvel(w_out, e_rem), q_out));
    q_old = normalize(mul(quat_from_angvel(w, std::clamp(E, 0.0, 0.1)), q0));
    return true;
  };
  for (double E : {0.02, 0.05, 0.08, 0.089, 0.09, 0.091, 0.095, 0.1}) {
    quat_t q_disp, q_old;
    double s = 0.0;
    ASSERT_TRUE(run(E, q_disp, q_old, s)) << "E=" << E;
    EXPECT_LT(angle_deg(q_disp, q_old), 0.01) << "等角速度新舊差 E=" << E;
    const quat_t q_true = normalize(mul(quat_from_angvel(w, E), q0));
    EXPECT_LT(angle_deg(q_disp, q_true), 0.01) << "等角速度對真值 E=" << E;
  }
  // E 跨過 90 ms 預推門檻：s 從 0 變成 E−60 ms，但顯示姿態必須連續（差 <0.05 度）
  quat_t qa, qb, qo;
  double sa = 0.0, sb = 0.0;
  ASSERT_TRUE(run(0.0899, qa, qo, sa));
  ASSERT_TRUE(run(0.0901, qb, qo, sb));
  EXPECT_DOUBLE_EQ(sa, 0.0);
  EXPECT_NEAR(sb, 0.0901 - 0.06, 1e-9);
  EXPECT_LT(angle_deg(qa, qb), 0.05) << "跨 90 ms 門檻的旋轉跳動";
}
