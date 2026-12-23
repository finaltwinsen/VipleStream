/**
 * @file tests/unit/test_vr_gpu_prio_auto.cpp
 * @brief §VR-GPU-PRIO-AUTO：VR 擷取期間行程的 GPU 優先權自動選等級（vr/vr_gpu_prio_auto.h）
 *
 * 資料照 2026-12-23 在雙顯卡主機（右眼 1660 Ti、144 fps）量到的分布造：REALTIME 時右眼轉色平常 0.26 ms、約 14 秒停一次
 * 5～17 ms；HIGH 時最長 2.7 ms，但有的場次編碼變雙峰（右眼 3.0 → 6.6 ms）；遊戲吃滿時 HIGH 的送出 9.5 → 16.9 ms。
 */
#include "../tests_common.h"

#include <atomic>
#include <cmath>
#include <functional>
#include <random>
#include <thread>

#include <src/vr/vr_gpu_prio_auto.h>

using namespace vr::gpu_prio;

namespace {
  constexpr int64_t ms = 1'000'000;

  struct frame_t {
    double left = 0.25;
    double right = 0.26;
    double encode = 3.0;
    double sent = 4.0;
    double game = 0.55;  ///< 佔更新週期多少
  };

  class sim_t {
  public:
    monitor_t m;
    path_e path = path_e::runtime_dual;
    int fps = 144;
    bool with_sent = true;  ///< false＝影像沒有姿態戳記
    int64_t now = 1'000 * k_ns_per_s;
    double t = 0;  ///< 這一場開始到現在（秒）
    std::vector<step_t> steps;
    std::vector<double> at;

    void session(const std::string &key = "a", const std::string &shape = "s") {
      m.start(now, path, key, shape);
      begin();
    }

    void begin() {
      t = 0;
      steps.clear();
      at.clear();
    }

    double noise(double around, double spread) {
      return around + std::uniform_real_distribution<double>(-spread, spread)(rng);
    }

    bool chance(double p) {
      return std::uniform_real_distribution<double>(0, 1)(rng) < p;
    }

    void run(double seconds, const std::function<frame_t()> &frame) {
      const int n = static_cast<int>(seconds * fps);
      for (int i = 0; i < n; ++i) {
        now += k_ns_per_s / fps;
        t += 1.0 / fps;
        const frame_t f = frame();
        m.add({lane_e::convert_left, static_cast<float>(f.left), now});
        m.add({lane_e::convert_right, static_cast<float>(f.right), now});
        m.add({lane_e::encode, static_cast<float>(f.encode), now});
        if (with_sent) {
          m.add({lane_e::sent, static_cast<float>(f.sent), now});
        }
        m.add({lane_e::game, static_cast<float>(f.game), now});
        if (i % 14 == 0) {
          if (const auto step = m.tick(now)) {
            steps.push_back(step);
            at.push_back(t);
          }
        }
      }
    }

    /// 每 every 秒停一次 5～17 ms
    bool stall_due(double every) {
      const double since = std::fmod(t, every);
      return since < 1.0 / fps;
    }

    frame_t quiet() {
      return {noise(0.25, 0.05), noise(0.26, 0.05), noise(3.0, 0.3), noise(4.0, 0.4)};
    }

    /// REALTIME：右眼那張卡偶爾停
    frame_t realtime(double every = 14) {
      frame_t f = quiet();
      if (stall_due(every)) {
        const double extra = noise(11, 6);
        f.right += extra;
        f.sent += extra;
      }
      return f;
    }

    /// HIGH：不停，偶爾到 2.7 ms
    frame_t high() {
      frame_t f = quiet();
      if (chance(0.002)) {
        f.right = noise(2.2, 0.5);
      }
      return f;
    }

    /// 照現在的等級產生
    frame_t live() {
      return m.level() == level_e::high ? high() : realtime();
    }

  private:
    std::mt19937 rng {1224};
  };
}  // namespace

TEST(VrGpuPrioAuto, RecurringStallsLowerThenConfirm) {
  sim_t s;
  s.session();
  EXPECT_EQ(s.m.level(), level_e::realtime);
  s.run(600, [&] {
    return s.live();
  });
  ASSERT_EQ(s.steps.size(), 2u);
  EXPECT_EQ(s.steps[0].why, why_e::stalls);
  EXPECT_EQ(s.steps[0].to, level_e::high);
  EXPECT_EQ(s.steps[0].lane, lane_e::convert_right);
  EXPECT_GE(s.steps[0].events, 3u);
  EXPECT_LE(s.steps[0].span_s, 60);
  EXPECT_NEAR(s.steps[0].usual, 0.26, 0.05);
  EXPECT_NEAR(s.steps[0].before.p50, 4.0, 0.3);
  EXPECT_GT(s.at[0], 40);
  EXPECT_LT(s.at[0], 90);
  EXPECT_EQ(s.steps[1].why, why_e::confirmed);
  EXPECT_LT(s.at[1] - s.at[0], 150);
  EXPECT_EQ(s.m.level(), level_e::high);
}

TEST(VrGpuPrioAuto, SlowerRefreshStillFindsIt) {
  sim_t s;
  s.fps = 72;
  s.session();
  s.run(400, [&] {
    return s.m.level() == level_e::high ? s.high() : s.realtime(39);  // 72 fps 量到約 39～42 秒一次
  });
  ASSERT_FALSE(s.steps.empty());
  EXPECT_EQ(s.steps[0].why, why_e::stalls);
}

TEST(VrGpuPrioAuto, MildEncodeBimodalStaysHigh) {
  sim_t s;
  s.session();
  s.run(600, [&] {
    frame_t f = s.live();
    if (s.m.level() == level_e::high && s.chance(0.2)) {
      f.sent += s.noise(3.0, 0.3);  // 右眼編碼 3.0 → 6.6 裡的一部分張數
    }
    return f;
  });
  ASSERT_EQ(s.steps.size(), 2u);
  EXPECT_EQ(s.steps[1].why, why_e::confirmed);
  EXPECT_EQ(s.m.level(), level_e::high);
}

TEST(VrGpuPrioAuto, HeavyEncodeBimodalGoesBackOnce) {
  sim_t s;
  s.session();
  const auto frame = [&] {
    frame_t f = s.live();
    if (s.m.level() == level_e::high && s.chance(0.7)) {
      f.sent += s.noise(3.6, 0.3);  // 大半的張數都落在慢的那一峰
    }
    return f;
  };
  s.run(600, frame);
  ASSERT_EQ(s.steps.size(), 2u);
  EXPECT_EQ(s.steps[1].why, why_e::slower);
  EXPECT_EQ(s.steps[1].to, level_e::realtime);
  EXPECT_GT(s.steps[1].now.p50, s.steps[1].before.p50 + 2);
  EXPECT_LT(s.at[1] - s.at[0], 40);
  EXPECT_EQ(s.m.level(), level_e::realtime);

  // 之後的場次整場 REALTIME，不再試
  s.session();
  EXPECT_EQ(s.m.level(), level_e::realtime);
  EXPECT_FALSE(s.m.watching());
  s.run(300, frame);
  EXPECT_TRUE(s.steps.empty());
}

TEST(VrGpuPrioAuto, HeavyLoadAfterLoweringGoesBack) {
  sim_t s;
  s.session();
  s.run(300, [&] {
    return s.live();
  });
  ASSERT_EQ(s.m.level(), level_e::high);
  EXPECT_EQ(s.m.verdict(), verdict_e::better);
  s.steps.clear();
  s.run(60, [&] {
    frame_t f = s.live();
    if (s.m.level() == level_e::high) {
      f.right = f.left = s.noise(4, 3);
      f.sent += 7.4;  // 9.5 → 16.9
    }
    return f;
  });
  ASSERT_EQ(s.steps.size(), 1u);
  EXPECT_EQ(s.steps[0].why, why_e::slower);
  EXPECT_EQ(s.m.verdict(), verdict_e::worse);
}

// REALTIME 會插隊：遊戲吃滿時轉色與送出跟輕負載一樣，第二張卡也照樣偶爾停。只有遊戲自己的 GPU 時間看得出來
TEST(VrGpuPrioAuto, BusyGameKeepsRealtime) {
  sim_t s;
  s.session();
  const auto busy = [&] {
    frame_t f = s.realtime();
    f.game = s.noise(0.87, 0.04);
    return f;
  };
  s.run(300, busy);
  EXPECT_TRUE(s.steps.empty());
  EXPECT_EQ(s.m.level(), level_e::realtime);

  // 負載下來就照常判斷
  s.run(120, [&] {
    return s.live();
  });
  ASSERT_EQ(s.steps.size(), 1u);
  EXPECT_EQ(s.steps[0].why, why_e::stalls);
  EXPECT_NEAR(s.steps[0].game, 0.55, 0.01);
}

TEST(VrGpuPrioAuto, GoingBackForABusyGameIsNotAVerdict) {
  sim_t s;
  s.session();
  s.run(300, [&] {
    return s.live();
  });
  ASSERT_EQ(s.m.verdict(), verdict_e::better);
  s.steps.clear();
  s.run(60, [&] {
    frame_t f = s.live();
    f.game = 0.95;
    if (s.m.level() == level_e::high) {
      f.sent += 7.4;
    }
    return f;
  });
  ASSERT_EQ(s.steps.size(), 1u);
  EXPECT_EQ(s.steps[0].why, why_e::slower);
  EXPECT_NEAR(s.steps[0].game, 0.95, 0.01);
  EXPECT_FALSE(s.m.watching());  // 這一場不再換

  s.session();
  EXPECT_EQ(s.m.level(), level_e::realtime);
  EXPECT_TRUE(s.m.watching());
}

TEST(VrGpuPrioAuto, LeavesHighWhenSendTimesStopComing) {
  sim_t s;
  s.session();
  s.run(300, [&] {
    return s.live();
  });
  ASSERT_EQ(s.m.level(), level_e::high);
  s.session();
  ASSERT_EQ(s.m.level(), level_e::high);
  s.with_sent = false;
  s.run(60, [&] {
    return s.live();
  });
  ASSERT_EQ(s.steps.size(), 1u);
  EXPECT_EQ(s.steps[0].to, level_e::realtime);
}

TEST(VrGpuPrioAuto, OverallSlowIsNotAStall) {
  sim_t s;
  s.session();
  s.run(600, [&] {
    frame_t f = s.quiet();
    f.right = s.noise(4, 3.5);  // 遊戲吃滿：轉色時快時慢，很多張超過 4 ms
    f.left = s.noise(3, 2.5);
    f.sent = s.noise(12, 4);
    return f;
  });
  EXPECT_TRUE(s.steps.empty());

  // 中位數還很短，但超過 4 ms 的張數太多（載入場景）
  s.session();
  s.run(600, [&] {
    frame_t f = s.quiet();
    if (s.chance(0.03)) {
      f.right = 8;
    }
    return f;
  });
  EXPECT_TRUE(s.steps.empty());
}

TEST(VrGpuPrioAuto, OpeningAndSingleStallsAreIgnored) {
  sim_t s;
  s.session();
  s.run(300, [&] {
    frame_t f = s.quiet();
    if (s.t < 19 && s.stall_due(1)) {
      f.right = 12;
    }
    return f;
  });
  EXPECT_TRUE(s.steps.empty());

  s.session();
  s.run(300, [&] {
    frame_t f = s.quiet();
    if (s.t > 100 && s.t < 100 + 1.0 / s.fps) {
      f.right = 15;
    }
    return f;
  });
  EXPECT_TRUE(s.steps.empty());

  // 幾秒之內連著停好幾次，之後就沒了：是載入，不是一再發生
  s.session();
  s.run(300, [&] {
    frame_t f = s.quiet();
    if (s.t > 101 && s.t < 105 && s.stall_due(1)) {
      f.right = 9;
    }
    return f;
  });
  EXPECT_TRUE(s.steps.empty());
}

TEST(VrGpuPrioAuto, WholeMachineHitchIsNotThisProblem) {
  sim_t s;
  s.session();
  s.run(600, [&] {
    frame_t f = s.quiet();
    if (s.stall_due(14)) {
      f.right = f.left = 79;
    }
    return f;
  });
  EXPECT_TRUE(s.steps.empty());
}

TEST(VrGpuPrioAuto, RestartsTheOpeningAfterAPause) {
  sim_t s;
  s.session();
  s.run(40, [&] {
    return s.quiet();
  });
  s.now += 30 * k_ns_per_s;  // 遊戲重開、等待畫面
  s.t = 0;
  s.run(120, [&] {
    frame_t f = s.quiet();
    if (s.t < 19 && s.stall_due(2)) {
      f.right = 12;
    }
    return f;
  });
  EXPECT_TRUE(s.steps.empty());
}

TEST(VrGpuPrioAuto, NoGainGoesBack) {
  sim_t s;
  s.session();
  s.run(600, [&] {
    return s.realtime();  // 降了照樣停：不是這個原因
  });
  ASSERT_EQ(s.steps.size(), 2u);
  EXPECT_EQ(s.steps[1].why, why_e::no_gain);
  EXPECT_EQ(s.m.level(), level_e::realtime);
  EXPECT_EQ(s.m.verdict(), verdict_e::worse);
}

TEST(VrGpuPrioAuto, NextSessionStartsHighUntilTheCardsChange) {
  sim_t s;
  s.session("two cards", "big");
  s.run(300, [&] {
    return s.live();
  });
  ASSERT_EQ(s.m.verdict(), verdict_e::better);

  s.session("two cards", "big");
  EXPECT_EQ(s.m.level(), level_e::high);
  s.run(300, [&] {
    return s.live();
  });
  EXPECT_TRUE(s.steps.empty());

  // 影像大小不同：編碼本來就久，沒有 REALTIME 的數字可比，要重新觀察。直接從 HIGH 開始的話，
  // 一開場就慢的這一場會拿慢的數字當基準，永遠不換回來
  s.session("two cards", "bigger");
  EXPECT_EQ(s.m.level(), level_e::realtime);
  EXPECT_TRUE(s.m.watching());
  s.run(300, [&] {
    frame_t f = s.live();
    f.sent += s.m.level() == level_e::high ? 10.4 : 3;
    return f;
  });
  ASSERT_EQ(s.steps.size(), 2u);
  EXPECT_EQ(s.steps[0].why, why_e::stalls);
  EXPECT_NEAR(s.steps[0].before.p50, 7.0, 0.3);
  EXPECT_EQ(s.steps[1].why, why_e::slower);
  EXPECT_LT(s.at[1] - s.at[0], 40);

  s.session("other cards", "big");
  EXPECT_EQ(s.m.level(), level_e::realtime);
  EXPECT_TRUE(s.m.watching());
  EXPECT_EQ(s.m.verdict(), verdict_e::unknown);
}

TEST(VrGpuPrioAuto, SteamVrPathReadsTheEncodeCall) {
  sim_t s;
  s.path = path_e::steamvr;
  s.session();
  s.run(300, [&] {
    frame_t f = s.quiet();
    f.right = 20;  // 這條路徑不看轉色那兩條
    if (s.m.level() == level_e::realtime && s.stall_due(14)) {
      f.encode += 9;
    }
    return f;
  });
  ASSERT_EQ(s.steps.size(), 2u);
  EXPECT_EQ(s.steps[0].why, why_e::stalls);
  EXPECT_EQ(s.steps[0].lane, lane_e::encode);
  EXPECT_EQ(s.steps[1].why, why_e::confirmed);

  // 平常就慢而且忽快忽慢：不是偶發
  sim_t busy;
  busy.path = path_e::steamvr;
  busy.session();
  busy.run(300, [&] {
    frame_t f = busy.quiet();
    f.encode = busy.noise(6, 4);
    if (busy.stall_due(14)) {
      f.encode = 14;
    }
    return f;
  });
  EXPECT_TRUE(busy.steps.empty());
}

TEST(VrGpuPrioAuto, SingleEncoderIgnoresTheRightLane) {
  sim_t s;
  s.path = path_e::runtime_single;
  s.session();
  s.run(300, [&] {
    return s.realtime();  // 只有右眼那條在停
  });
  EXPECT_TRUE(s.steps.empty());
}

TEST(VrGpuPrioAuto, ReenteringTheSameSessionKeepsTheDecision) {
  sim_t s;
  s.session();
  s.run(120, [&] {
    return s.live();
  });
  ASSERT_EQ(s.steps.size(), 1u);
  s.m.resume(s.now);
  EXPECT_EQ(s.m.level(), level_e::high);
  s.run(40, [&] {
    frame_t f = s.live();
    f.sent = 30;  // 重新進來的頭 20 秒不算；之後兩個視窗才判
    return f;
  });
  EXPECT_EQ(s.steps.size(), 1u);
  s.run(30, [&] {
    frame_t f = s.live();
    f.sent = 30;
    return f;
  });
  ASSERT_EQ(s.steps.size(), 2u);
  EXPECT_EQ(s.steps[1].why, why_e::slower);
  s.m.resume(s.now);
  s.run(300, [&] {
    return s.live();
  });
  EXPECT_EQ(s.steps.size(), 2u);  // 一場最多換兩次
}

TEST(VrGpuPrioAuto, NoVerdictWhenTheLevelCannotBeSet) {
  sim_t s;
  s.session();
  s.run(120, [&] {
    return s.live();
  });
  ASSERT_EQ(s.steps.size(), 1u);
  s.m.give_up(level_e::realtime);
  EXPECT_FALSE(s.m.watching());
  EXPECT_EQ(s.m.level(), level_e::realtime);
  EXPECT_EQ(s.m.verdict(), verdict_e::unknown);
}

TEST(VrGpuPrioInbox, CollectsFromSeveralThreadsOnlyWhileOn) {
  inbox_t box;
  std::vector<sample_t> out;
  box.note(lane_e::sent, 1);
  box.drain(out);
  EXPECT_TRUE(out.empty());

  box.enable(true);
  std::size_t got = 0;
  std::atomic<int> left {3};
  std::vector<std::thread> threads;
  for (int i = 0; i < 3; ++i) {
    threads.emplace_back([&, i] {
      for (int n = 0; n < 200; ++n) {
        box.note(static_cast<lane_e>(i), n);
      }
      --left;
    });
  }
  while (left > 0) {
    box.drain(out);
    got += out.size();
  }
  for (auto &t : threads) {
    t.join();
  }
  box.drain(out);
  got += out.size();
  EXPECT_EQ(got, 600u);

  for (std::size_t i = 0; i < inbox_t::k_cap + 50; ++i) {
    box.note(lane_e::sent, 1);
  }
  box.drain(out);
  EXPECT_EQ(out.size(), inbox_t::k_cap);

  box.note(lane_e::sent, 1);
  box.enable(false);
  box.drain(out);
  EXPECT_TRUE(out.empty());
}
