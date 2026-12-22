/**
 * @file tests/unit/test_vr_mic_level.cpp
 * @brief §VR-MIC-LEVEL：兩端時脈有差時，麥克風緩衝的水位要留在目標附近，不會一路變長、也不會見底。
 */
#include "../tests_common.h"

#include <src/vr/vr_mic_level.h>

#include <cstdint>
#include <random>

namespace {
  constexpr int kPacket = 960;  // 20 ms
  constexpr int kPull = 480;  // 10 ms

  struct result_t {
    double max_ms = 0;  ///< 第 60 秒之後的最高水位
    double end_low_ms = 0;  ///< 最後 2 秒的最低水位
    int underruns = 0;
  };

  /// ppm＞0：頭盔的錄音時脈比主機快。jitter_ms：封包到達時間的抖動。control＝false 是以前的行為
  result_t run(double ppm, double jitter_ms, bool control, int seconds = 20 * 60, double start_ms = 60) {
    vr::mic::level_control_t lc;
    std::mt19937 rng {7};
    std::uniform_real_distribution<double> jit {0.0, jitter_ms / 1000.0};
    result_t r;
    double level = start_ms * 48, pos = 0;
    double next_packet = 0;
    double low = 1e9;
    bool playing = true;
    for (std::int64_t i = 0; i < (std::int64_t) seconds * 100; ++i) {
      const double t = i * 0.01;
      while (next_packet <= t) {
        level += kPacket;
        // 抖動只會晚到，不會累積
        static thread_local double base = 0;
        if (next_packet == 0) {
          base = 0;
        }
        base += 0.02 / (1.0 + ppm * 1e-6);
        next_packet = base + jit(rng);
      }
      if (!playing) {
        if (level < 60 * 48) {
          continue;
        }
        playing = true;
        lc.reset();
      }
      pos += kPull * (control ? lc.speed() : 1.0);
      const auto take = (std::int64_t) pos;
      if (level < take + 2) {
        ++r.underruns;
        playing = false;
        pos = 0;
        continue;
      }
      pos -= (double) take;
      level -= (double) take;
      lc.on_consumed((std::size_t) level, (std::size_t) take);
      if (t > 60) {
        r.max_ms = std::max(r.max_ms, level / 48);
      }
      if (t > seconds - 2) {
        low = std::min(low, level / 48);
      }
    }
    r.end_low_ms = low;
    return r;
  }
}  // namespace

TEST(VrMicLevel, OldBehaviourGrows) {
  // 對照：實測的 2.5 ms/分（約 42 ppm），不收的話 20 分鐘多 50 ms
  EXPECT_GT(run(42, 5, false).max_ms, 100);
}

TEST(VrMicLevel, FastSourceStaysNearTarget) {
  for (double ppm : {42.0, 100.0, 300.0}) {
    const auto r = run(ppm, 5, true);
    EXPECT_LT(r.max_ms, 80) << ppm;
    EXPECT_EQ(r.underruns, 0) << ppm;
  }
}

TEST(VrMicLevel, SlowSourceDoesNotRunDry) {
  EXPECT_GT(run(-300, 5, false).underruns, 0);
  for (double ppm : {-42.0, -100.0, -300.0}) {
    EXPECT_EQ(run(ppm, 5, true).underruns, 0) << ppm;
  }
}

TEST(VrMicLevel, MatchedClocksAreLeftAlone) {
  const auto r = run(0, 5, true);
  EXPECT_LT(r.max_ms, 85);
  EXPECT_EQ(r.underruns, 0);
}

TEST(VrMicLevel, BurstIsDrainedSlowly) {
  // 網路停一下之後一次來一堆（180 ms，還不到 200 ms 的硬上限）：一分鐘內要收回來
  const auto r = run(0, 5, true, 120, 180);
  EXPECT_LT(r.max_ms, 85);
  EXPECT_EQ(r.underruns, 0);
}
