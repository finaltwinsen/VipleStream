/**
 * @file tests/unit/test_media_share_ext.cpp
 * @brief Test src/media_share_ext.h：影片分享認得的副檔名（含 .mpg／.mpeg／.vob／.ts／.m2ts）。
 */
#include <gtest/gtest.h>

#include <src/media_share_ext.h>

TEST(MediaShareExtTest, RecognizesMpegAndTransportVideos) {
  for (const char *name : {"a.mpg", "a.mpeg", "a.vob", "a.ts", "a.m2ts", "a.mts", "A.MPG", "clip.Mpeg", "disc.VOB", "stream.TS", "movie.M2TS"}) {
    EXPECT_TRUE(media_share::ext::is_video_path(std::filesystem::path(name))) << name;
  }
}

TEST(MediaShareExtTest, RecognizesExistingFormats) {
  for (const char *name : {"a.mp4", "a.m4v", "a.mkv", "a.webm", "a.mov", "a.avi", "a.flv", "A.MP4"}) {
    EXPECT_TRUE(media_share::ext::is_video_path(std::filesystem::path(name))) << name;
  }
}

TEST(MediaShareExtTest, RejectsNonVideoNames) {
  for (const char *name : {"", "noext", "a.txt", "a.vob.tmp", "a.mpg.part", "mpg", ".mpg.txt", "a.mp5", "a.vobs"}) {
    EXPECT_FALSE(media_share::ext::is_video_path(std::filesystem::path(name))) << name;
  }
}
