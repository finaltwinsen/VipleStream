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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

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
