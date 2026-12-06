/**
 * @file tests/unit/test_audio_tx_guard.cpp
 * @brief §AUDIO-TX-GUARD：多連線音訊 socket 一直送不出去時的記錄與重建規則（src/audio_tx_guard.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_audio_tx_guard（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/audio_tx_guard.h>
#include <vector>

namespace ag = audio_tx_guard;
using namespace std::chrono_literals;

namespace {
  const ag::steady::time_point t0 = ag::steady::time_point {} + 10ms;

  /// 每 5 ms 失敗一次，從 from 送到 to（不含）；影像累計每次 +video_step。回傳期間要求重建的時刻
  std::vector<ag::steady::time_point> fail_span(ag::link_fail_t &f, ag::steady::time_point from, ag::steady::time_point to, uint64_t &video, uint64_t video_step) {
    std::vector<ag::steady::time_point> rebuilds;
    for (auto t = from; t < to; t += 5ms) {
      video += video_step;
      if (f.on_fail(true, video, t).want_rebuild) {
        rebuilds.push_back(t);
      }
    }
    return rebuilds;
  }
}  // namespace

// 沒失敗過：送成功不產生任何事件
TEST(AudioTxGuard, OkWithoutFailureIsQuiet) {
  ag::link_fail_t f;
  const auto r = f.on_ok(t0);
  EXPECT_FALSE(r.log_first);
  EXPECT_FALSE(r.log_still);
  EXPECT_FALSE(r.log_recover);
  EXPECT_FALSE(r.want_rebuild);
  EXPECT_FALSE(f.failing());
}

// 第一次失敗只印錯誤碼，不重建
TEST(AudioTxGuard, FirstFailureLogsOnly) {
  ag::link_fail_t f;
  const auto r = f.on_fail(true, 100, t0);
  EXPECT_TRUE(r.log_first);
  EXPECT_FALSE(r.log_still);
  EXPECT_FALSE(r.want_rebuild);
  EXPECT_EQ(r.fails, 1u);
  EXPECT_EQ(r.would_block, 1u);
  EXPECT_TRUE(f.failing());
}

// 短暫失敗（< 1 s）後恢復：印恢復、不重建
TEST(AudioTxGuard, ShortFailureRecoversWithoutRebuild) {
  ag::link_fail_t f;
  uint64_t video = 0;
  const auto rb = fail_span(f, t0, t0 + 900ms, video, 10);
  EXPECT_TRUE(rb.empty());
  const auto r = f.on_ok(t0 + 900ms);
  EXPECT_TRUE(r.log_recover);
  EXPECT_EQ(r.fails, 180u);
  EXPECT_EQ(r.would_block, 180u);
  EXPECT_EQ(r.fail_ms, 900);
  EXPECT_EQ(r.rebuilds, 0u);
  EXPECT_FALSE(f.failing());
}

// 連續失敗 1 s、同連線影像有送出去 → 要求一次重建；之後依 5、10、20、30、30 s 退避
TEST(AudioTxGuard, RebuildAfterOneSecondThenBackoff) {
  ag::link_fail_t f;
  uint64_t video = 0;
  const auto rb = fail_span(f, t0, t0 + 100s, video, 10);
  ASSERT_GE(rb.size(), 6u);
  EXPECT_EQ(rb[0] - t0, 1000ms);
  EXPECT_EQ(rb[1] - rb[0], 5000ms);
  EXPECT_EQ(rb[2] - rb[1], 10000ms);
  EXPECT_EQ(rb[3] - rb[2], 20000ms);
  EXPECT_EQ(rb[4] - rb[3], 30000ms);
  EXPECT_EQ(rb[5] - rb[4], 30000ms);
  EXPECT_EQ(f.rebuild_gap(), ag::k_rebuild_gap_max);
}

// 影像也沒有送出去（鏈路本身不通）：只記錄、不重建
TEST(AudioTxGuard, NoRebuildWhenVideoStalled) {
  ag::link_fail_t f;
  uint64_t video = 500;
  const auto rb = fail_span(f, t0, t0 + 20s, video, 0);
  EXPECT_TRUE(rb.empty());
}

// 影像在一段失敗途中才恢復：恢復之後的下一次檢查就重建
TEST(AudioTxGuard, RebuildOnceVideoMoves) {
  ag::link_fail_t f;
  uint64_t video = 500;
  EXPECT_TRUE(fail_span(f, t0, t0 + 3s, video, 0).empty());
  const auto rb = fail_span(f, t0 + 3s, t0 + 4s, video, 10);
  ASSERT_EQ(rb.size(), 1u);
  EXPECT_EQ(rb[0], t0 + 3s);
}

// 重建之後影像不再前進：不再重建（重建點會重設影像的基準）
TEST(AudioTxGuard, RebuildNeedsVideoProgressSinceLastRebuild) {
  ag::link_fail_t f;
  uint64_t video = 0;
  ASSERT_EQ(fail_span(f, t0, t0 + 1005ms, video, 10).size(), 1u);
  EXPECT_TRUE(fail_span(f, t0 + 1005ms, t0 + 30s, video, 0).empty());
}

// 持續失敗時每 5 秒印一行彙總（第一行是 log_first，不重複）
TEST(AudioTxGuard, StillFailingLogInterval) {
  ag::link_fail_t f;
  std::vector<ag::steady::time_point> logs;
  for (auto t = t0; t < t0 + 16s; t += 5ms) {
    const auto r = f.on_fail(false, 0, t);
    EXPECT_FALSE(r.log_first && r.log_still);
    if (r.log_still) {
      logs.push_back(t);
      EXPECT_EQ(r.would_block, 0u);
    }
  }
  ASSERT_EQ(logs.size(), 3u);
  EXPECT_EQ(logs[0] - t0, 5s);
  EXPECT_EQ(logs[1] - t0, 10s);
  EXPECT_EQ(logs[2] - t0, 15s);
}

// 恢復之後再失敗：重新開始一段，退避歸零（又是 1 s 就重建）
TEST(AudioTxGuard, RecoveryResetsBackoff) {
  ag::link_fail_t f;
  uint64_t video = 0;
  ASSERT_EQ(fail_span(f, t0, t0 + 7s, video, 10).size(), 2u);
  const auto r = f.on_ok(t0 + 7s);
  EXPECT_TRUE(r.log_recover);
  EXPECT_EQ(r.rebuilds, 2u);
  EXPECT_EQ(f.rebuild_gap(), ag::k_rebuild_gap_min);

  const auto again = f.on_fail(true, video, t0 + 8s);
  EXPECT_TRUE(again.log_first);
  EXPECT_EQ(again.fails, 1u);
  const auto rb = fail_span(f, t0 + 8s + 5ms, t0 + 10s, video, 10);
  ASSERT_EQ(rb.size(), 1u);
  EXPECT_EQ(rb[0], t0 + 9s);
}

// 時間倒退：不會因此提早重建或當掉
TEST(AudioTxGuard, ClockGoingBackwards) {
  ag::link_fail_t f;
  EXPECT_TRUE(f.on_fail(true, 1, t0 + 10s).log_first);
  const auto r = f.on_fail(true, 2, t0 + 5s);
  EXPECT_FALSE(r.want_rebuild);
  EXPECT_FALSE(r.log_still);
  EXPECT_EQ(r.fail_ms, 0);
  // 從倒退後的時刻算 1 s 才重建
  EXPECT_FALSE(f.on_fail(true, 3, t0 + 5s + 999ms).want_rebuild);
  EXPECT_TRUE(f.on_fail(true, 4, t0 + 6s).want_rebuild);
}
