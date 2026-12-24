/**
 * @file tests/unit/test_media_path_utf8.cpp
 * @brief §MEDIA-RANGE-STREAM：分享路徑 UTF-8 檢查；Windows 的 std::filesystem::path 轉換在
 *        不合法 UTF-8 會丟例外，工作執行緒沒接住會直接終止行程。
 */
#include <gtest/gtest.h>

#include <src/media_range_send.h>

#include <cstdint>
#include <filesystem>
#include <string>

namespace {

  struct rng_t {
    std::uint64_t s = 0x9e3779b97f4a7c15ull;
    explicit rng_t(std::uint64_t seed): s(seed) {
    }
    std::uint64_t next() {
      s ^= s >> 12;
      s ^= s << 25;
      s ^= s >> 27;
      return s * 2685821657736338717ull;
    }
    std::size_t pick(std::size_t n) {
      return n == 0 ? 0 : static_cast<std::size_t>(next() % n);
    }
  };

}  // namespace

TEST(SrvParserFuzz, MediaPathUtf8RejectsMalformedBeforeFilesystemConversion) {

  using media_range_send::valid_utf8_path;

  EXPECT_TRUE(valid_utf8_path(""));

  EXPECT_TRUE(valid_utf8_path("Movies/a.mkv"));

  EXPECT_TRUE(valid_utf8_path("Movies/..hidden/a b.mp4"));

  EXPECT_TRUE(valid_utf8_path("中文/影片.mkv"));

  EXPECT_TRUE(valid_utf8_path("\xf0\x9f\x8e\xac/clip.mp4"));



  const std::string invalid[] = {

    std::string("\xff", 1),

    std::string("\xc0\xaf", 2),

    std::string("\xe0\x80\xaf", 3),

    std::string("\xed\xa0\x80", 3),

    std::string("\xf4\x90\x80\x80", 4),

    std::string("\xe2\x82", 2),

    std::string("ok/\xfe/bad.mkv", 11),

  };

  for (const auto &s : invalid) {

    EXPECT_FALSE(valid_utf8_path(s));

#ifdef _WIN32

    // 這個就是工作執行緒會收到的例外：path 轉換失敗，若沒有先擋掉會終止行程。

    bool threw = false;

    try {

      const std::filesystem::path p(std::u8string(s.begin(), s.end()));

      (void) p;

    }

    catch (const std::exception &) {

      threw = true;

    }

    EXPECT_TRUE(threw) << "sample size " << s.size();

#endif

  }

  EXPECT_FALSE(valid_utf8_path(std::string("a\0b.mkv", 8)));  // safe_relative 也拒絕 NUL



  rng_t r(0x5554463850ull);

  for (int iter = 0; iter < 2000; iter++) {

    std::string bytes;

    const int n = static_cast<int>(r.pick(24));

    for (int i = 0; i < n; i++) {

      bytes.push_back(static_cast<char>(1 + (r.next() % 255u)));

    }

    const bool valid = valid_utf8_path(bytes);

#ifdef _WIN32

    bool fs_ok = true;

    try {

      const std::filesystem::path p(std::u8string(bytes.begin(), bytes.end()));

      (void) p;

    }

    catch (const std::exception &) {

      fs_ok = false;

    }

    if (valid) {

      EXPECT_TRUE(fs_ok) << "iter=" << iter;

    }

    else {

      EXPECT_FALSE(fs_ok) << "iter=" << iter;

    }

#else

    (void) valid;

#endif

  }

}



