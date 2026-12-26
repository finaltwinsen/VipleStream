/**
 * @file tests/unit/test_vr_runtime_lead.cpp
 * @brief §DUAL-CTRL-LAG-1214：runtime 路徑（雙卡／Linux）的姿態時間提前量與手把預測（src/vr/vr_runtime_lead.h）。
 *
 * 2026-12-14 Windows 雙卡 lead＝0 時頭盔量到姿態落後 47.4～50.4 ms（單卡 SteamVR 約 0）。這裡驗：
 *   - tracker_t 從預設起點依落後收斂、學到的值給下一場、暖機與樣本數門檻；
 *   - publisher_t：lead 0 完全不動；lead＞0 姿態時刻挪前 lead；runtime 直線外插之後，等速的手落在「顯示時刻」、
 *     扳機按著的手落在樣本位置（不預測，拋球）；等加速度時比單純直線外插準。
 * 純標頭，獨立編譯：scripts/ut/ut_build.cmd test_vr_runtime_lead
 */
#include "../tests_common.h"

#include <src/vr/vr_runtime_lead.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {
  namespace rl = vr::runtime_lead;

  constexpr uint32_t k_144_us = 6944;
  constexpr int64_t k_144_ns = 6944444;

  /// runtime 的 predict_pose：從姿態時刻直線外插到 t（位置部分）
  double runtime_extrap(const viple_xr::TrackPose &p, int64_t pose_time_ns, int64_t t_ns, int axis) {
    const double dt = std::clamp((double) (t_ns - pose_time_ns) * 1e-9, -0.05, 0.1);
    return p.pos[axis] + p.lin_vel[axis] * dt;
  }

  viple_xr::TrackPose pose_at(double x, double v) {
    viple_xr::TrackPose p {};
    p.pos[0] = (float) x;
    p.pos[1] = 1.0f;
    p.rot[3] = 1.0f;
    p.lin_vel[0] = (float) v;
    return p;
  }
}  // namespace

TEST(VrRuntimeLead, DefaultStartAndLearnedNextSession) {
  rl::tracker_t t;
  const auto s = t.begin(k_144_us);
  EXPECT_FALSE(s.learned);
  EXPECT_EQ(s.us, k_144_us + rl::k_default_extra_us);
  // 落後一直是 +6 ms（需要再多 6 ms）：暖機後往上調
  const uint32_t start = s.us;
  for (int i = 0; i < 40; ++i) {
    const int32_t lag_us = (int32_t) (start + 6000) - (int32_t) t.current_us();
    t.on_pose_lag((int16_t) (lag_us / 100), 100, 60);
  }
  EXPECT_NEAR((double) t.current_us(), (double) (start + 6000), 1500.0);
  const uint32_t learned = t.current_us();
  const auto s2 = t.begin(k_144_us);
  EXPECT_TRUE(s2.learned);
  EXPECT_EQ(s2.us, learned);
  // 別的顯示更新率：不沿用
  const auto s3 = t.begin(11111);
  EXPECT_FALSE(s3.learned);
  EXPECT_EQ(s3.us, 11111u + rl::k_default_extra_us);
}

TEST(VrRuntimeLead, ConvergesFromZeroLeadMeasurement) {
  // 實測的情況：真正需要的提前量約 48 ms，起點 47.9 ms 附近；改成從很遠的地方（起點 +20 ms 誤差）也要在 ±40 ms 內收斂
  rl::tracker_t t;
  t.begin(k_144_us);
  const int32_t need = (int32_t) t.current_us() + 18000;
  int n = 0;
  for (; n < 200; ++n) {
    const int32_t lag = need - (int32_t) t.current_us();
    if (n > rl::k_warmup_windows + 5 && std::abs(lag) < 1500) {
      break;
    }
    t.on_pose_lag((int16_t) (lag / 100), 100, 60);
  }
  EXPECT_LT(n, 40) << "每視窗最多 3 ms，18 ms 的誤差應在約 15 個視窗內收斂";
}

TEST(VrRuntimeLead, WarmupMinSamplesAndNone) {
  rl::tracker_t t;
  const uint32_t s = t.begin(k_144_us).us;
  for (int i = 0; i < rl::k_warmup_windows; ++i) {
    EXPECT_FALSE(t.on_pose_lag(150, 100, 60));
  }
  EXPECT_FALSE(t.on_pose_lag(150, 59, 60)) << "樣本不夠";
  EXPECT_FALSE(t.on_pose_lag(rl::k_lag_none, 100, 60));
  EXPECT_EQ(t.current_us(), s);
  const auto u = t.on_pose_lag(150, 100, 60);  // +15 ms
  ASSERT_TRUE(u);
  EXPECT_EQ(u->to_us, s + (uint32_t) rl::k_max_step_us);
  // 落後 −20 ms 很久也不會跑到起點 −40 ms 以下
  for (int i = 0; i < 200; ++i) {
    t.on_pose_lag(-200, 100, 60);
  }
  EXPECT_GE((int64_t) t.current_us(), (int64_t) s - rl::k_session_drift_us);
}

TEST(VrRuntimeLead, ExtrapEstimate) {
  // 姿態預測到到達後 23 ms、lead 48 ms、144 Hz：約 6.9＋0.9－23＋48 ＝ 32.8 ms
  const int64_t arrival = 1'000'000'000;
  EXPECT_NEAR(rl::ctrl_extrap_s(48000, k_144_ns, arrival + 23'000'000, arrival), 0.0328, 0.0005);
  EXPECT_EQ(rl::ctrl_extrap_s(0, k_144_ns, arrival + 200'000'000, arrival), 0.0);
}

TEST(VrRuntimeLead, LeadZeroIsPassThrough) {
  rl::publisher_t pub;
  viple_xr::TrackPose pose[3] {pose_at(0, 0), pose_at(0.1, 2.0), pose_at(0.2, -1.0)};
  viple_xr::TrackInput in[2] {};
  const viple_xr::TrackPose before[3] {pose[0], pose[1], pose[2]};
  const int64_t pt = pub.process(pose, in, viple_xr::kTrkHmd | viple_xr::kTrkLeft | viple_xr::kTrkRight, 5'000'000'000, 4'990'000'000, 0, k_144_ns);
  EXPECT_EQ(pt, 5'000'000'000);
  EXPECT_EQ(0, std::memcmp(pose, before, sizeof(pose)));
}

namespace {
  struct sim_result_t {
    double err_mm_p50 = 0.0;  ///< 遊戲看到的位置 − 顯示時刻的真實位置
    double last_err_mm = 0.0;
  };

  /// 一隻手照 x(t) 走，576 Hz 送樣本（姿態預測到到達後 23 ms，client 已預測）。runtime 在每個 144 Hz 的格子醒來，取最新一筆，
  /// 外插到「醒來＋週期」；真正的顯示時刻＝醒來＋週期＋need（runtime 沒算到的那一段）。lead＝need 時誤差應該很小。
  template<class X, class V>
  sim_result_t simulate(X xf, V vf, uint32_t lead_us, double need_s, bool held, double secs = 0.6, bool linear_only = false) {
    rl::publisher_t pub;
    viple_xr::TrackInput in[2] {};
    if (held) {
      in[0].trigger = 0xFFFF;
    }
    const double ahead = 0.023;
    const int64_t sample_ns = 1736111;
    std::vector<double> errs;
    viple_xr::TrackPose last[3] {};
    int64_t last_pt = 0;
    int64_t next_wake = 0;
    for (int64_t now = 0; now < (int64_t) (secs * 1e9); now += sample_ns) {
      const double tp = (double) now * 1e-9 + ahead;
      viple_xr::TrackPose pose[3] {pose_at(0, 0), pose_at(xf(tp), vf(tp)), pose_at(0, 0)};
      // linear_only：只挪時間標籤、不過 ctrl_predictor_t（對照組）
      const int64_t pt = linear_only ? now + (int64_t) (ahead * 1e9) - (int64_t) lead_us * 1000 :
                                       pub.process(pose, in, viple_xr::kTrkHmd | viple_xr::kTrkLeft, now + (int64_t) (ahead * 1e9), now, lead_us, k_144_ns);
      std::memcpy(last, pose, sizeof(pose));
      last_pt = pt;
      while (next_wake < now + sample_ns) {
        if (next_wake >= now) {
          const int64_t t_req = next_wake + k_144_ns;
          const double shown = runtime_extrap(last[1], last_pt, t_req, 0);
          const double truth = xf((double) t_req * 1e-9 + need_s);
          if (now > 300'000'000) {  // 前 0.3 秒讓 predictor 暖機
            errs.push_back((shown - truth) * 1e3);
          }
        }
        next_wake += k_144_ns;
      }
    }
    sim_result_t r;
    if (!errs.empty()) {
      std::vector<double> a = errs;
      for (auto &e : a) {
        e = std::abs(e);
      }
      std::nth_element(a.begin(), a.begin() + a.size() / 2, a.end());
      r.err_mm_p50 = a[a.size() / 2];
      r.last_err_mm = errs.back();
    }
    return r;
  }
}  // namespace

TEST(VrRuntimeLead, ConstantVelocityHandReachesDisplayTime) {
  // 2 m/s 等速；runtime 少算 40 ms
  const auto x = [](double t) {
    return 2.0 * t;
  };
  const auto v = [](double) {
    return 2.0;
  };
  const auto none = simulate(x, v, 0, 0.040, false);
  // 沒有提前量：手比顯示時刻晚 40 ms → 約 80 mm（＋runtime 往回推 client 的預測）
  EXPECT_GT(none.err_mm_p50, 60.0);
  // lead 送出去的時候 ctrl_predictor_t 是當 E 處理（等速時 x＋v·E 剛好是顯示時刻），誤差主要是到達相位
  const auto fixed = simulate(x, v, 40000, 0.040, false);
  EXPECT_LT(fixed.err_mm_p50, 3.0);
}

TEST(VrRuntimeLead, HeldTriggerHandIsNotPredicted) {
  // 扳機按著（拿球）：K 每秒降 0.25 s，0.6 秒後 K＝0 → 遊戲看到的是樣本那一刻的位置（不預測），不是外插 E 之後的位置
  const auto x = [](double t) {
    return 1.5 * t;
  };
  const auto v = [](double) {
    return 1.5;
  };
  rl::publisher_t pub;
  viple_xr::TrackInput in[2] {};
  in[0].trigger = 0xFFFF;
  viple_xr::TrackPose pose[3] {};
  int64_t pt = 0;
  double sample_x = 0.0;
  int64_t last_now = 0;
  for (int64_t now = 0; now < 800'000'000; now += 1736111) {
    const int64_t target = now + 23'000'000;
    sample_x = x((double) target * 1e-9);
    pose[1] = pose_at(sample_x, v(0));
    pt = pub.process(pose, in, viple_xr::kTrkHmd | viple_xr::kTrkLeft, target, now, 48000, k_144_ns);
    last_now = now;
  }
  const int64_t t_req = last_now + k_144_ns + 900000;  // ctrl_extrap_s 假設的那個時刻
  const double shown = runtime_extrap(pose[1], pt, t_req, 0);
  EXPECT_NEAR(shown, sample_x, 0.002) << "按著扳機的手應停在樣本位置（差 " << (shown - sample_x) * 1e3 << " mm）";
  // 對照：沒按扳機時會外插約 33 ms（1.5 m/s → 約 50 mm）
  EXPECT_GT(1.5 * (double) (t_req - pt) * 1e-9, 0.04);
}

TEST(VrRuntimeLead, AccelerationNotWorseThanLinear) {
  // 揮拍加速 30 m/s²。ctrl_predictor_t 的設計是把「速度」改成顯示時刻的速度、讓到達抖動只剩二階（位置仍是 x＋v·E，
  // 見 pose_policy.h 的推導），所以這裡只要求位置不比單純挪時間標籤差，並且回報的速度是顯示時刻附近的值
  const auto x = [](double t) {
    return 15.0 * t * t;
  };
  const auto v = [](double t) {
    return 30.0 * t;
  };
  const auto r = simulate(x, v, 40000, 0.040, false, 0.6);
  const auto lin = simulate(x, v, 40000, 0.040, false, 0.6, true);
  EXPECT_LE(r.err_mm_p50, lin.err_mm_p50 + 1.5) << "predictor " << r.err_mm_p50 << " mm, linear " << lin.err_mm_p50 << " mm";

  rl::publisher_t pub;
  viple_xr::TrackInput in[2] {};
  viple_xr::TrackPose pose[3] {};
  for (int64_t now = 0; now < 600'000'000; now += 1736111) {
    const double tp = (double) now * 1e-9 + 0.023;
    pose[1] = pose_at(x(tp), v(tp));
    pub.process(pose, in, viple_xr::kTrkHmd | viple_xr::kTrkLeft, now + 23'000'000, now, 40000, k_144_ns);
  }
  // 最後一筆樣本速度 v(tp)；E 約 6.9＋0.9－23＋40 ≈ 24.8 ms → 回報速度應接近 v(tp)＋a·E
  const double tp_last = (double) (600'000'000 - 600'000'000 % 1736111 - (600'000'000 % 1736111 == 0 ? 1736111 : 0)) * 1e-9 + 0.023;
  EXPECT_NEAR(pose[1].lin_vel[0], v(tp_last) + 30.0 * 0.0248, 0.15);
}

// ── §RT-LEAD-HALF-1214：半速（以及樣本少的單卡全速）也要收斂 ──────────────────────────────────────────────
namespace {
  /// 重播 2026-12-14 CachyOS 單卡 d0 的時間線：全速每秒約 50 個樣本（門檻 60）、半速每秒 22～32 個（門檻 36）。
  /// need_full／need_half＝那個分頻真正需要的提前量；頭盔量到的落後＝需要的 − 目前的 lead（加一點固定的抖動）。
  struct replay_t {
    rl::tracker_t t;
    int32_t need_full = 0;
    int32_t need_half = 0;
    uint32_t updates = 0;

    int32_t lag_now(int div) const {
      return (div == 2 ? need_half : need_full) - (int32_t) t.current_us();
    }

    void second(int div, uint16_t count, uint16_t min_n, int i) {
      const int32_t jitter = (i % 3 - 1) * 400;  // ±0.4 ms
      const int32_t lag = lag_now(div) + jitter;
      if (t.on_pose_lag((int16_t) std::clamp(lag / 100, -32000, 32000), count, min_n, div)) {
        ++updates;
      }
    }
  };

  uint16_t d0_count(int div, int i) {
    // 全速 45～55、半速 22～32（client 10 秒的 lag n：全速 445～587、半速 221～320）
    return div == 2 ? (uint16_t) (22 + (i * 7) % 11) : (uint16_t) (45 + (i * 5) % 11);
  }
}  // namespace

TEST(VrRuntimeLeadHalf, OldGateWouldFreezeButPoolingConverges) {
  replay_t r;
  r.t.begin(k_144_us);
  const uint32_t start = r.t.current_us();  // 47944
  r.need_full = (int32_t) start + 22000;  // d0 全速在 lead 60～66 ms 時落後約 9.5 ms
  r.need_half = (int32_t) start + 36000;  // d0 半速在 lead 71.9 ms 時落後 17～20 ms（略低於場次上限，收斂得到）
  // 開場約 80 秒全速（d0 01:22 切半速）
  for (int i = 0; i < 80; ++i) {
    r.second(1, d0_count(1, i), 60, i);
  }
  EXPECT_LT(std::abs(r.lag_now(1)), 2500) << "全速每秒只有約 50 個樣本（門檻 60），累積兩秒也要收斂";
  // 切半速之後 150 秒（d0 整場剩下的長度）
  const uint32_t at_switch = r.t.current_us();
  for (int i = 0; i < 150; ++i) {
    r.second(2, d0_count(2, i), 36, i);
  }
  EXPECT_GT(r.t.current_us(), at_switch + 8000) << "半速每秒 22～32 個樣本（門檻 36）：舊版這裡完全不動";
  EXPECT_LT(std::abs(r.lag_now(2)), 2500) << "半速也要收斂到落後 ±2.5 ms 內";
  auto s = r.t.take_summary();
  ASSERT_TRUE(s);
  EXPECT_EQ(s->div, 2);
  EXPECT_GT(s->pooled, 0u);
}

TEST(VrRuntimeLeadHalf, OldBehaviourFrozeWithFullWindowsOnly) {
  // 對照：門檻當成「每一秒都要夠」（舊版）時，同樣的半速樣本數一個視窗都不會被採用
  int accepted = 0;
  for (int i = 0; i < 150; ++i) {
    accepted += d0_count(2, i) >= 36 ? 1 : 0;
  }
  EXPECT_EQ(accepted, 0);
}

TEST(VrRuntimeLeadHalf, SaturatesAtSessionDriftWhenNeedIsBeyond) {
  // d0 實際上半速大概要 90 ms（起點 47.9＋42）：超過場次上限（起點＋40 ms）就停在上限，不會越界
  replay_t r;
  r.t.begin(k_144_us);
  const uint32_t start = r.t.current_us();
  r.need_full = (int32_t) start + 22000;
  r.need_half = (int32_t) start + 42000;
  for (int i = 0; i < 80; ++i) {
    r.second(1, d0_count(1, i), 60, i);
  }
  for (int i = 0; i < 200; ++i) {
    r.second(2, d0_count(2, i), 36, i);
  }
  EXPECT_EQ(r.t.current_us(), start + (uint32_t) rl::k_session_drift_us);
}

TEST(VrRuntimeLeadHalf, LearnedPerDivAndJumpOnSwitch) {
  replay_t r;
  r.t.begin(k_144_us);
  const uint32_t start = r.t.current_us();
  r.need_full = (int32_t) start + 10000;
  r.need_half = (int32_t) start + 20000;
  for (int i = 0; i < 60; ++i) {
    r.second(1, 100, 60, i);
  }
  const uint32_t full = r.t.current_us();
  EXPECT_NEAR((double) full, (double) r.need_full, 1500.0);
  for (int i = 0; i < 60; ++i) {
    r.second(2, 50, 36, i);
  }
  const uint32_t half = r.t.current_us();
  EXPECT_NEAR((double) half, (double) r.need_half, 1500.0);
  // 升回全速：第一秒就跳回全速學到的值（回傳那一筆 update，呼叫端照樣 set_lead_us）
  const auto u = r.t.on_pose_lag(0, 100, 60, 1);
  ASSERT_TRUE(u);
  EXPECT_EQ(u->from_us, half);
  EXPECT_EQ(u->to_us, full);
  EXPECT_EQ(r.t.current_us(), full);
  // 再降：跳回半速學到的值
  const auto u2 = r.t.on_pose_lag(0, 100, 60, 2);
  ASSERT_TRUE(u2);
  EXPECT_EQ(u2->to_us, half);
  // 下一場（同一個顯示週期）從全速的值開始
  const auto s = r.t.begin(k_144_us);
  EXPECT_TRUE(s.learned);
  EXPECT_EQ(s.us, full);
}

TEST(VrRuntimeLeadHalf, SwitchWithoutLearnedKeepsCurrentAndSettles) {
  rl::tracker_t t;
  const uint32_t s = t.begin(k_144_us).us;
  for (int i = 0; i < rl::k_warmup_windows; ++i) {
    t.on_pose_lag(0, 100, 60, 1);
  }
  // 換到半速：沒學過＝lead 不動；前 k_div_settle_windows 個可靠視窗不用
  EXPECT_FALSE(t.on_pose_lag(150, 100, 36, 2));
  EXPECT_EQ(t.current_us(), s);
  for (int i = 1; i < rl::k_div_settle_windows; ++i) {
    EXPECT_FALSE(t.on_pose_lag(150, 100, 36, 2));
  }
  const auto u = t.on_pose_lag(150, 100, 36, 2);
  ASSERT_TRUE(u);
  EXPECT_EQ(u->to_us, s + (uint32_t) rl::k_max_step_us);
}

TEST(VrRuntimeLeadHalf, SparseSecondsAndStalePool) {
  rl::tracker_t t;
  const uint32_t s = t.begin(k_144_us).us;
  for (int i = 0; i < rl::k_warmup_windows; ++i) {
    t.on_pose_lag(0, 100, 60, 1);
  }
  // 少於 k_pool_floor 的秒整秒丟掉
  for (int i = 0; i < 20; ++i) {
    EXPECT_FALSE(t.on_pose_lag(150, rl::k_pool_floor - 1, 60, 1));
  }
  EXPECT_EQ(t.current_us(), s);
  // 每秒 10 個：k_pool_max_windows 秒才 40 個，湊不到 60 → 從頭重來，永遠不採用（太稀疏的落後不拿來調）
  for (int i = 0; i < 20; ++i) {
    EXPECT_FALSE(t.on_pose_lag(150, 10, 60, 1));
  }
  EXPECT_EQ(t.current_us(), s);
  auto sum = t.take_summary();
  ASSERT_TRUE(sum) << "一個視窗都沒採用也要有摘要（看得出為什麼沒動）";
  EXPECT_EQ(sum->windows, 0u);
  EXPECT_EQ(sum->sparse, 20u);
  // 每秒 20 個：三秒湊滿 60 → 一個視窗，落後是加權平均
  EXPECT_FALSE(t.on_pose_lag(100, 20, 60, 1));
  EXPECT_FALSE(t.on_pose_lag(100, 20, 60, 1));
  const auto u = t.on_pose_lag(100, 20, 60, 1);
  ASSERT_TRUE(u);
  EXPECT_EQ(u->ema_us, 10000);
}

// §VR-DEV-NOLEARN（2026-12-19）：開發用無人場次（client 帶 vrDev）照常用既有的學到值、場次內照常調整，但不寫回
TEST(VrRuntimeLead, DevSessionAdjustsButDoesNotSave) {
  rl::tracker_t t;
  // 第一場就是開發用場次：調整之後，下一個一般場次仍從預設起點開始
  const auto d0 = t.begin(k_144_us, 1, false);
  EXPECT_FALSE(d0.learned);
  EXPECT_FALSE(d0.persist);
  for (int i = 0; i < 40; ++i) {
    const int32_t lag_us = (int32_t) (d0.us + 6000) - (int32_t) t.current_us();
    t.on_pose_lag((int16_t) (lag_us / 100), 100, 60);
  }
  EXPECT_GT(t.current_us(), d0.us + 3000);
  const auto s = t.begin(k_144_us);
  EXPECT_TRUE(s.persist);
  EXPECT_FALSE(s.learned);
  EXPECT_EQ(s.us, k_144_us + rl::k_default_extra_us);
  // 一般場次學到值之後，開發用場次從它開始、調走，下一個一般場次還是那個值
  for (int i = 0; i < 40; ++i) {
    const int32_t lag_us = (int32_t) (s.us + 6000) - (int32_t) t.current_us();
    t.on_pose_lag((int16_t) (lag_us / 100), 100, 60);
  }
  const uint32_t learned = t.current_us();
  const auto d1 = t.begin(k_144_us, 1, false);
  EXPECT_TRUE(d1.learned);
  EXPECT_EQ(d1.us, learned);
  for (int i = 0; i < 40; ++i) {
    const int32_t lag_us = (int32_t) (learned - 9000) - (int32_t) t.current_us();
    t.on_pose_lag((int16_t) (lag_us / 100), 100, 60);
  }
  EXPECT_LT(t.current_us(), learned - 5000);
  const auto s2 = t.begin(k_144_us);
  EXPECT_TRUE(s2.learned);
  EXPECT_EQ(s2.us, learned);
}

// §VR-RT-PACE：場次中途換更新率——提前量照週期的差平移，換回來是原本的值，各更新率分開學
TEST(VrRuntimeLead, RetuneFollowsTheDisplayPeriod) {
  rl::tracker_t t;
  EXPECT_FALSE(t.retune(8333).has_value());  // 沒有場次
  const uint32_t start = t.begin(k_144_us).us;
  EXPECT_FALSE(t.retune(k_144_us).has_value());  // 沒有變
  const auto a = t.retune(11111);
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(*a, start + (11111 - k_144_us));
  // 換完的頭幾個視窗混著舊週期的影像，不調
  EXPECT_FALSE(t.on_pose_lag(80, 100, 60).has_value());
  for (int i = 0; i < 40; ++i) {
    t.on_pose_lag((int16_t) (((int32_t) (*a + 4000) - (int32_t) t.current_us()) / 100), 100, 60);
  }
  const uint32_t at90 = t.current_us();
  EXPECT_NEAR((double) at90, (double) (*a + 4000), 1500.0);
  const auto b = t.retune(k_144_us);
  ASSERT_TRUE(b.has_value());
  EXPECT_NEAR((double) *b, (double) (at90 - (11111 - k_144_us)), 1.0);  // 144 這一場還沒學過：平移
  const auto c = t.retune(11111);
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(*c, at90);  // 90 學過了
  // 場次內的調整範圍也跟著平移
  for (int i = 0; i < 200; ++i) {
    t.on_pose_lag(-300, 100, 60);
  }
  EXPECT_EQ(t.current_us(), start + (11111 - k_144_us) - rl::k_session_drift_us);
}

// ── §VR-HEAD-SMOOTH（2026-12-26）：頭部線加速度估計與 HeadAcc 發布 ──────────────────────────────────────
namespace {
  constexpr double k_pi = 3.14159265358979323846;
  constexpr int64_t k_step_576_ns = 1736111;  // 約 576 Hz 的姿態間隔
}

TEST(VrRuntimeLeadHead, SineTracksAnalyticWithThirtyMsLag) {
  rl::head_acc_t a;
  constexpr double A = 0.05;  // 5 cm 擺幅
  const double w = 2.0 * k_pi * 1.0;  // 1 Hz
  const double dt = 1.0 / 576.0;
  std::vector<double> ts, vals;
  for (int i = 0; i < 3 * 576; ++i) {
    const int64_t t_ns = std::llround((double) i * dt * 1e9);
    const double t = (double) t_ns * 1e-9;
    const float v[3] {static_cast<float>(A * w * std::cos(w * t)), 0.0f, 0.0f};
    a.on_sample(v, t_ns);
    if (t >= 1.5) {
      ts.push_back(t);
      vals.push_back(a.lin[0]);
    }
  }
  ASSERT_GT(ts.size(), 500u);
  // 以 o = C·sin(wt) + D·cos(wt) 擬合，相位落後＝(π − φ)/w；解析加速度是 −A·w²·sin(wt)
  double Sss = 0, Scc = 0, Ssc = 0, Sso = 0, Sco = 0;
  for (size_t i = 0; i < ts.size(); ++i) {
    const double s = std::sin(w * ts[i]);
    const double c = std::cos(w * ts[i]);
    Sss += s * s;
    Scc += c * c;
    Ssc += s * c;
    Sso += s * vals[i];
    Sco += c * vals[i];
  }
  const double det = Sss * Scc - Ssc * Ssc;
  ASSERT_GT(det, 0.0);
  const double C = (Sso * Scc - Sco * Ssc) / det;
  const double D = (Sco * Sss - Sso * Ssc) / det;
  const double amp = std::hypot(C, D);
  const double phi = std::atan2(D, C);
  const double lag_s = (k_pi - phi) / w;
  EXPECT_NEAR(lag_s, rl::head_acc_t::k_acc_tau_s, 0.005) << "一階平滑 τ＝30 ms 的相位延遲約 30 ms";
  EXPECT_NEAR(amp, A * w * w, 0.1 * A * w * w);
  double max_err = 0.0;
  for (size_t i = 0; i < ts.size(); ++i) {
    const double analytic = -A * w * w * std::sin(w * (ts[i] - rl::head_acc_t::k_acc_tau_s));
    max_err = std::max(max_err, std::abs(vals[i] - analytic));
  }
  EXPECT_LT(max_err, 0.1) << "與解析加速度（延遲 30 ms）的最大誤差 " << max_err << " m/s²";
}

TEST(VrRuntimeLeadHead, SampleRate576And144AgreeWithinTenPercent) {
  const double w = 2.0 * k_pi * 1.0;
  constexpr double A = 0.05;
  auto run = [&](int rate) {
    rl::head_acc_t a;
    std::vector<double> out;
    const int stride = rate / 144;
    for (int i = 0; i <= rate * 2; ++i) {
      const int64_t t_ns = std::llround((double) i / rate * 1e9);
      const double t = (double) t_ns * 1e-9;
      const float v[3] {static_cast<float>(A * w * std::cos(w * t)), 0.0f, 0.0f};
      a.on_sample(v, t_ns);
      if (i % stride == 0 && t >= 1.0) {
        out.push_back(a.lin[0]);
      }
    }
    return out;
  };
  const auto hi = run(576);
  const auto lo = run(144);
  ASSERT_EQ(hi.size(), lo.size());
  ASSERT_GT(hi.size(), 100u);
  double max_v = 0.0, max_d = 0.0;
  for (size_t i = 0; i < hi.size(); ++i) {
    max_v = std::max(max_v, std::abs(hi[i]));
    max_d = std::max(max_d, std::abs(hi[i] - lo[i]));
  }
  EXPECT_GT(max_v, 1.0);
  EXPECT_LT(max_d, 0.10 * max_v) << "576 Hz 與 144 Hz 最大差 " << max_d << " / " << max_v;
}

TEST(VrRuntimeLeadHead, GapDuplicateAndBackwardSamples) {
  rl::head_acc_t a;
  const int64_t t0 = 1'000'000'000;
  float v[3] {0.0f, 0.0f, 0.0f};
  a.on_sample(v, t0);
  EXPECT_EQ(a.lin[0], 0.0f);
  // 速度以約 10 m/s² 上升：第一個非零樣本
  float v1[3] {0.01736111f, 0.0f, 0.0f};
  a.on_sample(v1, t0 + k_step_576_ns);
  const float steady = a.lin[0];
  ASSERT_GT(steady, 0.1f);
  // 同一筆重複：不更新、輸出逐位不變
  a.on_sample(v1, t0 + k_step_576_ns);
  EXPECT_EQ(a.lin[0], steady);
  // dt < 0.3 ms 的樣本（即使速度差很多）也不更新，並保留原本的基準
  float huge[3] {1000.0f, 0.0f, 0.0f};
  a.on_sample(huge, t0 + k_step_576_ns + 200'000);
  EXPECT_EQ(a.lin[0], steady);
  // 下一筆正常樣本要從原本的基準算（速度延續 10 m/s²，不是從 1000 算）
  float v2[3] {0.03472222f, 0.0f, 0.0f};
  a.on_sample(v2, t0 + 2 * k_step_576_ns);
  EXPECT_GT(a.lin[0], steady);
  EXPECT_LT(a.lin[0], 2.0f);
  // 空窗 > 30 ms：加速度歸零，以這一筆重新開始
  float v5[3] {5.0f, 0.0f, 0.0f};
  const int64_t after_gap = t0 + 2 * k_step_576_ns + 31'000'000;
  a.on_sample(v5, after_gap);
  EXPECT_EQ(a.lin[0], 0.0f);
  EXPECT_EQ(a.lin[1], 0.0f);
  EXPECT_EQ(a.lin[2], 0.0f);
  // 回來的下一筆照常更新（基準是空窗後那一筆）
  float v51[3] {5.1f, 0.0f, 0.0f};
  a.on_sample(v51, after_gap + k_step_576_ns);
  EXPECT_GT(a.lin[0], 0.0f);
  // 小幅倒退（時鐘對映往下修正）：估計留著，只換基準——下一筆同速度的樣本算出來是減速中，不是從舊基準暴衝
  const float kept = a.lin[0];
  a.on_sample(v51, after_gap + k_step_576_ns - 5'000'000);
  EXPECT_EQ(a.lin[0], kept);
  a.on_sample(v51, after_gap + 2 * k_step_576_ns - 5'000'000);
  EXPECT_LT(a.lin[0], kept);
  EXPECT_GT(a.lin[0], 0.9f * kept);
  // 倒退超過 30 ms：換了時鐘，歸零重來
  a.on_sample(v, after_gap - 40'000'000);
  EXPECT_EQ(a.lin[0], 0.0f);
  // 30 ms 正好不算空窗（> 30 才重來）
  const int64_t base = after_gap + 10'000'000;
  a.on_sample(v, base);
  float v30[3] {0.5f, 0.0f, 0.0f};
  a.on_sample(v30, base + 30'000'000);
  EXPECT_GT(a.lin[0], 0.0f);
}

TEST(VrRuntimeLeadHead, LengthCappedByScalingNotPerAxis) {
  rl::head_acc_t a;
  const int64_t t0 = 2'000'000'000;
  float v[3] {0.0f, 0.0f, 0.0f};
  a.on_sample(v, t0);
  for (int i = 1; i <= 600; ++i) {
    const int64_t t_ns = t0 + (int64_t) i * k_step_576_ns;
    const double t = (double) t_ns * 1e-9;
    const float vi[3] {static_cast<float>(30.0 * t), static_cast<float>(40.0 * t), 0.0f};  // 加速度 (30, 40, 0) → 50 m/s²
    a.on_sample(vi, t_ns);
    EXPECT_LE(a.length(), 20.0001);
  }
  EXPECT_NEAR(a.length(), 20.0, 1e-3);
  EXPECT_NEAR(a.lin[0], 12.0, 0.02);
  EXPECT_NEAR(a.lin[1], 16.0, 0.02);
  EXPECT_NEAR(a.lin[2], 0.0, 1e-6);
}

TEST(VrRuntimeLeadHead, NonFiniteInputRestarts) {
  rl::head_acc_t a;
  const int64_t t0 = 3'000'000'000;
  float v[3] {0.0f, 0.0f, 0.0f};
  a.on_sample(v, t0);
  float v1[3] {0.02f, 0.0f, 0.0f};
  a.on_sample(v1, t0 + k_step_576_ns);
  ASSERT_GT(a.lin[0], 0.1f);
  float nan_v[3] {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f};
  a.on_sample(nan_v, t0 + 2 * k_step_576_ns);
  EXPECT_EQ(a.lin[0], 0.0f);
  EXPECT_EQ(a.lin[1], 0.0f);
  EXPECT_EQ(a.lin[2], 0.0f);
  // 非有限樣本不當基準：下一個有限樣本重新開始（還是 0）
  float v10[3] {10.0f, 0.0f, 0.0f};
  a.on_sample(v10, t0 + 3 * k_step_576_ns);
  EXPECT_EQ(a.lin[0], 0.0f);
  float v105[3] {10.5f, 0.0f, 0.0f};
  a.on_sample(v105, t0 + 4 * k_step_576_ns);
  EXPECT_TRUE(std::isfinite(a.lin[0]) && std::isfinite(a.lin[1]) && std::isfinite(a.lin[2]));
  EXPECT_GT(a.lin[0], 0.0f);
  EXPECT_LE(a.length(), 20.0001);
  // Inf 也當作重來
  float inf_v[3] {0.0f, std::numeric_limits<float>::infinity(), 0.0f};
  a.on_sample(inf_v, t0 + 5 * k_step_576_ns);
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(std::isfinite(a.lin[i]));
    EXPECT_EQ(a.lin[i], 0.0f);
  }
}

TEST(VrRuntimeLeadHead, PublisherResetsOnTrackingLossEpochChangeAndLeadZero) {
  rl::publisher_t pub;
  const uint8_t hm = viple_xr::kTrkHmd;
  auto feed = [&](int64_t now_ns, float vx, uint8_t flags, uint16_t epoch, uint32_t lead_us) {
    viple_xr::TrackPose pose[3] {};
    for (auto &p : pose) {
      p.rot[3] = 1.0f;
    }
    pose[0].lin_vel[0] = vx;
    viple_xr::TrackInput in[2] {};
    return pub.process(pose, in, flags, now_ns, now_ns, lead_us, k_144_ns, epoch);
  };
  const int64_t t0 = 5'000'000'000;
  feed(t0, 0.0f, hm, 3, 40000);
  feed(t0 + k_step_576_ns, 0.02f, hm, 3, 40000);
  const float acc = pub.head_acc().lin[0];
  ASSERT_GT(acc, 0.1f);
  const auto st = pub.take_stats();
  EXPECT_GT(st.head_acc_max, 0.1);
  // 頭沒有在追蹤：歸零
  feed(t0 + 2 * k_step_576_ns, 0.04f, 0, 3, 40000);
  EXPECT_EQ(pub.head_acc().lin[0], 0.0f);
  EXPECT_EQ(pub.head_acc().lin[1], 0.0f);
  EXPECT_EQ(pub.head_acc().lin[2], 0.0f);
  // 恢復追蹤：第一筆重新建立基準（輸出 0），第二筆才更新
  feed(t0 + 3 * k_step_576_ns, 0.06f, hm, 3, 40000);
  EXPECT_EQ(pub.head_acc().lin[0], 0.0f);
  feed(t0 + 4 * k_step_576_ns, 0.08f, hm, 3, 40000);
  EXPECT_GT(pub.head_acc().lin[0], 0.0f);
  // space_epoch 改變：歸零重來
  feed(t0 + 5 * k_step_576_ns, 0.10f, hm, 4, 40000);
  EXPECT_EQ(pub.head_acc().lin[0], 0.0f);
  feed(t0 + 6 * k_step_576_ns, 0.12f, hm, 4, 40000);
  EXPECT_GT(pub.head_acc().lin[0], 0.0f);
  // lead＝0 的提早回傳：不可留下殘值
  feed(t0 + 7 * k_step_576_ns, 0.14f, hm, 4, 0);
  EXPECT_EQ(pub.head_acc().lin[0], 0.0f);
  feed(t0 + 8 * k_step_576_ns, 0.16f, hm, 4, 40000);
  EXPECT_EQ(pub.head_acc().lin[0], 0.0f);
  feed(t0 + 9 * k_step_576_ns, 0.18f, hm, 4, 40000);
  EXPECT_GT(pub.head_acc().lin[0], 0.0f);
}

TEST(VrRuntimeLead, LeadZeroLeavesAllPosesAndTimeUntouched) {
  rl::publisher_t pub;
  const uint8_t flags = viple_xr::kTrkHmd | viple_xr::kTrkLeft | viple_xr::kTrkRight;
  for (int i = 0; i < 8; ++i) {
    viple_xr::TrackPose pose[3] {pose_at(0.1 * i, 2.0), pose_at(0.2 + 0.1 * i, -1.5), pose_at(-0.3 - 0.1 * i, 0.8)};
    viple_xr::TrackInput in[2] {};
    in[0].trigger = (i & 1) ? 0xFFFF : 0;
    in[1].buttons = (i & 2) ? viple_xr::kBtnTrigger : 0u;
    const viple_xr::TrackPose before[3] {pose[0], pose[1], pose[2]};
    const viple_xr::TrackInput in_before[2] {in[0], in[1]};
    const int64_t pt = 6'000'000'000ll + (int64_t) i * k_step_576_ns;
    const int64_t got = pub.process(pose, in, flags, pt, pt - 1'000'000, 0, k_144_ns, 1);
    ASSERT_EQ(got, pt);
    ASSERT_EQ(0, std::memcmp(pose, before, sizeof(pose)));
    ASSERT_EQ(0, std::memcmp(in, in_before, sizeof(in)));
    ASSERT_EQ(pub.head_acc().lin[0], 0.0f);
  }
}

TEST(VrRuntimeLead, HandsOutputBitwiseSameAsCtrlPredictor) {
  rl::publisher_t pub;
  vrdrv::ctrl_predictor_t ref[2];
  viple_xr::TrackInput in[2] {};
  const uint8_t flags = viple_xr::kTrkHmd | viple_xr::kTrkLeft | viple_xr::kTrkRight;
  const uint32_t lead_us = 40000;
  for (int i = 0; i < 400; ++i) {
    const int64_t arrival = 10'000'000'000ll + (int64_t) i * 1'736'111;
    const int64_t pose_time = arrival + 23'000'000ll;
    const double ts = static_cast<double>(pose_time) * 1e-9;
    viple_xr::TrackPose pose[3] {
      pose_at(0.03 * std::sin(6.0 * ts), 0.18 * std::cos(6.0 * ts)),
      pose_at(0.2 + 0.4 * std::sin(3.0 * ts), 1.2 * std::cos(3.0 * ts)),
      pose_at(-0.2 + 0.35 * std::cos(2.5 * ts), -0.9 * std::sin(2.5 * ts)),
    };
    in[0].trigger = (i % 200 >= 50 && i % 200 < 150) ? 0xFFFF : 0;
    in[1].buttons = (i % 120 < 30) ? viple_xr::kBtnTrigger : 0u;
    viple_xr::TrackPose ref_pose[3] {pose[0], pose[1], pose[2]};
    const viple_xr::TrackInput ref_in[2] {in[0], in[1]};
    const int64_t got = pub.process(pose, in, flags, pose_time, arrival, lead_us, k_144_ns, 7);
    ASSERT_EQ(got, pose_time - (int64_t) lead_us * 1000);
    const double e = rl::ctrl_extrap_s(lead_us, k_144_ns, pose_time, arrival);
    for (int h = 0; h < 2; ++h) {
      const bool held = ref_in[h].trigger >= 0x2000 || (ref_in[h].buttons & viple_xr::kBtnTrigger) != 0;
      viple_xr::TrackPose &p = ref_pose[1 + h];
      ref[h].on_fresh(p.pos, p.rot, p.lin_vel, p.ang_vel, pose_time, e, held, arrival, 1000000000ll);
      ref[h].apply(p.pos, p.rot, p.lin_vel, p.ang_vel);
    }
    ASSERT_EQ(0, std::memcmp(pose, ref_pose, sizeof(pose))) << "第 " << i << " 筆姿態要與 ctrl_predictor_t 逐位相同";
    ASSERT_EQ(0, std::memcmp(in, ref_in, sizeof(in))) << "第 " << i << " 筆輸入不可被改動";
  }
}

// §VR-HEAD-SMOOTH 第二輪（2026-12-27）：角加速度用同一個 head_acc_t，長度上限 80 rad/s²
TEST(VrRuntimeLeadHead, AngularAccelerationUsesSameEstimatorCappedAtEighty) {
  rl::head_acc_t a(rl::head_acc_t::k_ang_acc_max);
  EXPECT_DOUBLE_EQ(a.max_len(), 80.0);
  rl::head_acc_t lin;
  EXPECT_DOUBLE_EQ(lin.max_len(), 20.0);
  const int64_t t0 = 2'000'000'000;
  float w0[3] {0.0f, 0.0f, 0.0f};
  a.on_sample(w0, t0);
  for (int i = 1; i <= 600; ++i) {
    const int64_t t_ns = t0 + (int64_t) i * k_step_576_ns;
    const double t = (double) t_ns * 1e-9;
    const float wi[3] {static_cast<float>(120.0 * t), static_cast<float>(160.0 * t), 0.0f};  // 角加速度 (120,160,0) → 200 rad/s²
    a.on_sample(wi, t_ns);
    EXPECT_LE(a.length(), 80.0001);
  }
  EXPECT_NEAR(a.length(), 80.0, 1e-3);
  EXPECT_NEAR(a.lin[0], 48.0, 0.05);
  EXPECT_NEAR(a.lin[1], 64.0, 0.05);
  EXPECT_NEAR(a.lin[2], 0.0, 1e-6);
}

TEST(VrRuntimeLeadHead, PublisherAngularAccelerationResetsWithLinear) {
  rl::publisher_t pub;
  const uint8_t hm = viple_xr::kTrkHmd;
  auto feed = [&](int64_t now_ns, float wx, uint8_t flags, uint16_t epoch, uint32_t lead_us) {
    viple_xr::TrackPose pose[3] {};
    for (auto &p : pose) {
      p.rot[3] = 1.0f;
    }
    pose[0].ang_vel[0] = wx;
    viple_xr::TrackInput in[2] {};
    return pub.process(pose, in, flags, now_ns, now_ns, lead_us, k_144_ns, epoch);
  };
  const int64_t t0 = 5'000'000'000;
  feed(t0, 0.0f, hm, 3, 40000);
  feed(t0 + k_step_576_ns, 0.02f, hm, 3, 40000);
  const float ang_acc = pub.head_ang_acc().lin[0];
  ASSERT_GT(ang_acc, 0.1f);
  const auto st = pub.take_stats();
  EXPECT_GT(st.head_ang_acc_max, 0.1);
  // 頭沒有在追蹤：線加速度與角加速度一起歸零
  feed(t0 + 2 * k_step_576_ns, 0.04f, 0, 3, 40000);
  EXPECT_EQ(pub.head_acc().lin[0], 0.0f);
  EXPECT_EQ(pub.head_ang_acc().lin[0], 0.0f);
  // 恢復追蹤：第一筆重新建立基準，第二筆才更新
  feed(t0 + 3 * k_step_576_ns, 0.06f, hm, 3, 40000);
  EXPECT_EQ(pub.head_ang_acc().lin[0], 0.0f);
  feed(t0 + 4 * k_step_576_ns, 0.08f, hm, 3, 40000);
  EXPECT_GT(pub.head_ang_acc().lin[0], 0.0f);
  // space_epoch 改變：一起歸零重來
  feed(t0 + 5 * k_step_576_ns, 0.10f, hm, 4, 40000);
  EXPECT_EQ(pub.head_ang_acc().lin[0], 0.0f);
  feed(t0 + 6 * k_step_576_ns, 0.12f, hm, 4, 40000);
  EXPECT_GT(pub.head_ang_acc().lin[0], 0.0f);
  // lead＝0 的提早回傳：不留殘值
  feed(t0 + 7 * k_step_576_ns, 0.14f, hm, 4, 0);
  EXPECT_EQ(pub.head_ang_acc().lin[0], 0.0f);
  feed(t0 + 8 * k_step_576_ns, 0.16f, hm, 4, 40000);
  EXPECT_EQ(pub.head_ang_acc().lin[0], 0.0f);
  feed(t0 + 9 * k_step_576_ns, 0.18f, hm, 4, 40000);
  EXPECT_GT(pub.head_ang_acc().lin[0], 0.0f);
  pub.reset();
  EXPECT_EQ(pub.head_ang_acc().lin[0], 0.0f);
  EXPECT_EQ(pub.head_ang_acc().lin[1], 0.0f);
  EXPECT_EQ(pub.head_ang_acc().lin[2], 0.0f);
}
