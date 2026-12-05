/**
 * @file tests/unit/test_session_rules.cpp
 * @brief 場次啟動／停止的清理規則、client 更新率採用規則、多場並存時畫質訊號的單元測試。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_session_rules（只依賴標頭 src/session_rules.h、src/abr_signals.h）。
 */
#include "../tests_common.h"

#include <src/abr_signals.h>
#include <src/session_rules.h>

namespace sr = session_rules;

TEST(SessionRulesRefreshRate, NotSentOrInvalidIsNotUsed) {
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 0));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, -5994));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(0, 6000));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(-1, 6000));
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 0), 0);
}

TEST(SessionRulesRefreshRate, NtscAndExactRatesAreUsed) {
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 5994));  // 59.94 對 60
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 6000));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(120, 11988));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(24, 2398));  // 23.976
  EXPECT_TRUE(sr::refresh_rate_x100_usable(30, 2997));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(144, 14400));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 6001));  // 面板回報 60.01
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 5994), 5994);
}

TEST(SessionRulesRefreshRate, OnePercentBoundary) {
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 5940));  // 正好 1%
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 5939));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 6060));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 6061));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(1, 101));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(1, 102));
}

TEST(SessionRulesRefreshRate, PanelRateFromOldClientsIsIgnored) {
  // 已發佈的舊 Android client：送的是面板更新率
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 4500));  // 60 fps 被系統壓在 45 Hz
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 12000));  // 開補幀：主機出 60、面板 120
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 9000));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(30, 6000));
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 4500), 0);
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 12000), 0);
}

TEST(SessionRulesRefreshRate, LargeValuesDoNotOverflow) {
  // rtsp.cpp 的範圍檢查放行到 maxFPS 1000、x100 100000
  EXPECT_TRUE(sr::refresh_rate_x100_usable(1000, 100000));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(1000, 98999));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(2147483647, 2147483647));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(1, 2147483647));
}

TEST(SessionRulesClear, NotStartedSlotIsNeverJoined) {
  // /cancel、接管：還沒啟動完的只標記
  EXPECT_EQ(sr::clear_action(true, true, false), sr::clear_action_e::mark_only);
  // 例行清理：不動
  EXPECT_EQ(sr::clear_action(false, true, false), sr::clear_action_e::keep);
}

TEST(SessionRulesClear, StartedSlots) {
  EXPECT_EQ(sr::clear_action(true, false, false), sr::clear_action_e::stop_and_join);  // RUNNING
  EXPECT_EQ(sr::clear_action(true, false, true), sr::clear_action_e::stop_and_join);  // STOPPING
  EXPECT_EQ(sr::clear_action(false, false, true), sr::clear_action_e::stop_and_join);  // 例行清理收停止中的
  EXPECT_EQ(sr::clear_action(false, false, false), sr::clear_action_e::keep);  // 例行清理不動還在跑的
}

namespace {
  struct AbrSignalsTest: testing::Test {
    void SetUp() override {
      abr_signals::reset(1, 80000);
      for (int i = 0; i < 50; i++) {
        abr_signals::note_frame_qp(20, false);
      }
    }

    void TearDown() override {
      abr_signals::reset(-1);
    }
  };
}  // namespace

TEST_F(AbrSignalsTest, SingleSessionReadsTheEncoderValues) {
  for (unsigned n : {0u, 1u}) {
    const auto s = abr_signals::read(n);
    EXPECT_EQ(s.avg_qp_x100, 2000);
    EXPECT_EQ(s.avg_qp_raw_x100, -1);  // 不是 AV1
    EXPECT_EQ(s.codec, 1);
    EXPECT_EQ(s.enc_kbps, 80000);
  }
}

TEST_F(AbrSignalsTest, TwoOrMoreSessionsReadUnknown) {
  for (unsigned n : {2u, 3u, 0xFFFFFFFFu}) {
    const auto s = abr_signals::read(n);
    EXPECT_EQ(s.avg_qp_x100, -1);
    EXPECT_EQ(s.avg_qp_raw_x100, -1);
    EXPECT_EQ(s.codec, -1);
    EXPECT_EQ(s.enc_kbps, -1);
  }
  // 全域值本身沒有被清掉：回到一場時照常讀得到
  EXPECT_EQ(abr_signals::read(1).avg_qp_x100, 2000);
}

TEST(AbrSignalsRead, Av1RawIsReportedForSingleSession) {
  abr_signals::reset(2, 50000);
  abr_signals::note_frame_qp(62, false);
  const auto one = abr_signals::read(1);
  EXPECT_EQ(one.codec, 2);
  EXPECT_EQ(one.avg_qp_raw_x100, 6200);
  EXPECT_EQ(one.avg_qp_x100, 800);
  const auto two = abr_signals::read(2);
  EXPECT_EQ(two.avg_qp_raw_x100, -1);
  EXPECT_EQ(two.avg_qp_x100, -1);
  abr_signals::reset(-1);
}
