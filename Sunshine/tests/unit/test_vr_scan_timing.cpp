/**
 * @file tests/unit/test_vr_scan_timing.cpp
 * @brief §VR-SCAN-TIMING：VR 遊戲 /launch 的掃描時間線（相對於場次起點、快取命中、先掃／背景掃、接上 runtime）。
 */
#include <gtest/gtest.h>

#include <src/vr/vr_scan_timing.h>

using namespace vr::scan_timing;

TEST(VrScanTimingTest, NoScanThenAttachPrintsOnce) {
  record_t r;
  begin(r, 730, 1000);
  note_attached(r, 2500);
  auto line = take_line(r, false);
  ASSERT_TRUE(line.has_value());
  EXPECT_NE(line->find("[VIPLE-VR-SCAN] appid=730 when=none cache=none scans=0 hits=0 misses=0"), std::string::npos);
  EXPECT_NE(line->find("startMs=n/a endMs=n/a scanMs=0 attachMs=1500 scanToAttachMs=n/a"), std::string::npos);
  EXPECT_FALSE(take_line(r, true).has_value());
}

TEST(VrScanTimingTest, MissBeforeAttachHasOffsetsAndDelta) {
  record_t r;
  begin(r, 730, 1000);
  note_scan_start(r, 1200, when_e::before);
  note_scan_end(r, 1550, false);
  // 還沒接上 runtime，先不印
  EXPECT_FALSE(take_line(r, false).has_value());
  note_attached(r, 2000);
  auto line = take_line(r, false);
  ASSERT_TRUE(line.has_value());
  EXPECT_NE(line->find("when=before cache=miss scans=1 hits=0 misses=1"), std::string::npos);
  EXPECT_NE(line->find("startMs=200 endMs=550 scanMs=350 attachMs=1000 scanToAttachMs=450"), std::string::npos);
}

TEST(VrScanTimingTest, CacheHitSkipsScanWork) {
  record_t r;
  begin(r, 730, 1000);
  note_scan_start(r, 1100, when_e::before);
  note_scan_end(r, 1101, true);
  note_attached(r, 1600);
  auto line = take_line(r, false);
  ASSERT_TRUE(line.has_value());
  EXPECT_NE(line->find("when=before cache=hit scans=1 hits=1 misses=0"), std::string::npos);
  EXPECT_NE(line->find("startMs=100 endMs=101 scanMs=1 attachMs=600 scanToAttachMs=499"), std::string::npos);
}

TEST(VrScanTimingTest, BackgroundScanEndingAfterAttachWaits) {
  record_t r;
  begin(r, 730, 1000);
  note_scan_start(r, 1200, when_e::background);
  note_attached(r, 1500);
  // 背景掃描還沒結束：等掃完才印
  EXPECT_FALSE(take_line(r, false).has_value());
  note_scan_end(r, 1800, false);
  auto line = take_line(r, false);
  ASSERT_TRUE(line.has_value());
  EXPECT_NE(line->find("when=background cache=miss scans=1 hits=0 misses=1"), std::string::npos);
  EXPECT_NE(line->find("startMs=200 endMs=800 scanMs=600 attachMs=500 scanToAttachMs=-300"), std::string::npos);
}

TEST(VrScanTimingTest, FinishForcesLineWithoutAttach) {
  record_t r;
  begin(r, 730, 1000);
  note_scan_start(r, 1100, when_e::before);
  note_scan_end(r, 1350, false);
  EXPECT_FALSE(take_line(r, false).has_value());
  auto line = take_line(r, true);
  ASSERT_TRUE(line.has_value());
  EXPECT_NE(line->find("attachMs=n/a scanToAttachMs=n/a"), std::string::npos);
  EXPECT_FALSE(take_line(r, true).has_value());
}

TEST(VrScanTimingTest, TwoAttemptsCountBothScans) {
  record_t f;
  begin(f, 730, 1000);
  note_scan_start(f, 1200, when_e::before);
  note_scan_end(f, 1500, false);
  // 第一次嘗試在接上之前失敗，同一次啟動退階後第二次沿用剛才寫下的掃描紀錄
  note_scan_start(f, 2000, when_e::before);
  note_scan_end(f, 2001, true);
  note_attached(f, 2600);
  auto line = take_line(f, false);
  ASSERT_TRUE(line.has_value());
  EXPECT_NE(line->find("when=before cache=miss scans=2 hits=1 misses=1"), std::string::npos);
  EXPECT_NE(line->find("startMs=200 endMs=1001 scanMs=301 attachMs=1600 scanToAttachMs=599"), std::string::npos);
}
