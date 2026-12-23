/**
 * @file tests/unit/test_portal_pace.cpp
 * @brief §PORTAL-PACE：PipeWire 擷取的取張節拍。
 *
 * 照擷取迴圈的順序逐張模擬：合成器在更新格線上送畫面（帶抖動、偶爾缺張、偶爾遲到），取張端用真正的 pacer_t／arrivals_t。
 * 第一組確認「照計時器」跑出來就是改之前的多等時間（模擬本身可信），第二組確認對齊之後的上限與幀率。
 */
#include "../tests_common.h"

#include <src/platform/linux/portal_pace.h>

#include <random>
#include <vector>

using namespace portal_pace;
using namespace std::chrono_literals;

namespace {
  struct scene_t {
    double fps;  ///< 串流幀率
    double hz;  ///< 虛擬螢幕更新率
    double content = 0.0;  ///< 內容幀率；0＝每個更新週期都有新畫面
    double missing = 1.0 / 600;  ///< 合成器缺張
    double tail = 0.002;  ///< 遲到 1～8 ms 的比例
  };

  enum class mode_e {
    timer,  ///< 改之前：照計時器
    known_hz,  ///< KWin 虛擬螢幕：更新率已知
    unknown_hz,  ///< portal：從到達間隔估
  };

  struct result_t {
    double mean = 0.0;
    double p95 = 0.0;
    double fps = 0.0;
  };

  constexpr double k_seconds = 60.0;
  constexpr int k_phases = 10;

  nanoseconds from_ms(double ms) {
    return nanoseconds {std::llround(ms * 1e6)};
  }

  double to_ms(nanoseconds d) {
    return static_cast<double>(d.count()) / 1e6;
  }

  /// 合成器送畫面的時刻（ms）。內容比螢幕慢時，只有這一格之前有新內容才送。
  std::vector<double> make_arrivals(const scene_t &s, double phase, std::mt19937 &rng) {
    std::normal_distribution<double> jitter(0.0, 0.25);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    const double r = 1000.0 / s.hz;
    std::vector<double> out;
    double prev = -1.0;
    long shown = -1;
    for (long k = 0; k * r < k_seconds * 1000.0; ++k) {
      if (s.content > 0.0) {
        const long c = static_cast<long>(std::floor(k * r * s.content / 1000.0));
        if (c == shown) {
          continue;
        }
        shown = c;
      }
      if (uni(rng) < s.missing) {
        continue;
      }
      double t = phase * r + k * r + std::abs(jitter(rng));
      if (uni(rng) < s.tail) {
        t += 1.0 + 7.0 * uni(rng);
      }
      t = std::max(t, prev + 0.01);
      prev = t;
      out.push_back(t);
    }
    return out;
  }

  /// 跟 portal_t::capture() 同樣的順序：算下一次→睡到點→有新畫面就拿最新的、沒有就等到它來
  void run_one(const std::vector<double> &arrivals, double fps, double hint_hz, bool timer, std::vector<double> &ages, std::size_t &frames, double &span_ms) {
    const clock::time_point t0 = clock::time_point {} + 1h;
    const auto interval = from_ms(1000.0 / fps);
    arrivals_t seen;
    seen.reset(hint_hz);
    pacer_t pacer;
    auto now = t0;
    pacer.reset(now);
    std::size_t next_arrival = 0;  // 還沒記進 seen 的第一張
    std::size_t taken = 0;  // 已經拿過的張數（下一張至少是這個編號）
    const auto at = [&](std::size_t i) {
      return t0 + from_ms(arrivals[i]);
    };
    clock::time_point first {};
    while (true) {
      now = std::max(now, pacer.next(now, interval, timer ? nanoseconds {0} : seen.period()));
      while (next_arrival < arrivals.size() && at(next_arrival) <= now) {
        seen.note(at(next_arrival++));
      }
      if (next_arrival <= taken) {
        if (next_arrival >= arrivals.size()) {
          break;
        }
        now = at(next_arrival);
        seen.note(at(next_arrival++));
      }
      taken = next_arrival;
      const auto arrival = at(taken - 1);
      pacer.taken(arrival, now);
      ages.push_back(to_ms(now - arrival));
      if (frames++ == 0) {
        first = now;
      }
      span_ms = to_ms(now - first);
    }
  }

  result_t run(const scene_t &s, mode_e mode) {
    std::mt19937 rng(20261223);
    std::vector<double> ages;
    double fps = 0.0;
    for (int i = 0; i < k_phases; ++i) {
      const auto arrivals = make_arrivals(s, (i + 0.5) / k_phases, rng);
      std::size_t frames = 0;
      double span = 0.0;
      run_one(arrivals, s.fps, mode == mode_e::unknown_hz ? 0.0 : s.hz, mode == mode_e::timer, ages, frames, span);
      fps += static_cast<double>(frames - 1) / (span / 1000.0) / k_phases;
    }
    result_t r;
    for (const double a : ages) {
      r.mean += a / static_cast<double>(ages.size());
    }
    std::sort(ages.begin(), ages.end());
    r.p95 = ages[ages.size() * 95 / 100];
    r.fps = fps;
    return r;
  }

  struct row_t {
    scene_t scene;
    double timer_mean;  ///< 改之前（照計時器）
    double limit_mean;  ///< 對齊後不可超過
    double limit_p95;
  };

  // 後三列的內容比螢幕慢。用「上次取張＋n 格−1 ms」累加的寫法在這裡幾乎沒有好處（平均 3.92／7.54／9.80），
  // 因為每張會慢慢漂開；對準到達的格線才有下面的數字。
  const row_t k_rows[] {
    {{30, 89.807}, 5.60, 1.17, 1.60},
    {{40, 119.88}, 4.19, 1.12, 1.60},
    {{60, 179.8}, 2.80, 1.10, 1.60},
    {{40, 119.88, 110}, 4.89, 2.00, 9.72},
    {{40, 119.88, 70}, 7.65, 4.80, 10.5},
    {{30, 89.807, 55}, 9.93, 5.70, 13.0},
  };
}  // namespace

// 照計時器跑：重現改之前每張多等多久（跟另外兩份獨立寫的模擬對得起來，誤差 5%）
TEST(PortalPace, TimerPacingReproducesTheOldWait) {
  for (const auto &row : k_rows) {
    const auto r = run(row.scene, mode_e::timer);
    SCOPED_TRACE(testing::Message() << row.scene.fps << " fps on " << row.scene.hz << " Hz, content " << row.scene.content << ": mean " << r.mean << " p95 " << r.p95 << " fps " << r.fps);
    EXPECT_NEAR(r.mean, row.timer_mean, row.timer_mean * 0.05);
  }
}

// 對齊之後：多等的時間降下來，而且不比要求的幀率快
TEST(PortalPace, AlignedPacingCutsTheWaitWithoutGoingFaster) {
  for (const auto &row : k_rows) {
    for (const auto mode : {mode_e::known_hz, mode_e::unknown_hz}) {
      const auto r = run(row.scene, mode);
      SCOPED_TRACE(testing::Message() << row.scene.fps << " fps on " << row.scene.hz << " Hz, content " << row.scene.content << (mode == mode_e::known_hz ? " known" : " unknown") << ": mean " << r.mean << " p95 " << r.p95 << " fps " << r.fps);
      EXPECT_LE(r.mean, row.limit_mean);
      EXPECT_LE(r.p95, row.limit_p95);
      EXPECT_LE(r.fps, row.scene.fps * 1.0006);
      EXPECT_GE(r.fps, row.scene.fps * 0.99);
    }
  }
}

// 合成器缺張、遲到都多十倍：仍然比照計時器好一倍以上
TEST(PortalPace, SurvivesABusyCompositor) {
  const struct {
    double fps, hz, mean;
  } rows[] {{40, 119.88, 1.75}, {30, 89.807, 2.19}, {60, 179.8, 1.44}};
  for (const auto &row : rows) {
    const auto r = run({row.fps, row.hz, 0.0, 1.0 / 60, 0.02}, mode_e::known_hz);
    SCOPED_TRACE(testing::Message() << row.fps << " fps: mean " << r.mean << " fps " << r.fps);
    EXPECT_LE(r.mean, row.mean);
    EXPECT_LE(r.fps, row.fps * 1.0006);
  }
}

// 螢幕比串流快一點點（60.5 對 60）：跟著螢幕取就會比要求的快，所以維持計時器
TEST(PortalPace, NeverFollowsAFasterDisplay) {
  const auto r = run({60, 60.5}, mode_e::known_hz);
  EXPECT_NEAR(r.fps, 60.0, 0.05);
  EXPECT_EQ(plan(from_ms(1000.0 / 60), from_ms(1000.0 / 60.5)).n, 0);
  // 相等、或螢幕慢一點點：每一張到了就拿
  EXPECT_LE(run({60, 60.0}, mode_e::known_hz).mean, 0.05);
  EXPECT_LE(run({120, 119.88}, mode_e::known_hz).mean, 0.05);
  EXPECT_LE(run({60, 60.0}, mode_e::unknown_hz).mean, 0.10);
}

// 更新週期估錯（說是 60 Hz，其實每 8.3 ms 就有一張）：長期上限仍然擋住
TEST(PortalPace, LongTermCapHoldsWhenThePeriodIsWrong) {
  const auto interval = from_ms(1000.0 / 60);
  const auto wrong = from_ms(1000.0 / 60);
  const clock::time_point t0 = clock::time_point {} + 1h;
  pacer_t pacer;
  pacer.reset(t0);
  auto now = t0;
  int frames = 0;
  while (now < t0 + 60s) {
    now = std::max(now, pacer.next(now, interval, wrong));
    const auto cells = (now - t0) / from_ms(1000.0 / 120);  // 最近一張在 120 Hz 的格線上
    pacer.taken(t0 + cells * from_ms(1000.0 / 120), now);
    ++frames;
  }
  EXPECT_LE(frames, 60 * 60 * 1.0006 + 2);
}

// 內容鎖在串流幀率（遊戲鎖 30／40／60 fps）：每 n 格才到一張，不可以停在晚一兩格的位置
TEST(PortalPace, ContentLockedToTheStreamRate) {
  const scene_t scenes[] {{40, 119.88, 119.88 / 3}, {40, 119.88, 40.0}, {30, 89.807, 30.0}, {30, 89.807, 29.97}, {60, 179.8, 60.0}, {60, 179.8, 59.94}};
  for (const auto &scene : scenes) {
    const auto before = run(scene, mode_e::timer);
    const auto after = run(scene, mode_e::known_hz);
    EXPECT_LE(after.mean, std::max(before.mean, 1.5)) << scene.fps << " fps, content " << scene.content;
  }
}

// 幀率中途改變：n 跟著重算，不停在開場的值
TEST(PortalPace, RecomputesWhenTheFrameRateChanges) {
  const auto period = from_ms(1000.0 / 119.88);
  const clock::time_point t0 = clock::time_point {} + 1h;
  pacer_t pacer;
  pacer.reset(t0);
  auto now = t0;
  const auto run_for = [&](double fps, std::chrono::seconds length) {
    int frames = 0;
    for (const auto end = now + length; now < end; ++frames) {
      now = std::max(now, pacer.next(now, from_ms(1000.0 / fps), period));
      const auto cells = (now - t0) / period;
      pacer.taken(t0 + cells * period, now);
    }
    return static_cast<double>(frames) / static_cast<double>(length.count());
  };
  EXPECT_NEAR(run_for(40, 20s), 40.0, 0.3);
  EXPECT_EQ(pacer.aligned_n(), 3);
  EXPECT_NEAR(run_for(60, 20s), 60.0, 0.3);
  EXPECT_EQ(pacer.aligned_n(), 2);
  EXPECT_NEAR(run_for(50, 20s), 50.0, 0.3);
  EXPECT_EQ(pacer.aligned_n(), 0);
  EXPECT_NEAR(run_for(40, 20s), 40.0, 0.3);
  EXPECT_EQ(pacer.aligned_n(), 3);
}

TEST(PortalPace, PlanRejectsWhatDoesNotFit) {
  EXPECT_EQ(plan(from_ms(1000.0 / 40), from_ms(1000.0 / 119.88)).n, 3);
  EXPECT_EQ(plan(from_ms(1000.0 / 60), from_ms(1000.0 / 59.951)).n, 1);
  EXPECT_EQ(plan(from_ms(1000.0 / 60), from_ms(1000.0 / 143.86)).n, 0);  // 不是整數倍
  EXPECT_EQ(plan(from_ms(1000.0 / 240), from_ms(1000.0 / 60)).n, 0);  // 串流比螢幕快很多
  EXPECT_EQ(plan(0ns, from_ms(8.3)).n, 0);
  EXPECT_EQ(plan(from_ms(16.7), 0ns).n, 0);
  EXPECT_EQ(plan(from_ms(1000.0 / 120), from_ms(1000.0 / 480)).n, 4);
}

// 可變更新率：到達時刻不在任何格線上，照計時器
TEST(PortalPace, IrregularArrivalsKeepTheTimer) {
  std::mt19937 rng(7);
  std::uniform_real_distribution<double> gap(5.0, 21.0);
  arrivals_t known;
  arrivals_t unknown;
  known.reset(119.88);
  unknown.reset(0.0);
  EXPECT_GT(known.period().count(), 0);  // 開場先相信已知的更新率
  EXPECT_EQ(unknown.period().count(), 0);
  auto t = clock::time_point {} + 1h;
  for (int i = 0; i < 512; ++i) {
    t += from_ms(gap(rng));
    known.note(t);
    unknown.note(t);
  }
  EXPECT_EQ(known.period().count(), 0);
  EXPECT_EQ(unknown.period().count(), 0);
}
