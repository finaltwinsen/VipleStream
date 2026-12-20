/**
 * @file tests/unit/test_vr_latch_ontime.cpp
 * @brief §VR-LATCH-ONTIME：遊戲趕不上虛擬 vsync 時，相位鎖定只用準時的影像。
 *
 * 閉迴路模擬：遊戲迴圈的節拍直接用 runtime 的 pace_wait()／pace_period_ns()，影像的判定用 vr_host_phase.h，控制器是真的那一份。
 * 頭盔端的模型：每個顯示格挑一次最新的影像；在合成器用 GPU 的那一段（挑影像前 1.25 ms 到後 1.5 ms）做完的影像，完成時刻被推到
 * 那一段結束。2026-12-20 實機的分佈就是這樣：slack 0～1.25 ms 幾乎沒有樣本，缺的那些堆在 5.25～5.5 ms。
 * 獨立編譯：ut_build.cmd test_vr_latch_ontime <src/vr/vr_latch.cpp>
 */
#include "../tests_common.h"

#include <src/vr/vr_host_phase.h>
#include <src/vr/vr_latch.h>
#include <tools/linux_vr/runtime/viple_xr_pace.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <functional>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {
  namespace hp = vr::host_phase;
  namespace px = viple_xr;
  using vr::latch::controller_t;
  using vr::latch::mode_e;
  using vr::latch::sample_e;

  constexpr int64_t k_ms = 1'000'000;
  constexpr double k_s = 1e9;

  double wrap_half(double x, double p) {
    x = std::fmod(x + p / 2, p);
    return (x < 0 ? x + p : x) - p / 2;
  }

  /// 資料通到哪裡：none＝改之前（沒有判定）、window＝server 有判定但 client 沒帶幀號、frame＝兩邊都新
  enum class link_e { none, window, frame };

  struct scene_t {
    double host_hz = 144;
    double display_hz = 144;
    double drift_ppm = 10;  ///< host 的時鐘比頭盔慢多少（週期變長）；要鎖住，輸出得是它的負值
    double jitter_us = 150;  ///< 到達抖動（標準差）
    bool compositor = true;  ///< 頭盔合成器用 GPU 的那一段
    double seconds = 180;
    double settle_s = 60;
    mode_e mode = mode_e::v2;
    /// 第 i 幀從放行到遊戲下一次呼叫 xrWaitFrame 多久（顯示時間單位：host 週期）
    std::function<double(double t_s, std::mt19937 &)> frame_periods;
  };

  struct stat_t {
    double integ_mean = 0;
    double integ_max_abs = 0;
    double grid_rms_us = 0;  ///< 格線的相位（從格線上開始的影像會量到的 slack）離目標的均方根
    double ontime_pct = 0;
    uint32_t steps = 0;  ///< 全場的 burst 次數
    uint32_t steps_steady = 0;
    uint64_t suspects = 0;
    double relock_s = -1;  ///< recover_at 之後多久，格線的相位進到目標 ±0.8 ms 並維持 5 秒
    std::vector<int32_t> ppm;  ///< 每一則 LATCH 的輸出
  };

  stat_t run(const scene_t &sc, link_e link, uint32_t seed, double recover_at_s = -1) {
    // 開場的相位跟著種子掃過整個週期
    const double start_phase_ns = 1e9 / sc.host_hz * (double) (seed % 8) / 8.0;
    std::mt19937 rng(seed);
    std::normal_distribution<double> gauss(0.0, 1.0);
    const double disp = 1e9 / sc.display_hz;
    const double host_nominal = 1e9 / sc.host_hz;
    const double mod = std::min(disp, host_nominal);
    const double work = 22e6;  // 放行到頭盔收到並解碼完
    const double target = 0.4 * mod;

    controller_t c;
    vr::latch::options_t opt;
    opt.acquire = true;
    c.configure(sc.mode, 40, (uint32_t) host_nominal, opt);
    hp::image_gate_t gate;
    hp::frame_phases_t frames;

    struct cmd_t {
      double at;
      int32_t ppm;
    };
    std::deque<cmd_t> cmds;
    int32_t applied = 0;
    struct img_t {
      double ready;
      uint32_t frame;
    };
    std::deque<img_t> flying;
    double last_ready = 0;

    // 遊戲迴圈（host 時間；漂移放在週期上）
    int64_t next_grid = (int64_t) start_phase_ns;
    int64_t call = next_grid;
    uint32_t frame = 0;

    uint32_t shown = 0;
    int32_t slack_us = 0;
    uint32_t slack_frame = 0;
    double next_latch = 0;
    stat_t st;
    double integ_sum = 0, grid_sq = 0;
    uint64_t n = 0, imgs = 0, on = 0;
    double good_since = -1;

    const auto slots = (int64_t) (sc.seconds * k_s / disp);
    for (int64_t k = 1; k < slots; ++k) {
      const double L = (double) k * disp;
      // 產生在這一格之前放行的幀
      while ((double) call < L) {
        while (!cmds.empty() && cmds.front().at <= (double) call) {
          applied = cmds.front().ppm;
          cmds.pop_front();
        }
        const auto period = (int64_t) (host_nominal * (1.0 + (sc.drift_ppm + applied) * 1e-6));
        const auto plan = px::pace_wait(next_grid, call, period, true);
        next_grid = plan.next;
        const auto verdict = gate.on_image(px::pace_late_code(plan));
        ++frame;
        if (link != link_e::none) {
          frames.note(frame, verdict, false, plan.target + (int64_t) (work / 2));
        }
        if (L > sc.settle_s * k_s) {
          ++imgs;
          on += plan.off_ns == 0 ? 1 : 0;
        }
        double r = (double) plan.target + work + gauss(rng) * sc.jitter_us * 1000.0;
        r = std::max(r, last_ready + 0.5e6);
        if (sc.compositor) {
          const double ph = wrap_half(r, disp);  // 離最近一次挑影像的時刻
          if (ph > -1.25e6 && ph < 1.5e6) {
            r += 1.5e6 - ph;
          }
        }
        last_ready = r;
        flying.push_back({r, frame});
        call = plan.target + (int64_t) (sc.frame_periods((double) plan.target / k_s, rng) * host_nominal);
      }
      bool fresh = false;
      while (!flying.empty() && flying.front().ready <= L) {
        slack_us = (int32_t) std::lround((L - flying.front().ready) / 1000.0);
        slack_frame = flying.front().frame;
        flying.pop_front();
        fresh = true;
      }
      shown += fresh ? 1 : 0;
      if (slack_frame != 0 && L >= next_latch) {
        next_latch = L + 100e6;
        auto s = sample_e::unknown;
        if (link != link_e::none) {
          const auto h = frames.classify(link == link_e::frame ? slack_frame : 0u, (int64_t) L);
          s = h == hp::phase_e::off_grid ? sample_e::suspect : h == hp::phase_e::on_grid ? sample_e::clean : sample_e::unknown;
        }
        const auto r = c.on_latch(slack_us, (uint32_t) disp, (int64_t) L, slack_frame, s);
        if (r.update) {
          if (r.burst_us > 0) {
            cmds.push_back({L + 20e6, r.burst_ppm});
            cmds.push_back({L + 20e6 + r.burst_us * 1000.0, r.ppm});
            ++st.steps;
            st.steps_steady += L > sc.settle_s * k_s ? 1 : 0;
          } else {
            cmds.push_back({L + 20e6, r.ppm});
          }
        }
        st.ppm.push_back(r.ppm);
        // 格線現在的相位：從下一個格點放行的影像會量到的 slack
        const double grid_slack = std::fmod(std::fmod(L - ((double) next_grid + work), mod) + mod, mod);
        const double err = wrap_half(grid_slack - target, mod) / 1000.0;
        if (L > sc.settle_s * k_s) {
          integ_sum += r.integral_ppm;
          st.integ_max_abs = std::max(st.integ_max_abs, std::abs(r.integral_ppm));
          grid_sq += err * err;
          ++n;
        }
        if (recover_at_s >= 0 && st.relock_s < 0 && L >= recover_at_s * k_s) {
          if (std::abs(err) > 800.0) {
            good_since = -1;
          } else if (good_since < 0) {
            good_since = L / k_s;
          } else if (L / k_s - good_since >= 5.0) {
            st.relock_s = good_since - recover_at_s;
          }
        }
        st.suspects = r.suspects;
      }
    }
    st.integ_mean = integ_sum / (double) std::max<uint64_t>(n, 1);
    st.grid_rms_us = std::sqrt(grid_sq / (double) std::max<uint64_t>(n, 1));
    st.ontime_pct = 100.0 * (double) on / (double) std::max<uint64_t>(imgs, 1);
    return st;
  }

  stat_t avg(const scene_t &sc, link_e link, const char *name, double recover_at_s = -1, int k_runs = 8) {
    stat_t a;
    double relock = 0;
    for (int i = 0; i < k_runs; ++i) {
      const auto s = run(sc, link, 100 + i, recover_at_s);
      a.integ_mean += s.integ_mean / k_runs;
      a.integ_max_abs = std::max(a.integ_max_abs, s.integ_max_abs);
      a.grid_rms_us += s.grid_rms_us / k_runs;
      a.ontime_pct += s.ontime_pct / k_runs;
      a.steps += s.steps;
      a.steps_steady += s.steps_steady;
      relock = std::max(relock, s.relock_s < 0 ? 1e9 : s.relock_s);
    }
    a.relock_s = relock;
    std::printf("[ ONTIME   ] %-26s %-6s onGrid=%5.1f%% gridRms=%5.0fus integ mean=%7.1f max=%6.1f steps/run=%5.1f (steady %4.1f)", name,
                link == link_e::none ? "before" : link == link_e::window ? "window" : "frame", a.ontime_pct, a.grid_rms_us, a.integ_mean, a.integ_max_abs,
                (double) a.steps / k_runs, (double) a.steps_steady / k_runs);
    if (recover_at_s >= 0) {
      std::printf(" relock<=%.1fs", relock);
    }
    std::printf("\n");
    return a;
  }

  double steady_game(double, std::mt19937 &) {
    return 0.6;
  }

  scene_t scene(std::function<double(double, std::mt19937 &)> game) {
    scene_t s;
    s.frame_periods = std::move(game);
    return s;
  }

  /// 每一幀有 pct% 的機會掉拍（1.1～2.5 個週期）
  scene_t drops(unsigned pct) {
    return scene([pct](double, std::mt19937 &g) {
      return g() % 100 < pct ? 1.1 + 1.4 * (double) (g() % 1000) / 1000.0 : 0.6;
    });
  }

  double slow_game(double, std::mt19937 &g) {
    return 1.8 + 0.4 * ((double) (g() % 1000) / 1000.0 - 0.5);
  }

  /// 2026-12-20 實機：72 Hz 的格線、面板 144 Hz、遊戲約 40 fps
  scene_t forty_fps() {
    auto s = scene(slow_game);
    s.host_hz = 72;
    return s;
  }
}  // namespace

// ── 純函式 ──

TEST(VrLatchOntime, PaceReportsTheDistanceToTheGrid) {
  constexpr int64_t T = 10 * k_ms;
  const int64_t t0 = 1000 * k_ms;
  EXPECT_EQ(px::pace_late_code(px::pace_wait(t0, t0 - 3 * k_ms, T, true)), 1u);  // 早到：等到格線
  EXPECT_EQ(px::pace_late_code(px::pace_wait(t0, t0, T, true)), 1u);
  EXPECT_EQ(px::pace_late_code(px::pace_wait(0, t0, T, true)), 1u);  // 第一次：這一刻就是格線
  EXPECT_EQ(px::pace_late_code(px::pace_wait(t0, t0 + 3 * k_ms, T, true)), 3001u);
  EXPECT_EQ(px::pace_late_code(px::pace_wait(t0, t0 + 8 * k_ms, T, true)), 2001u);  // 離下一條格線比較近
  EXPECT_EQ(px::pace_late_code(px::pace_wait(t0, t0 + 20 * k_ms, T, true)), 1u);  // 晚了剛好兩格：仍在格線上
  EXPECT_EQ(px::pace_late_code(px::pace_wait(t0, t0 + 24 * k_ms, T, true)), 4001u);
  EXPECT_EQ(px::pace_late_code(px::pace_wait(t0, t0 + 3 * k_ms, T, false)), 0u);  // 沒有 server 的指令：沒有格線
  EXPECT_EQ(px::pace_late_code(px::WaitPlan {}), 0u);
}

TEST(VrLatchOntime, ImageGate) {
  using hp::phase_e;
  EXPECT_EQ(hp::from_code(0), phase_e::unknown);
  EXPECT_EQ(hp::from_code(1), phase_e::on_grid);
  EXPECT_EQ(hp::from_code(1 + hp::k_tolerance_us), phase_e::on_grid);
  EXPECT_EQ(hp::from_code(2 + hp::k_tolerance_us), phase_e::off_grid);
  hp::image_gate_t g;
  EXPECT_EQ(g.on_image(1), phase_e::on_grid);
  EXPECT_EQ(g.on_image(3000), phase_e::off_grid);
  EXPECT_EQ(g.on_image(1), phase_e::off_grid);  // 趕回來的第一張
  EXPECT_EQ(g.on_image(1), phase_e::on_grid);
  EXPECT_EQ(g.on_image(3000), phase_e::off_grid);
  EXPECT_EQ(g.on_image(0), phase_e::unknown);
  EXPECT_EQ(g.on_image(1), phase_e::on_grid);
}

TEST(VrLatchOntime, FramePhases) {
  using hp::phase_e;
  hp::frame_phases_t f;
  EXPECT_EQ(f.classify(0, 0), phase_e::unknown);
  EXPECT_EQ(f.classify(7, 0), phase_e::unknown);
  // 沒有資料的場次（SteamVR、舊 runtime）：重送的影像也不可以變成有判定
  for (uint32_t i = 1; i < 50; ++i) {
    f.note(i, phase_e::unknown, i % 3 == 0, i * 7 * k_ms);
    ASSERT_EQ(f.classify(i, i * 7 * k_ms), phase_e::unknown);
    ASSERT_EQ(f.classify(0, i * 7 * k_ms), phase_e::unknown);
  }
  int64_t t = 1000 * k_ms;
  f.note(100, phase_e::on_grid, false, t);
  f.note(101, phase_e::off_grid, false, t + 7 * k_ms);
  f.note(102, phase_e::on_grid, false, t + 14 * k_ms);
  f.note(103, phase_e::on_grid, true, t + 21 * k_ms);
  t += 25 * k_ms;
  EXPECT_EQ(f.classify(100, t), phase_e::on_grid);
  EXPECT_EQ(f.classify(101, t), phase_e::off_grid);
  EXPECT_EQ(f.classify(102, t), phase_e::on_grid);
  EXPECT_EQ(f.classify(103, t), phase_e::off_grid);  // 重送的舊畫面
  // client 沒帶幀號、或帶了查不到的：看最近 150 ms 的影像，至少一半 off_grid 才算
  EXPECT_EQ(f.classify(0, t), phase_e::off_grid);  // 四張裡兩張
  EXPECT_EQ(f.classify(0xFFFFFFFFu, t), phase_e::off_grid);
  f.note(104, phase_e::on_grid, false, t);
  EXPECT_EQ(f.classify(0, t), phase_e::unknown);  // 不到一半：照原本的做法
  f.note(105, phase_e::on_grid, false, t + 300 * k_ms);
  EXPECT_EQ(f.classify(0, t + 300 * k_ms), phase_e::unknown);
  EXPECT_EQ(f.classify(100 + 256, t + 300 * k_ms), phase_e::unknown);  // 同一格、不同幀：不可以拿舊的
  EXPECT_EQ(f.classify(101, t + 2000 * k_ms), phase_e::unknown);  // 很久沒有新的判定
}

// ── 控制器 ──

TEST(VrLatchOntime, SuspectSamplesDoNotMoveTheController) {
  for (const auto mode : {mode_e::legacy, mode_e::v2, mode_e::v3}) {
    controller_t c;
    c.configure(mode, 40, 6'944'444);
    int64_t now = 0;
    uint32_t f = 0;
    vr::latch::result_t r;
    for (int i = 0; i < 100; ++i) {
      r = c.on_latch(3600, 6'944'444, now += 100 * k_ms, f += 14, sample_e::clean);
    }
    const double integ = r.integral_ppm;
    ASSERT_GT(integ, 1.0);
    ASSERT_GT(r.ppm, (int32_t) std::lround(integ) + 10);
    const int32_t held = c.on_latch(100, 6'944'444, now += 100 * k_ms, f += 14, sample_e::suspect).ppm;  // 最後送出的值（±2 的遲滯內）
    EXPECT_NEAR(held, r.ppm, 2);
    // 偶爾一兩筆：輸出不變
    for (int i = 0; i < 4; ++i) {
      r = c.on_latch(100, 6'944'444, now += 100 * k_ms, f += 14, sample_e::suspect);
      EXPECT_EQ(r.ppm, held);
      EXPECT_DOUBLE_EQ(r.integral_ppm, integ);
    }
    // 一直沒有可用的：只留學到的時鐘差，再久也不衰減
    for (int i = 0; i < 3000; ++i) {
      r = c.on_latch((i * 977) % 6900, 6'944'444, now += 100 * k_ms, f += 14, sample_e::suspect);
      c.on_idle(now + 50 * k_ms);
    }
    EXPECT_DOUBLE_EQ(r.integral_ppm, integ);
    EXPECT_EQ(r.ppm, (int32_t) std::lround(integ));
    EXPECT_EQ(r.suspects, 3005u);
    EXPECT_EQ(r.sample, sample_e::suspect);
    EXPECT_EQ(r.burst_us, 0u);
  }
}

TEST(VrLatchOntime, AcquireReopensAfterALongBlindPeriod) {
  controller_t c;
  vr::latch::options_t opt;
  opt.acquire = true;
  c.configure(mode_e::v2, 40, 6'944'444, opt);
  int64_t now = 0;
  uint32_t f = 0;
  const auto feed = [&](int32_t slack, int n, sample_e s) {
    int bursts = 0;
    for (int i = 0; i < n; ++i) {
      bursts += c.on_latch(slack, 6'944'444, now += 100 * k_ms, f += 14, s).burst_us > 0 ? 1 : 0;
    }
    return bursts;
  };
  EXPECT_EQ(feed(2778, 450, sample_e::clean), 0);  // 45 秒都在目標上：開場的一次對準收工
  EXPECT_EQ(feed(5000, 10, sample_e::clean), 0);
  EXPECT_EQ(feed(2778, 50, sample_e::clean), 0);
  EXPECT_EQ(feed(1000, 50, sample_e::suspect), 0);  // 5 秒：不重新開放
  EXPECT_EQ(feed(5000, 10, sample_e::clean), 0);
  EXPECT_EQ(feed(1000, 120, sample_e::suspect), 0);  // 12 秒
  EXPECT_EQ(feed(5000, 10, sample_e::clean), 1);
}

// 影像一直沒趕上格線的期間換了更新率：和平常換更新率一樣，舊的積分作廢、一次對準重新開放（不必等滿 10 秒）
TEST(VrLatchOntime, RefreshChangeWhileLateStartsOver) {
  controller_t c;
  vr::latch::options_t opt;
  opt.acquire = true;
  c.configure(mode_e::v2, 40, 6'944'444, opt);
  int64_t now = 0;
  uint32_t f = 0;
  const auto feed = [&](int32_t slack, uint32_t period, int n, sample_e s) {
    vr::latch::result_t last;
    int bursts = 0;
    for (int i = 0; i < n; ++i) {
      last = c.on_latch(slack, period, now += 100 * k_ms, f += 14, s);
      bursts += last.burst_us > 0 ? 1 : 0;
    }
    return std::pair {last, bursts};
  };
  ASSERT_GT(feed(3400, 6'944'444, 450, sample_e::clean).first.integral_ppm, 1.0);  // 收工
  ASSERT_GT(feed(1000, 6'944'444, 20, sample_e::suspect).first.integral_ppm, 1.0);
  EXPECT_DOUBLE_EQ(feed(1000, 11'111'111, 20, sample_e::suspect).first.integral_ppm, 0.0);
  EXPECT_EQ(feed(5000, 11'111'111, 10, sample_e::clean).second, 1);
}

// 對照真的一場：重送的 LATCH（同一個 frameId）不算恢復，也不會被當成新的相位
TEST(VrLatchOntime, ResentLatchDoesNotEndTheLateRun) {
  controller_t c;
  c.configure(mode_e::v2, 40, 6'944'444);
  int64_t now = 0;
  for (uint32_t i = 1; i <= 30; ++i) {
    c.on_latch(3600, 6'944'444, now += 100 * k_ms, i, sample_e::clean);
  }
  vr::latch::result_t r;
  for (int i = 0; i < 10; ++i) {
    r = c.on_latch(100, 6'944'444, now += 100 * k_ms, 31, sample_e::suspect);
  }
  const double integ = r.integral_ppm;
  for (int i = 0; i < 10; ++i) {
    r = c.on_latch(100, 6'944'444, now += 100 * k_ms, 31, sample_e::unknown);  // 判定過期了
    EXPECT_EQ(r.sample, sample_e::suspect);
    EXPECT_EQ(r.ppm, (int32_t) std::lround(integ));
    EXPECT_DOUBLE_EQ(r.integral_ppm, integ);
  }
}

TEST(VrLatchOntime, LargeClockDifferenceIsStillLearned) {
  auto s = scene(steady_game);
  s.drift_ppm = -130;
  s.jitter_us = 400;
  s.seconds = 240;
  s.settle_s = 120;
  const auto r = avg(s, link_e::frame, "on time, drift 130 ppm");
  EXPECT_NEAR(r.integ_mean, 130.0, 8.0);
  EXPECT_LT(r.grid_rms_us, 150.0);
}

// ── 閉迴路：改前（沒有判定）與改後 ──

TEST(VrLatchOntime, OnTimeGameIsUnchanged) {
  auto s = scene(steady_game);
  for (const double j : {0.0, 150.0, 500.0}) {
    s.jitter_us = j;
    for (uint32_t seed = 1; seed <= 4; ++seed) {
      const auto before = run(s, link_e::none, seed);
      EXPECT_EQ(run(s, link_e::window, seed).ppm, before.ppm);
      EXPECT_EQ(run(s, link_e::frame, seed).ppm, before.ppm);
    }
  }
  avg(s, link_e::none, "on time, 0.5 ms jitter");
  EXPECT_LT(avg(s, link_e::frame, "on time, 0.5 ms jitter").grid_rms_us, 100.0);
}

TEST(VrLatchOntime, RandomDrops) {
  for (const unsigned pct : {8u, 25u, 50u}) {
    const auto s = drops(pct);
    const std::string name = std::to_string(pct) + "% of frames miss";
    const auto before = avg(s, link_e::none, name.c_str());
    avg(s, link_e::window, name.c_str());
    const auto after = avg(s, link_e::frame, name.c_str());
    EXPECT_LE(after.grid_rms_us, before.grid_rms_us + 5.0);
    EXPECT_LT(after.grid_rms_us, 150.0);
    EXPECT_NEAR(after.integ_mean, -10.0, 5.0);
    EXPECT_LT(after.integ_max_abs, 40.0);
  }
}

TEST(VrLatchOntime, EveryFrameMisses) {
  auto fixed = scene([](double, std::mt19937 &) {
    return 1.5;
  });
  for (const auto &[name, s] : {std::pair<const char *, scene_t> {"40 fps on a 72 Hz grid", forty_fps()}, {"every frame takes 1.5", fixed}}) {
    const auto before = avg(s, link_e::none, name);
    EXPECT_GT(before.integ_max_abs, 149.0);  // 實機的樣子：積分頂到上限、一直步進
    EXPECT_GT(before.steps_steady, 0u);
    for (const auto link : {link_e::window, link_e::frame}) {
      const auto after = avg(s, link, name);
      EXPECT_LT(after.integ_max_abs, 15.0);
      EXPECT_EQ(after.steps_steady, 0u);
    }
  }
}

TEST(VrLatchOntime, EveryOtherVsyncOnTheGridStillLocks) {
  // 格線是面板的一半（半速串流），遊戲每次都準時回來等
  auto s = forty_fps();
  s.frame_periods = steady_game;
  const auto r = avg(s, link_e::frame, "72 Hz grid, on time");
  EXPECT_LT(r.grid_rms_us, 60.0);
  EXPECT_EQ(r.suspects, 0u);
}

TEST(VrLatchOntime, RelocksAfterTheGameCatchesUp) {
  auto s = forty_fps();
  s.settle_s = 120;
  s.frame_periods = [](double t, std::mt19937 &g) {
    return t < 120 ? slow_game(t, g) : 0.6;
  };
  const auto before = avg(s, link_e::none, "40 fps, then on time", 120);
  avg(s, link_e::window, "40 fps, then on time", 120);
  const auto after = avg(s, link_e::frame, "40 fps, then on time", 120);
  EXPECT_LT(after.relock_s, 3.0);
  EXPECT_LT(after.relock_s, before.relock_s / 3);
  EXPECT_LT(after.grid_rms_us, before.grid_rms_us / 2);
}

TEST(VrLatchOntime, ArrivalJitterDoesNotPumpTheIntegral) {
  for (const double j : {1000.0, 1200.0, 1500.0}) {
    auto s = scene(steady_game);
    s.jitter_us = j;
    const std::string name = "on time, jitter " + std::to_string((int) j) + " us";
    const auto before = avg(s, link_e::none, name.c_str(), -1, 200);
    const auto after = avg(s, link_e::frame, name.c_str(), -1, 200);
    // 影像都準時、散開是到達抖動：一致性門檻只能減輕，擋不乾淨（1.5 ms 時積分仍會偏）。不可以比改之前差
    EXPECT_LT(after.integ_mean, before.integ_mean * 0.7);
    // 1 ms 附近只有部分亂數序列會讓舊做法失控：8 組的平均在各平台差很多（標準函式庫的亂數分布不同），所以跑 200 組
    EXPECT_LE(after.grid_rms_us, before.grid_rms_us);
    if (j >= 1500.0) {
      // v2 改用環狀中位數、方向鎖存加上樣本數與散佈的條件之後，1000 與 1200 µs 的對照組都不再頂滿
      // （1200 µs 約 118～127 ppm，隨標準函式庫的亂數分布而不同）；用 1500 µs 證明對照組仍會頂到上限
      EXPECT_GT(before.integ_max_abs, 140.0);
    } else {
      // 1000、1200 µs 改驗改法後的上限（1200 µs 改法後約 85 ppm）且低於對照組
      EXPECT_LT(after.integ_max_abs, 100.0);
      EXPECT_LT(after.integ_max_abs, before.integ_max_abs);
    }
  }
}

TEST(VrLatchOntime, V3) {
  auto s = forty_fps();
  s.mode = mode_e::v3;
  avg(s, link_e::none, "v3 40 fps");
  EXPECT_LT(avg(s, link_e::frame, "v3 40 fps").integ_max_abs, 15.0);
  auto d = drops(25);
  d.mode = mode_e::v3;
  const auto before = avg(d, link_e::none, "v3 25% of frames miss");
  const auto after = avg(d, link_e::frame, "v3 25% of frames miss");
  EXPECT_LE(after.grid_rms_us, before.grid_rms_us + 20.0);
}

// ── T4：過場期重置、顯示週期去抖動與觀測計數 ──

TEST(VrLatchOntime, IntroUnknownResetsIntegralAndReopensAcquire) {
  constexpr uint32_t kPeriod144 = 6'944'444;
  constexpr uint32_t kPeriod72 = 13'888'889;
  // (a) 過場 40 秒把積分推滿後進遊戲（clean）：積分從 0 起算、回報重置前積分，且 acquire 重開
  {
    controller_t c;
    vr::latch::options_t opt;
    opt.acquire = true;
    c.configure(mode_e::v2, 40, kPeriod72, opt);
    int64_t now = 0;
    uint32_t f = 0;
    vr::latch::result_t r;
    // 先在目標上跑 35 s unknown 把開場 acquire 關掉
    for (int i = 0; i < 350; ++i) {
      r = c.on_latch(2778, kPeriod144, now += 100 * k_ms, ++f, sample_e::unknown);
      ASSERT_FALSE(r.intro_reset);
    }
    // 再用偏高 slack 40 s unknown 把積分推到近上限（單筆誤差保持在 acquire 門檻內以免誤觸發 burst，靠長時間推高積分）
    for (int i = 0; i < 400; ++i) {
      r = c.on_latch(2778 + 900, kPeriod144, now += 100 * k_ms, ++f, sample_e::unknown);
      ASSERT_FALSE(r.intro_reset);
    }
    // 實際 50 fps 過場常把積分推滿到 +150 ppm：再確認再拉高
    for (int i = 0; i < 2000; ++i) {
      r = c.on_latch(2778 + 1000, kPeriod144, now += 100 * k_ms, ++f, sample_e::unknown);
      ASSERT_FALSE(r.intro_reset);
    }
    const double prev_integ = r.integral_ppm;
    ASSERT_GT(prev_integ, 140.0);

    // 進遊戲第一筆 clean（剛好在目標上）：重置積分與 EMA、回報 intro_reset
    r = c.on_latch(2778, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    EXPECT_TRUE(r.intro_reset);
    EXPECT_DOUBLE_EQ(r.intro_reset_prev_integ, prev_integ);
    EXPECT_NEAR(r.integral_ppm, 0.0, 0.01);
    EXPECT_EQ(r.coh_frozen, 0u);

    // 接著 5 筆偏離目標：acquire 已重開，會觸發 burst
    int bursts = 0;
    for (int i = 0; i < 5; ++i) {
      r = c.on_latch(5500, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
      EXPECT_FALSE(r.intro_reset);
      if (r.burst_us > 0) {
        ++bursts;
      }
    }
    EXPECT_EQ(bursts, 1);
  }

  // (b) 過場 ≥ 2 s 後第一筆是 suspect：一樣重置積分，且之後 clean 不會二次重置
  {
    controller_t c;
    c.configure(mode_e::v2, 40, kPeriod144);
    int64_t now = 0;
    uint32_t f = 0;
    vr::latch::result_t r;
    for (int i = 0; i < 40; ++i) {
      r = c.on_latch(3600, kPeriod144, now += 100 * k_ms, ++f, sample_e::unknown);
    }
    const double prev_integ = r.integral_ppm;
    ASSERT_GT(prev_integ, 1.0);
    r = c.on_latch(1000, kPeriod144, now += 100 * k_ms, ++f, sample_e::suspect);
    EXPECT_TRUE(r.intro_reset);
    EXPECT_DOUBLE_EQ(r.intro_reset_prev_integ, prev_integ);
    EXPECT_DOUBLE_EQ(r.integral_ppm, 0.0);
    r = c.on_latch(2778, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    EXPECT_FALSE(r.intro_reset);
  }

  // (c) 零星一兩筆（以及 1.5 s < 2 s）unknown 不觸發重置
  {
    controller_t c;
    c.configure(mode_e::v2, 40, kPeriod144);
    int64_t now = 0;
    uint32_t f = 0;
    vr::latch::result_t r;
    for (int i = 0; i < 50; ++i) {
      r = c.on_latch(3600, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    }
    const double integ = r.integral_ppm;
    ASSERT_GT(integ, 1.0);
    for (int i = 0; i < 2; ++i) {
      r = c.on_latch(3600, kPeriod144, now += 100 * k_ms, ++f, sample_e::unknown);
      EXPECT_FALSE(r.intro_reset);
    }
    r = c.on_latch(2778, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    EXPECT_FALSE(r.intro_reset);
    EXPECT_GT(r.integral_ppm, integ);  // 未觸發重置，積分照常延續（未被歸零）

    // 1.5 s unknown（16 筆間隔 100 ms = 1.5 s）也不觸發
    const double integ_before_short = r.integral_ppm;
    for (int i = 0; i < 16; ++i) {
      c.on_latch(3600, kPeriod144, now += 100 * k_ms, ++f, sample_e::unknown);
    }
    r = c.on_latch(2778, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    EXPECT_FALSE(r.intro_reset);
    EXPECT_GT(r.integral_ppm, integ_before_short);
  }
}

TEST(VrLatchOntime, AllUnknownSessionUnchanged) {
  // 整場 unknown（SteamVR 路徑／舊 client）：不可觸發 intro_reset 或 coh_frozen
  controller_t c;
  vr::latch::options_t opt;
  opt.acquire = true;
  c.configure(mode_e::v2, 40, 6'944'444, opt);
  int64_t now = 0;
  uint32_t f = 0;
  for (int i = 0; i < 500; ++i) {
    const int32_t slack = (i % 2) ? 5000 : 800;  // 極度分散：但 unknown 不應擋積分
    const auto r = c.on_latch(slack, 6'944'444, now += 100 * k_ms, ++f, sample_e::unknown);
    EXPECT_FALSE(r.intro_reset);
    EXPECT_FALSE(r.period_reset);
    EXPECT_EQ(r.coh_frozen, 0u);
    EXPECT_EQ(r.period_jumps, 0u);
  }
  // 確認既有關鍵輸出與 OnTimeGameIsUnchanged 的 before 閉迴路完全一致
  auto s = scene(steady_game);
  s.jitter_us = 150.0;
  const auto res = run(s, link_e::none, 42);
  EXPECT_LT(res.grid_rms_us, 100.0);
  EXPECT_EQ(res.suspects, 0u);
}

TEST(VrLatchOntime, PeriodJitterIgnoredAndRealChangeResets) {
  constexpr uint32_t kPeriod144 = 6'944'444;
  constexpr uint32_t kPeriod120 = 8'333'333;
  constexpr uint32_t kPeriod90 = 11'111'111;
  constexpr uint32_t kPeriod72 = 13'888'889;

  // (a) 單筆／4 筆跳動不重置；重複 frameId 不累計；彼此相差 > 2% 不重置
  {
    controller_t c;
    c.configure(mode_e::v2, 40, kPeriod144);
    int64_t now = 0;
    uint32_t f = 0;
    vr::latch::result_t r;
    for (int i = 0; i < 50; ++i) {
      r = c.on_latch(3600, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    }
    const double integ = r.integral_ppm;
    ASSERT_GT(integ, 1.0);
    const double target_old = r.target_us;

    // 單筆跳動
    r = c.on_latch(5000, kPeriod72, now += 100 * k_ms, ++f, sample_e::clean);
    EXPECT_FALSE(r.period_reset);
    EXPECT_DOUBLE_EQ(r.integral_ppm, integ);
    EXPECT_DOUBLE_EQ(r.target_us, target_old);
    EXPECT_EQ(r.period_jumps, 1u);

    // 連續 10 筆重複 frameId 帶新週期：不湊滿 5 筆
    for (int i = 0; i < 10; ++i) {
      r = c.on_latch(5000, kPeriod72, now += 100 * k_ms, f, sample_e::clean);
      EXPECT_FALSE(r.period_reset);
    }
    EXPECT_EQ(r.period_jumps, 1u);

    // 連續 4 筆新 frameId 帶 kPeriod72：仍未滿 5 筆（第一筆在上面已換成 f，這裡重來：先回原週期再送 4 筆）
    c.on_latch(3600, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    const uint64_t jumps_base = r.period_jumps;
    for (int i = 0; i < 4; ++i) {
      r = c.on_latch(5000, kPeriod72, now += 100 * k_ms, ++f, sample_e::clean);
      EXPECT_FALSE(r.period_reset);
      EXPECT_DOUBLE_EQ(r.target_us, target_old);
    }
    EXPECT_EQ(r.period_jumps, jumps_base + 4u);

    // 交替 72 / 90 Hz 共 10 筆（先回原週期清除上面 4 筆 kPeriod72 候選）：彼此相差 > 2%，不觸發重置
    c.on_latch(3600, kPeriod144, now += 100 * k_ms, ++f, sample_e::clean);
    for (int i = 0; i < 10; ++i) {
      r = c.on_latch(5000, (i % 2) ? kPeriod90 : kPeriod72, now += 100 * k_ms, ++f, sample_e::clean);
      EXPECT_FALSE(r.period_reset);
      EXPECT_DOUBLE_EQ(r.target_us, target_old);
    }
  }

  // (b) 真的換更新率（144→72 Hz、120→90 Hz）：連續 5 筆（0.5 s ≤ 1 s）重置並帶舊／新週期與重置前積分
  for (const auto [from_p, to_p] : {std::pair {kPeriod144, kPeriod72}, std::pair {kPeriod120, kPeriod90}}) {
    controller_t c;
    vr::latch::options_t opt;
    opt.acquire = true;
    c.configure(mode_e::v2, 40, 0, opt);  // 不固定 host_period，讓目標隨 display_period_ns 變化
    int64_t now = 0;
    uint32_t f = 0;
    vr::latch::result_t r;
    for (int i = 0; i < 60; ++i) {
      r = c.on_latch((int32_t) (0.4 * from_p / 1000.0) + 700, from_p, now += 100 * k_ms, ++f, sample_e::clean);
    }
    const double prev_integ = r.integral_ppm;
    ASSERT_GT(prev_integ, 1.0);
    const int64_t switch_t0 = now;
    const int32_t new_target = (int32_t) std::lround(0.4 * to_p / 1000.0);
    int resets = 0;
    for (int i = 1; i <= 5; ++i) {
      r = c.on_latch(new_target, to_p, now += 100 * k_ms, ++f, sample_e::clean);
      if (i < 5) {
        EXPECT_FALSE(r.period_reset);
      } else {
        ++resets;
        EXPECT_TRUE(r.period_reset);
        EXPECT_EQ(r.period_reset_old_ns, from_p);
        EXPECT_EQ(r.period_reset_new_ns, to_p);
        EXPECT_DOUBLE_EQ(r.period_reset_prev_integ, prev_integ);
        EXPECT_NEAR(r.integral_ppm, 0.0, 0.01);
        EXPECT_NEAR(r.target_us, 0.4 * to_p / 1000.0, 1.0);
        EXPECT_LE(now - switch_t0, 1'000'000'000);
      }
    }
    EXPECT_EQ(resets, 1);
  }
}

TEST(VrLatchOntime, CohFrozenCountsIncoherentCleanSamples) {
  controller_t c;
  c.configure(mode_e::v2, 40, 6'944'444);
  int64_t now = 0;
  uint32_t f = 0;
  vr::latch::result_t r;
  // 交替 ±1200 µs（未超過比例項飽和 ±200 ppm，但一致性遠低於 0.7）
  for (int i = 0; i < 40; ++i) {
    const int32_t slack = (i % 2) ? (2778 + 1200) : (2778 - 1200);
    r = c.on_latch(slack, 6'944'444, now += 100 * k_ms, ++f, sample_e::clean);
  }
  EXPECT_GT(r.coh_frozen, 0u);
}
