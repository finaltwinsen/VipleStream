/**
 * @file tests/unit/test_vr_runtime_health.cpp
 * @brief §VR-RUNTIME-HEALTH：runtime 路徑（一卡一眼、單一編碼器）的擷取健康判定（vr/vr_runtime_health.h）
 */
#include "../tests_common.h"

#include <functional>

#include <src/vr/vr_runtime_health.h>

using namespace vr::runtime_health;
using vr::capture::overload_mode_e;

namespace {
  constexpr int64_t ms = 1'000'000;
  constexpr int64_t t0 = 1'000'000 * ms;
  constexpr int k_fps = 120;

  struct sim_t {
    monitor_t m;
    int64_t now = t0;
    uint64_t tick = 0;
    vr::capture::snapshot_t published;  ///< stream.cpp 讀到的

    explicit sim_t(bool on = true, overload_mode_e mode = overload_mode_e::late) {
      m.configure(on, k_fps, mode, now);
    }

    void take(const monitor_t::step_t &s) {
      if (s.action.publish) {
        published = s.snap;
      }
    }

    /// 跑 seconds 秒；wait(i) 回左右眼的等待毫秒，回負的左眼＝這一張等不到伴。回傳旗標設著的張數
    int run(double seconds, const std::function<std::pair<double, double>(int)> &wait) {
      int held = 0;
      const int n = static_cast<int>(seconds * k_fps);
      for (int i = 0; i < n; ++i) {
        now += 1'000'000'000LL / k_fps;
        ++tick;
        const auto [l, r] = wait(i);
        if (l < 0) {
          take(m.on_lost(1, tick, now));
        } else {
          take(m.on_image(static_cast<int64_t>(l * ms), r < 0 ? -1 : static_cast<int64_t>(r * ms), tick, now));
        }
        take(m.on_idle(now));
        held += published.predict_hold ? 1 : 0;
      }
      return held;
    }
  };
}  // namespace

TEST(VrRuntimeHealth, FirstWaitMatchesSteamVrPath) {
  EXPECT_EQ(first_wait_ns(0), 2 * ms);
  EXPECT_EQ(first_wait_ns(72), 6 * ms);
  EXPECT_EQ(first_wait_ns(90), 6 * ms);
  EXPECT_EQ(first_wait_ns(120), 5 * ms);
  EXPECT_EQ(first_wait_ns(144), 4 * ms);
  EXPECT_EQ(first_wait_ns(1000), 2 * ms);
}

TEST(VrRuntimeHealth, EyeWaitRejectsMissingTimes) {
  EXPECT_EQ(eye_wait_ns(t0, t0 + 3 * ms), 3 * ms);
  EXPECT_EQ(eye_wait_ns(0, t0), -1);
  EXPECT_EQ(eye_wait_ns(-5, t0), -1);
  EXPECT_EQ(eye_wait_ns(t0, t0), -1);  // layer 沒記送出時刻：兩個欄位相同
  EXPECT_EQ(eye_wait_ns(t0, t0 - 1), -1);
  EXPECT_EQ(eye_wait_ns(1, INT64_MAX), k_wait_max_ns);
}

TEST(VrRuntimeHealth, WorstEye) {
  EXPECT_EQ(worst_eye(3, 7).eye, 1);
  EXPECT_EQ(worst_eye(3, 7).wait_ns, 7);
  EXPECT_EQ(worst_eye(9, 7).eye, 0);
  EXPECT_EQ(worst_eye(9, 7).wait_ns, 9);
  EXPECT_EQ(worst_eye(5, 5).eye, 0);
  EXPECT_EQ(worst_eye(-1, 4).eye, 1);
  EXPECT_EQ(worst_eye(4, -1).eye, 0);
  EXPECT_EQ(worst_eye(-1, -1).eye, -1);
}

// 穩定但每一張都超過固定的第一段等待（實際場次的常態）：不可以設旗標，不然提前量整場學不到
TEST(VrRuntimeHealth, SteadyQueueIsNotOverload) {
  for (const double base : {1.0, 5.6, 12.0, 21.0}) {
    sim_t s;
    EXPECT_EQ(s.run(30, [&](int i) { return std::pair {base + (i % 5) * 0.4, base * 0.8}; }), 0) << base;
    EXPECT_GT(s.published.pushed_fps, 100);
    EXPECT_EQ(s.published.late_permille, 0);
  }
}

// 任一眼卡頓都要設；恢復後幾秒內清掉
TEST(VrRuntimeHealth, StutterOnEitherEyeHoldsThenClears) {
  for (const int eye : {0, 1}) {
    sim_t s;
    s.run(10, [](int) { return std::pair {5.0, 5.0}; });
    const int held = s.run(4, [&](int i) {
      const double w = i % 2 ? 25.0 : 5.0;
      return eye == 0 ? std::pair {w, 5.0} : std::pair {5.0, w};
    });
    EXPECT_GT(held, 3 * k_fps) << eye;
    EXPECT_TRUE(s.published.latch_hold && s.published.predict_hold && s.published.overload);
    s.run(4, [](int) { return std::pair {5.0, 5.0}; });
    EXPECT_FALSE(s.published.predict_hold) << eye;
  }
}

// 快的那張卡自己抖、但都比慢的那張早：一對影像的時間沒變，不算
TEST(VrRuntimeHealth, JitterHiddenBehindSlowerEye) {
  sim_t s;
  EXPECT_EQ(s.run(20, [](int i) { return std::pair {i % 2 ? 2.0 : 18.0, 20.0}; }), 0);
}

// 換到新的穩定水準：常態跟上之後要自己放開，不會整場設著
TEST(VrRuntimeHealth, NewSteadyLevelReleases) {
  for (const double level : {15.0, 25.0, 80.0}) {
    sim_t s;
    s.run(10, [](int) { return std::pair {3.0, 3.0}; });
    EXPECT_GT(s.run(15, [&](int) { return std::pair {level, 3.0}; }), 0);
    EXPECT_FALSE(s.published.predict_hold) << level;
    EXPECT_EQ(s.run(20, [&](int) { return std::pair {level, 3.0}; }), 0) << level;
  }
}

// 等不到另一隻眼：比晚到更差，同時設 abandon_overload
TEST(VrRuntimeHealth, LostPartnerIsAbandoned) {
  sim_t s;
  s.run(5, [](int) { return std::pair {5.0, 5.0}; });
  s.run(3, [](int i) { return std::pair {i % 2 ? -1.0 : 5.0, 5.0}; });
  EXPECT_TRUE(s.published.abandon_overload);
  EXPECT_TRUE(s.published.predict_hold);
  const auto sum = s.m.take_summary();
  EXPECT_EQ(sum.lost, 180u);
  EXPECT_EQ(sum.images, 5u * 120 + 180);
  EXPECT_EQ(s.m.take_summary().images, 0u);
}

// 沒有時間可量的影像當成準時（分母要有它們，不然只剩退回的那幾張就一定過門檻）
TEST(VrRuntimeHealth, ImagesWithoutTimesCountAsOnTime) {
  sim_t s;
  for (int i = 0; i < 10 * k_fps; ++i) {
    s.now += 1'000'000'000LL / k_fps;
    ++s.tick;
    s.take(i % 20 == 0 ? s.m.on_lost(1, s.tick, s.now) : s.m.on_image(-1, -1, s.tick, s.now));
    EXPECT_FALSE(s.published.predict_hold);
  }
  EXPECT_EQ(s.m.take_summary().no_time, 10u * k_fps * 19 / 20);
}

// 影像停了：視窗走空，2 秒後清掉
TEST(VrRuntimeHealth, IdleClears) {
  sim_t s;
  s.run(5, [](int) { return std::pair {5.0, 5.0}; });
  s.run(3, [](int i) { return std::pair {i % 2 ? 40.0 : 5.0, 5.0}; });
  ASSERT_TRUE(s.published.predict_hold);
  for (int i = 0; i < 200; ++i) {
    s.now += 20 * ms;
    s.take(s.m.on_idle(s.now));
  }
  EXPECT_FALSE(s.published.predict_hold);
  EXPECT_EQ(s.published.pushed_fps, 0);
}

// 換來源、離開：回到預設快照，印一次 off；沒發布過就什麼都不做
TEST(VrRuntimeHealth, ResetPublishesDefault) {
  sim_t s;
  EXPECT_FALSE(s.m.reset(s.now).action.publish);
  EXPECT_FALSE(s.m.on_idle(s.now + 500 * ms).action.publish);
  s.run(5, [](int) { return std::pair {5.0, 5.0}; });
  s.run(3, [](int i) { return std::pair {i % 2 ? 40.0 : 5.0, 5.0}; });
  ASSERT_TRUE(s.published.predict_hold);
  const auto r = s.m.reset(s.now);
  EXPECT_TRUE(r.action.publish);
  EXPECT_TRUE(r.action.log_overload);
  EXPECT_EQ(r.snap, vr::capture::snapshot_t {});
  EXPECT_FALSE(s.m.reset(s.now).action.publish);
  EXPECT_EQ(s.m.base_ns(), 0);
}

// vr_capture_late = disabled：三個旗標恆為 false
TEST(VrRuntimeHealth, DisabledNeverHolds) {
  sim_t s(false);
  EXPECT_EQ(s.run(10, [](int i) { return std::pair {i % 2 ? 40.0 : 5.0, 5.0}; }), 0);
  EXPECT_FALSE(s.published.overload);
}

// cadence 模式沒有節拍報告：兩個決定都照晚到的旗標
TEST(VrRuntimeHealth, CadenceModeFallsBackToOverload) {
  sim_t s(true, overload_mode_e::cadence);
  s.run(5, [](int) { return std::pair {5.0, 5.0}; });
  s.run(3, [](int i) { return std::pair {i % 2 ? 40.0 : 5.0, 5.0}; });
  EXPECT_TRUE(s.published.latch_hold);
  EXPECT_TRUE(s.published.predict_hold);
}

// 開頭一張好幾秒（讀取畫面）不會把常態拉壞到之後的判定失效太久，也不會誤設
TEST(VrRuntimeHealth, HugeFirstSample) {
  sim_t s;
  s.take(s.m.on_image(eye_wait_ns(t0, t0 + 3500 * ms), -1, ++s.tick, s.now));
  EXPECT_EQ(s.run(15, [](int) { return std::pair {5.0, 5.0}; }), 0);
  EXPECT_LT(s.m.base_ns(), 6 * ms);
}

// 停了好幾秒之後的第一張特別久：最多只代表 100 ms，不可以直接變成新的常態（不然之後的晚到都判不出來）
TEST(VrRuntimeHealth, SlowImageAfterGapDoesNotBecomeBaseline) {
  sim_t s;
  s.run(5, [](int) { return std::pair {5.0, 5.0}; });
  s.now += 10'000 * ms;
  s.take(s.m.on_image(200 * ms, -1, ++s.tick, s.now));
  EXPECT_GT(s.m.base_ns(), 5 * ms);
  EXPECT_LT(s.m.base_ns(), 16 * ms);
}
