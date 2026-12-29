/**
 * @file tests/unit/test_kms_vblank_stats.cpp
 * @brief KMS 擷取的取樣時刻離最近一次螢幕更新多遠（src/platform/linux/kms_vblank_stats.h）。
 */
#include "../tests_common.h"

#include <src/platform/linux/kms_vblank_stats.h>

#include <cerrno>
#include <cmath>

using namespace platf::kms_vblank;
using namespace std::chrono_literals;

namespace {
  using clock_type = stats_t::clock;

  clock_type::time_point at_ms(double ms) {
    return clock_type::time_point {std::chrono::duration_cast<clock_type::duration>(std::chrono::duration<double, std::milli>(ms))};
  }

  /// 螢幕 hz、取樣 fps，跑到有報告為止。合成器每次更新都換 framebuffer
  std::optional<report_t> run(double hz, double fps, double offset_ms, double max_s = 40) {
    stats_t s;
    const double refresh_ms = 1000.0 / hz;
    for (int i = 0;; ++i) {
      const double t = 1000.0 + offset_ms + i * 1000.0 / fps;
      if (t > 1000.0 + max_s * 1000.0) {
        return std::nullopt;
      }
      const auto seq = static_cast<std::uint64_t>(std::floor(t / refresh_ms));
      s.note(at_ms(t), static_cast<std::uint32_t>(100 + seq % 3), {seq, static_cast<std::int64_t>(static_cast<double>(seq) * refresh_ms * 1e6)});
      if (auto r = s.take(at_ms(t))) {
        return r;
      }
    }
  }
}  // namespace

TEST(KmsVblankStatsTest, ReportsOnceAWindowWithTheRealRefreshRate) {
  // 59.94 Hz 螢幕、60 fps 取樣：相位慢慢漂過整個週期，平均差半個週期
  const auto r = run(59.94, 60, 0);
  ASSERT_TRUE(r);
  EXPECT_NEAR(r->secs, 30.0, 0.05);
  EXPECT_NEAR(r->samples, 1801, 2);
  EXPECT_NEAR(r->refresh_hz, 59.94, 0.01);
  EXPECT_NEAR(r->age_avg_ms, 8.3, 0.7);
  EXPECT_NEAR(r->age_p50_ms, 8.3, 1.2);
  EXPECT_NEAR(r->age_p95_ms, 15.8, 0.8);
  EXPECT_EQ(r->error, 0);
}

TEST(KmsVblankStatsTest, ALockedPhaseShowsAsAFixedAge) {
  const auto r = run(120, 60, 1.0 - std::fmod(1000.0, 1000.0 / 120) + 1000.0 / 120);
  ASSERT_TRUE(r);
  EXPECT_NEAR(r->refresh_hz, 120.0, 0.05);
  EXPECT_NEAR(r->age_avg_ms, 1.0, 0.05);
  EXPECT_NEAR(r->age_p95_ms, 1.0, 0.05);
  EXPECT_EQ(r->repeated, 0u);
}

TEST(KmsVblankStatsTest, CountsSamplesWithoutANewPicture) {
  const auto r = run(30, 60, 0.5);
  ASSERT_TRUE(r);
  EXPECT_NEAR(r->repeated, r->samples / 2.0, 2.0);
}

TEST(KmsVblankStatsTest, NothingBeforeTheWindowEnds) {
  EXPECT_FALSE(run(60, 60, 0, 29.5));  // 編碼器探測與很短的場次不會寫這一行
}

TEST(KmsVblankStatsTest, ARefreshBetweenTheSampleAndTheQuestionCountsAsZero) {
  stats_t s;
  s.note(at_ms(1000), 1, {10, 1'000'200'000});
  s.note(at_ms(31000), 1, {1810, 31'000'100'000});
  const auto r = s.take(at_ms(31000));
  ASSERT_TRUE(r);
  EXPECT_EQ(r->age_avg_ms, 0.0);
  EXPECT_NEAR(r->refresh_hz, 60.0, 0.01);
}

TEST(KmsVblankStatsTest, AnUnsupportedDriverIsAskedOnceAndReportedOnce) {
  stats_t s;
  ASSERT_TRUE(s.wanted());
  s.note_error(EOPNOTSUPP);
  EXPECT_FALSE(s.wanted());
  int reports = 0;
  for (int i = 0; i < 200; ++i) {
    if (const auto r = s.take(at_ms(1000 + i * 1000.0))) {
      ++reports;
      EXPECT_EQ(r->error, EOPNOTSUPP);
      EXPECT_NEAR(r->secs, 30.0, 0.01);
    }
  }
  EXPECT_EQ(reports, 1);
}

TEST(KmsVblankStatsTest, AShortFailureDoesNotEndTheStatistics) {
  // 換模式的那一下會暫時回 EINVAL：照樣有報告，不可以說成驅動不支援
  stats_t s;
  std::optional<report_t> r;
  for (int i = 0; i <= 3100 && !r; ++i) {
    if (i == 1500) {
      s.note_error(EINVAL);
    } else {
      s.note(at_ms(1000 + i * 10.0), 1, {static_cast<std::uint64_t>(i), static_cast<std::int64_t>((1000 + i * 10.0) * 1e6)});
    }
    r = s.take(at_ms(1000 + i * 10.0));
  }
  ASSERT_TRUE(r);
  EXPECT_EQ(r->error, 0);
  EXPECT_EQ(r->samples, 3000u);
  // 一直問不到才放棄
  for (int i = 1; i < k_max_misses; ++i) {
    s.note_error(EINVAL);
    EXPECT_TRUE(s.wanted());
  }
  s.note_error(EINVAL);
  EXPECT_FALSE(s.wanted());
}

TEST(KmsVblankStatsTest, StartsOverAfterAReport) {
  stats_t s;
  for (int i = 0; i <= 3000; ++i) {
    s.note(at_ms(1000 + i * 10.0), 1, {static_cast<std::uint64_t>(i), static_cast<std::int64_t>((1000 + i * 10.0) * 1e6)});
  }
  ASSERT_TRUE(s.take(at_ms(31000)));
  EXPECT_FALSE(s.take(at_ms(31001)));
  s.note(at_ms(31010), 1, {3001, 31'010'000'000});
  EXPECT_FALSE(s.take(at_ms(31010)));
  const auto r = s.take(at_ms(61010));
  ASSERT_TRUE(r);
  EXPECT_EQ(r->samples, 1u);
  EXPECT_EQ(r->repeated, 0u);
  EXPECT_EQ(r->refresh_hz, 0.0);  // 只有一次，算不出更新率
}

TEST(KmsVblankStatsTest, RefreshX100SurvivesWindowReset) {
  // §VIEW-PHASE 第二輪用：take() 把視窗清掉後，頭一兩張還估不出更新率，
  // refresh_x100 不可以短暫歸零（呼叫端會誤判成拿不到更新率而停住）。
  stats_t s;
  EXPECT_EQ(s.refresh_x100(), 0u);  // 還沒有任何樣本
  s.note(at_ms(1000), 1, {100, 1'000'000'000});
  EXPECT_EQ(s.refresh_x100(), 0u);  // 只有一張，seq 差還是 0
  s.note(at_ms(31000), 1, {1900, 31'000'000'000});  // 1800 格／30 秒 = 60 Hz
  EXPECT_EQ(s.refresh_x100(), 6000u);
  ASSERT_TRUE(s.take(at_ms(31000)));
  EXPECT_EQ(s.refresh_x100(), 6000u);  // 視窗剛重置：沿用上一個值
  s.note(at_ms(31010), 1, {1901, 31'010'000'000});
  EXPECT_EQ(s.refresh_x100(), 6000u);  // 新視窗只有一張：還是沿用
}
