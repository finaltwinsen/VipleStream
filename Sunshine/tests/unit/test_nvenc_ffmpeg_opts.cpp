/**
 * @file tests/unit/test_nvenc_ffmpeg_opts.cpp
 * @brief §NVENC-FFMPEG-AQ：FFmpeg *_nvenc 的 spatial-aq 選項（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/nvenc/nvenc_ffmpeg_opts.h>

TEST(NvencFfmpegOpts, OptionNameIsTheOneAllThreeEncodersHave) {
  EXPECT_EQ(nvenc::ffmpeg::k_spatial_aq_option, "spatial-aq");
}

TEST(NvencFfmpegOpts, UnsetKeepsTheOldBehaviour) {
  // 程式預設是「開」，但使用者沒寫：不送，沒動過設定的人畫質與負載不變
  nvenc::nvenc_config config;
  ASSERT_TRUE(config.adaptive_quantization);
  ASSERT_FALSE(config.adaptive_quantization_set);
  EXPECT_FALSE(nvenc::ffmpeg::spatial_aq(config).has_value());
}

TEST(NvencFfmpegOpts, ExplicitValuesAreSent) {
  nvenc::nvenc_config config;
  config.adaptive_quantization_set = true;
  config.adaptive_quantization = true;
  EXPECT_EQ(nvenc::ffmpeg::spatial_aq(config), std::optional<int>(1));
  config.adaptive_quantization = false;
  EXPECT_EQ(nvenc::ffmpeg::spatial_aq(config), std::optional<int>(0));
}
