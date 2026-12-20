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
