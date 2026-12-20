/**
 * @file tests/unit/test_qsv_rebuild_policy.cpp
 * @brief §QSV-ABR／§ABR-REBUILD：編碼器碼率重建時機與就地改碼率判定。
 */
#include <src/qsv_rebuild_policy.h>

#include <gtest/gtest.h>

using video::qsv_rebuild::due;
using video::qsv_rebuild::encoder_rebuilds_for_bitrate;
using video::qsv_rebuild::kMinAgeMs;
using video::qsv_rebuild::rebuild_target_kbps;
using video::qsv_rebuild::takes_bitrate_in_place;

TEST(QsvRebuildPolicy, NothingPendingOrTooYoung) {
  EXPECT_FALSE(due(10000, 0, 60000));
  EXPECT_FALSE(due(10000, 5000, 1999));
  EXPECT_FALSE(due(10000, 30000, 1999));
}

TEST(QsvRebuildPolicy, CutAppliesAfterMinAge) {
  EXPECT_TRUE(due(17000, 8500, 2000));
  EXPECT_TRUE(due(17000, 16000, 2000));
}

TEST(QsvRebuildPolicy, SmallRampWaitsForSettle) {
  EXPECT_FALSE(due(1500, 2349, 2000));
  EXPECT_FALSE(due(1500, 2999, 9999));
  EXPECT_TRUE(due(1500, 2349, 10000));
}

TEST(QsvRebuildPolicy, BigRampAppliesAfterMinAge) {
  EXPECT_TRUE(due(1500, 3000, 2000));
  EXPECT_TRUE(due(1500, 17000, 2000));
}

// 12-16 的實例：1.5 Mbps 起、每 1.5 秒加 850 kbps 回到 17 Mbps，重建次數要在 5 次以內（原本每一步都重建，約 18 次）
TEST(QsvRebuildPolicy, RampFromFloorRebuildsFewTimes) {
  int current = 1500, target = 1500, rebuilds = 0;
  long age = 0;
  for (long t = 0; t <= 60000; t += 100) {
    if (t % 1500 == 0 && target < 17000) {
      target = target + 850 > 17000 ? 17000 : target + 850;
    }
    const int pending = (target > current + current / 10) ? target : 0;
    if (due(current, pending, age)) {
      current = pending;
      age = 0;
      ++rebuilds;
    } else {
      age += 100;
    }
  }
  EXPECT_EQ(current, 17000);
  EXPECT_LE(rebuilds, 5);
  EXPECT_GE(rebuilds, 3);
}

TEST(QsvRebuildPolicy, TakesBitrateInPlaceSupported) {
  EXPECT_TRUE(takes_bitrate_in_place("h264_nvenc"));
  EXPECT_TRUE(takes_bitrate_in_place("hevc_nvenc"));
  EXPECT_TRUE(takes_bitrate_in_place("av1_nvenc"));
  EXPECT_TRUE(takes_bitrate_in_place("libx264"));
}

TEST(QsvRebuildPolicy, TakesBitrateInPlaceNeedsRebuild) {
  EXPECT_FALSE(takes_bitrate_in_place("h264_qsv"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_qsv"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_qsv"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_amf"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_amf"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_amf"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_vaapi"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_vaapi"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_vaapi"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_mf"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_mf"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_mf"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_vulkan"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_vulkan"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_vulkan"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_videotoolbox"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_videotoolbox"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_videotoolbox"));
  EXPECT_FALSE(takes_bitrate_in_place("libx265"));
  EXPECT_FALSE(takes_bitrate_in_place("libsvtav1"));
  EXPECT_FALSE(takes_bitrate_in_place(""));
  EXPECT_FALSE(takes_bitrate_in_place("unknown_codec"));
}

TEST(QsvRebuildPolicy, RebuildTargetIsClampedToTheHostLimit) {
  // 主機上限 50 Mbps、編碼器已經在 50 Mbps：client 要 150 Mbps 或 100 Mbps 都不該重建（重建出來一模一樣）
  EXPECT_EQ(rebuild_target_kbps(150000, 50000, 50000), 0);
  EXPECT_EQ(rebuild_target_kbps(100000, 50000, 50000), 0);
  // 差不到一成不動（上限之內）
  EXPECT_EQ(rebuild_target_kbps(46000, 50000, 50000), 0);
  EXPECT_EQ(rebuild_target_kbps(54000, 0, 50000), 0);
  // 調降超過一成：照目標重建
  EXPECT_EQ(rebuild_target_kbps(40000, 50000, 50000), 40000);
  // 從低處回升、目標高過上限：重建成上限，不是目標
  EXPECT_EQ(rebuild_target_kbps(150000, 50000, 20000), 50000);
  // 沒有設上限：照目標
  EXPECT_EQ(rebuild_target_kbps(150000, 0, 50000), 150000);
  // 剛好差一成要重建（跟原本的 diff * 10 < current 同一條線）
  EXPECT_EQ(rebuild_target_kbps(45000, 0, 50000), 45000);
  EXPECT_EQ(rebuild_target_kbps(45001, 0, 50000), 0);
  // 第一個編碼器的 config.bitrate 沒夾過（比上限大）時，夾過的目標只會比目前的小或相等，交給 due() 一定是「調降」
  EXPECT_TRUE(due(150000, rebuild_target_kbps(40000, 45000, 150000), kMinAgeMs));
}

TEST(QsvRebuildPolicy, ControlSideGuessMatchesTheCodecRule) {
  // 控制端在編碼器開出來之前就要知道「改碼率要不要重建」，照編碼器種類猜；要跟實際 codec 名稱的判斷一致
  for (const char *n : {"quicksync", "amdvce", "mediafoundation", "vaapi", "vulkan", "videotoolbox"}) {
    for (int fmt = 0; fmt <= 2; ++fmt) {
      EXPECT_TRUE(encoder_rebuilds_for_bitrate(n, fmt)) << n << ' ' << fmt;
    }
  }
  for (int fmt = 0; fmt <= 2; ++fmt) {
    EXPECT_FALSE(encoder_rebuilds_for_bitrate("nvenc", fmt)) << fmt;
  }
  // 軟體編碼：H.264 是 libx264（就地改），HEVC 是 libx265、AV1 是 libsvtav1（要重建）
  EXPECT_EQ(encoder_rebuilds_for_bitrate("software", 0), !takes_bitrate_in_place("libx264"));
  EXPECT_EQ(encoder_rebuilds_for_bitrate("software", 1), !takes_bitrate_in_place("libx265"));
  EXPECT_EQ(encoder_rebuilds_for_bitrate("software", 2), !takes_bitrate_in_place("libsvtav1"));
  EXPECT_FALSE(encoder_rebuilds_for_bitrate("", 1));
}
