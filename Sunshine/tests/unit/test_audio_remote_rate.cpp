/**
 * @file tests/unit/test_audio_remote_rate.cpp
 * @brief 外地場次的聲音碼率（src/audio_remote_rate.h）：只有「外地＋高品質立體聲」從 512 降到 256 kbps。
 */
#include "../tests_common.h"

#include <src/audio_remote_rate.h>

// 外地場次的高品質立體聲：512 → 256 kbps
TEST(AudioRemoteRate, RemoteHighStereoIsHalved) {
  EXPECT_EQ(audio_remote_rate::bitrate(true, 512000, true), 256000);
}

// 區網場次一律不變（每一組設定的碼率都照原值）
TEST(AudioRemoteRate, LanSessionsKeepTheConfiguredBitrate) {
  for (const int configured : {96000, 512000, 256000, 1536000, 450000, 2048000}) {
    EXPECT_EQ(audio_remote_rate::bitrate(true, configured, false), configured) << configured;
    EXPECT_EQ(audio_remote_rate::bitrate(false, configured, false), configured) << configured;
  }
}

// 外地場次的一般品質與環繞聲不動：一般品質本來就只有 96 kbps，環繞聲每聲道的碼率已經比立體聲低
TEST(AudioRemoteRate, RemoteNormalQualityAndSurroundAreLeftAlone) {
  EXPECT_EQ(audio_remote_rate::bitrate(false, 96000, true), 96000);
  EXPECT_EQ(audio_remote_rate::bitrate(false, 256000, true), 256000);
  EXPECT_EQ(audio_remote_rate::bitrate(false, 1536000, true), 1536000);
  EXPECT_EQ(audio_remote_rate::bitrate(false, 2048000, true), 2048000);
}

// 只會往下調：設定表的高品質立體聲若改得比 256 kbps 低，外地場次不可以反而變高
TEST(AudioRemoteRate, NeverRaisesTheBitrate) {
  EXPECT_EQ(audio_remote_rate::bitrate(true, 128000, true), 128000);
  EXPECT_EQ(audio_remote_rate::bitrate(true, 256000, true), 256000);
}
