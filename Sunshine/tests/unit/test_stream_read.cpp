/**
 * @file tests/unit/test_stream_read.cpp
 * @brief §REVIEW-1223 R3-M1：讀取錯誤不丟例外（src/stream_read.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_stream_read（只依賴標頭）。
 */
#include "../tests_common.h"

#include <iterator>
#include <sstream>
#include <src/stream_read.h>
#include <stdexcept>
#include <streambuf>

namespace {
  /// 先給 10 個字元，再讀就丟例外（filebuf 遇到讀取錯誤的樣子）
  struct failing_buf_t: std::streambuf {
    char data[10] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j'};

    failing_buf_t() {
      setg(data, data, data + sizeof(data));
    }

    int_type underflow() override {
      throw std::runtime_error("read error");
    }
  };
}  // namespace

TEST(StreamRead, ReadsEverything) {
  const std::string big(20000, 'x');
  std::istringstream in {big};
  EXPECT_EQ(stream_read::rest(in), big);
  EXPECT_FALSE(in.bad());

  std::istringstream empty;
  EXPECT_EQ(stream_read::rest(empty), "");
  EXPECT_FALSE(empty.bad());
}

TEST(StreamRead, ReadErrorSetsBadbitInsteadOfThrowing) {
  failing_buf_t buf;
  std::istream in {&buf};
  EXPECT_NO_THROW(stream_read::rest(in));
  EXPECT_TRUE(in.bad());

  // 原本的寫法會丟出來
  failing_buf_t old_buf;
  std::istream old_in {&old_buf};
  EXPECT_ANY_THROW((std::string {std::istreambuf_iterator<char> {old_in}, std::istreambuf_iterator<char> {}}));
}
