/**
 * @file tests/unit/test_capture_phase.cpp
 * @brief §REVIEW-1224 P6-1：節拍貼著螢幕時，長期平均仍要是 client 要的幀率。
 */
#include "../tests_common.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <src/platform/windows/capture_phase.h>

using namespace std::literals;

namespace {
  struct result_t {
    double fps = 0;  ///< 長期平均每秒幾張
    double age_ms = 0;  ///< 擷取當下畫面已經出現多久（平均）
  };

  // 照 display_base_t::capture() 的節拍走一遍：每 32 張看一次最小年齡，超過 1.5 ms 拉回 1 ms；畫面還沒來就等到它來並重新定錨
  result_t run(double display_hz, std::uint32_t num, std::uint32_t den, bool lock, double seconds) {
    const double vsync_ns = 1e9 / display_hz;
    const double interval_ns = 1e9 * den / num;
    capture_phase::debt_t debt;
    double start = 0;
    long long frames = 1;
    long long last_seen = 0;
    int samples = 0;
    double min_age = 1e18;
    double age_sum = 0;
    long long count = 0;
    const double end_ns = seconds * 1e9;
    double now = 0;
    while (now < end_ns) {
      now = std::max(now, start + frames * interval_ns);
      const auto seen = static_cast<long long>(std::floor(now / vsync_ns));
      if (seen <= last_seen) {
        last_seen += 1;
        now = last_seen * vsync_ns;
        start = now;
        frames = 1;
        samples = 0;
        min_age = 1e18;
        ++count;
        continue;
      }
      last_seen = seen;
      const double age = now - seen * vsync_ns;
      age_sum += age;
      ++count;
      ++frames;
      min_age = std::min(min_age, age);
      if (lock && ++samples >= 32) {
        if (min_age > 1.5e6) {
          const double shift = min_age - 1e6;
          start -= shift;
          frames += debt.on_pull(std::chrono::nanoseconds(static_cast<long long>(shift)), num, den);
        }
        samples = 0;
        min_age = 1e18;
      }
    }
    return {count / (now / 1e9), age_sum / count / 1e6};
  }
}  // namespace

TEST(CapturePhase, ExactRateIsKeptWhenTheDisplayIsAMultiple) {
  struct {
    double hz;
    std::uint32_t x100;
  } const cases[] = {{90, 8989}, {180, 8989}, {144, 7192}, {120, 5993}, {60, 2996}};
  for (const auto &c : cases) {
    const auto r = run(c.hz, c.x100, 100, true, 600);
    EXPECT_NEAR(r.fps, c.x100 / 100.0, 0.02) << c.hz << " Hz, asked for " << c.x100 / 100.0;
    // 貼著螢幕的好處要留著：不可以變成一路漂到一整格
    EXPECT_LT(r.age_ms, 4.0) << c.hz << " Hz, asked for " << c.x100 / 100.0;
  }
}

TEST(CapturePhase, NtscRatesAreKeptToo) {
  EXPECT_NEAR(run(60, 60000, 1001, true, 600).fps, 60000.0 / 1001, 0.02);
}

TEST(CapturePhase, IntegerRatesStillFollowTheDisplay) {
  // 要 60 張、螢幕其實是 60.02 Hz：照舊跟著螢幕走，不略過
  const auto r = run(60.02, 60, 1, true, 600);
  EXPECT_NEAR(r.fps, 60.02, 0.03);
  capture_phase::debt_t debt;
  for (int i = 0; i < 1000; ++i) {
    EXPECT_EQ(debt.on_pull(5ms, 60, 1), 0u);
    EXPECT_EQ(debt.on_pull(5ms, 0, 0), 0u);
  }
}

TEST(CapturePhase, DebtCountsWholeIntervals) {
  capture_phase::debt_t debt;
  EXPECT_EQ(debt.on_pull(6ms, 9990, 100), 0u);  // 一格 10.01 ms
  EXPECT_EQ(debt.on_pull(6ms, 9990, 100), 1u);
  EXPECT_EQ(debt.on_pull(6ms, 9990, 100), 0u);
  EXPECT_EQ(debt.on_pull(25ms, 9990, 100), 3u);  // 一次拉好幾格也要還完
  EXPECT_EQ(debt.on_pull(-5ms, 9990, 100), 0u);
  debt.on_pull(9ms, 9990, 100);
  debt.reset();
  EXPECT_EQ(debt.on_pull(9ms, 9990, 100), 0u);
}
