/**
 * @file tests/unit/test_avcodec_level_pin.cpp
 * @brief Test src/avcodec_level_pin.h（§SF-PARAMSETS-AVC：FFmpeg *_nvenc 建立時明確給的 level／tier）。
 *
 * 期望值盡量對上已知的實測：Windows NVENC 自動選的值（docs/steam_frame_client.md §7.5 與 §VR-AV1 的
 * `pinned … level_idc=` 紀錄）。驅動是否接受明確的 level、降碼後參數集是否真的不變，要在 Linux NVENC 上驗。
 */
#include "../tests_common.h"

#include <src/avcodec_level_pin.h>

using avcodec_level_pin::codec_e;
using avcodec_level_pin::pick;

// Windows 實測：HEVC 4.1 在 26 Mbps 是 High tier、18 Mbps 是 Main tier（Main tier 上限 20 Mbps）。
// 1080p60 的每秒樣本數剛好落在 4.1。
TEST(AvcodecLevelPin, HevcTierFollowsBitrateAtSameLevel) {
  auto hi = pick(codec_e::hevc, 1920, 1080, 60, 26000);
  ASSERT_TRUE(hi.ok);
  EXPECT_EQ(hi.level, 123);
  EXPECT_EQ(hi.tier, 1);
  EXPECT_EQ(hi.max_kbps, 50000);

  auto lo = pick(codec_e::hevc, 1920, 1080, 60, 18000);
  ASSERT_TRUE(lo.ok);
  EXPECT_EQ(lo.level, 123);
  EXPECT_EQ(lo.tier, 0);
  EXPECT_EQ(lo.max_kbps, 20000);
}

// 這就是要修的情況：照整場最高碼率選一次，之後所有較低的碼率都在同一組 level／tier 的範圍內。
TEST(AvcodecLevelPin, PinnedChoiceCoversEveryLowerBitrate) {
  const auto pinned = pick(codec_e::hevc, 2560, 1440, 120, 80000);
  ASSERT_TRUE(pinned.ok);
  for (int64_t kbps = 80000; kbps >= 500; kbps -= 500) {
    EXPECT_LE(kbps, pinned.max_kbps) << kbps;
  }
  // 1440p120：每秒 442 M 樣本 → 5.1；80 Mbps 超過 Main tier 的 40 Mbps → High
  EXPECT_EQ(pinned.level, 153);
  EXPECT_EQ(pinned.tier, 1);
}

// docs/steam_frame_client.md：3456×1728 的 HEVC 90 Hz 要 5.2、72 Hz 要 5.1；H.264 90 Hz 要 6.0、72 Hz 要 5.2。
TEST(AvcodecLevelPin, FrameEyeSizesMatchDocumentedLevels) {
  EXPECT_EQ(pick(codec_e::hevc, 3456, 1728, 90, 50000).level, 156);
  EXPECT_EQ(pick(codec_e::hevc, 3456, 1728, 72, 30000).level, 153);
  EXPECT_EQ(pick(codec_e::h264, 3456, 1728, 90, 50000).level, 60);
  EXPECT_EQ(pick(codec_e::h264, 3456, 1728, 72, 50000).level, 52);
}

// 4320×2160@120 的 HEVC 是 6.1（server log：pinned HEVC level_idc=183）
TEST(AvcodecLevelPin, HevcWideStereo120) {
  const auto c = pick(codec_e::hevc, 4320, 2160, 120, 100000);
  ASSERT_TRUE(c.ok);
  EXPECT_EQ(c.level, 183);
  EXPECT_EQ(c.tier, 0);
}

// §VR-AV1 實測：Eleven Table Tennis 那一場 `pinned AV1 seq_level_idx=14 tier=high`（5.2）
TEST(AvcodecLevelPin, Av1MatchesWindowsReadback) {
  const auto c = pick(codec_e::av1, 3456, 1728, 90, 150000);
  ASSERT_TRUE(c.ok);
  EXPECT_EQ(c.level, 14);
  EXPECT_EQ(c.tier, 1);
  EXPECT_EQ(c.max_kbps, 240000);
}

// 低 level 沒有 High tier：碼率太高時往上一級，不會選出不存在的 High tier
TEST(AvcodecLevelPin, LowLevelsHaveNoHighTier) {
  const auto c = pick(codec_e::hevc, 1280, 720, 30, 15000);
  ASSERT_TRUE(c.ok);
  // 720p30 的尺寸放得進 3.1，但 3.1 只有 Main tier（10 Mbps）→ 4（Main 12 Mbps 不夠、High 30 Mbps）
  EXPECT_EQ(c.level, 120);
  EXPECT_EQ(c.tier, 1);

  const auto a = pick(codec_e::av1, 1280, 720, 30, 15000);
  ASSERT_TRUE(a.ok);
  EXPECT_EQ(a.level, 8);
  EXPECT_EQ(a.tier, 1);
}

// H.264 沒有 tier；High profile 的 MaxBR 乘 1.25
TEST(AvcodecLevelPin, H264UsesHighProfileFactor) {
  // 1080p60：每秒 489,600 巨集區塊 → 4.2（MaxBR 50000×1.25＝62500 kbps）
  auto c = pick(codec_e::h264, 1920, 1080, 60, 60000);
  ASSERT_TRUE(c.ok);
  EXPECT_EQ(c.level, 42);
  EXPECT_EQ(c.tier, 0);
  EXPECT_EQ(c.max_kbps, 62500);
  // 超過 62.5 Mbps → 5.0（135000×1.25）
  c = pick(codec_e::h264, 1920, 1080, 60, 70000);
  ASSERT_TRUE(c.ok);
  EXPECT_EQ(c.level, 50);
}

// 分數幀率：每秒樣本數往上取整，壓線的情況不會被算成放得下
TEST(AvcodecLevelPin, FractionalFrameRateRoundsUp) {
  // 1080p 在 4.1 的上限是 133,693,440／2,073,600 ≈ 64.47 fps
  EXPECT_EQ(pick(codec_e::hevc, 1920, 1080, 59.94, 10000).level, 123);
  EXPECT_EQ(pick(codec_e::hevc, 1920, 1080, 64.5, 10000).level, 150);
}

// 超出規格表或參數不合法：不固定，交回驅動自動選
TEST(AvcodecLevelPin, OutOfTableIsNotPinned) {
  EXPECT_FALSE(pick(codec_e::hevc, 7680, 4320, 240, 100000).ok);
  EXPECT_FALSE(pick(codec_e::hevc, 1920, 1080, 60, 900000).ok);
  EXPECT_FALSE(pick(codec_e::av1, 1920, 1080, 60, 900000).ok);
  EXPECT_FALSE(pick(codec_e::h264, 1920, 1080, 60, 2000000).ok);
  EXPECT_FALSE(pick(codec_e::hevc, 0, 1080, 60, 10000).ok);
  EXPECT_FALSE(pick(codec_e::hevc, 1920, 1080, 0, 10000).ok);
  EXPECT_FALSE(pick(codec_e::hevc, 1920, 1080, 60, 0).ok);
}

// 寬或高超過 sqrt(8×MaxLumaPs) 時不可只看面積
TEST(AvcodecLevelPin, HevcExtremeAspectNeedsHigherLevel) {
  // 8192×128：面積 1,048,576 放得進 4（2,228,224），但寬 8192 超過 4／4.1 的 sqrt(8×2,228,224)≈4222
  // → 要 5（sqrt(8×8,912,896)≈8444）
  const auto c = pick(codec_e::hevc, 8192, 128, 30, 5000);
  ASSERT_TRUE(c.ok);
  EXPECT_EQ(c.level, 150);
}

TEST(AvcodecLevelPin, LevelNames) {
  char buf[8];
  avcodec_level_pin::level_name(codec_e::hevc, 153, buf);
  EXPECT_STREQ(buf, "5.1");
  avcodec_level_pin::level_name(codec_e::hevc, 186, buf);
  EXPECT_STREQ(buf, "6.2");
  avcodec_level_pin::level_name(codec_e::hevc, 123, buf);
  EXPECT_STREQ(buf, "4.1");
  avcodec_level_pin::level_name(codec_e::h264, 42, buf);
  EXPECT_STREQ(buf, "4.2");
  avcodec_level_pin::level_name(codec_e::av1, 14, buf);
  EXPECT_STREQ(buf, "5.2");
  avcodec_level_pin::level_name(codec_e::av1, 0, buf);
  EXPECT_STREQ(buf, "2.0");
}
