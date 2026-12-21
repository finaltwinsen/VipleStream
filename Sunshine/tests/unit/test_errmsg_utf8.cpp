/**
 * @file tests/unit/test_errmsg_utf8.cpp
 * @brief §LOG-ERRMSG-UTF8：系統錯誤訊息轉 UTF-8 工具的單元測試。
 */
#include "../tests_common.h"

#include <string>
#include <system_error>

#if __has_include(<boost/system/error_code.hpp>)
  #include <boost/system/error_code.hpp>
  #define VIPLE_TEST_HAVE_BOOST 1
#endif
#include <src/utf_utils.h>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

namespace {
  int g_convert_calls = 0;

  std::optional<std::string> count_and_fail(std::string_view) {
    ++g_convert_calls;
    return std::nullopt;
  }

  std::optional<std::string> count_and_return_access_denied(std::string_view) {
    ++g_convert_calls;
    // UTF-8「存取被拒。」加尾端 CRLF
    return std::string {"\xE5\xAD\x98\xE5\x8F\x96\xE8\xA2\xAB\xE6\x8B\x92\xE3\x80\x82\r\n"};
  }

  std::optional<std::string> return_invalid_utf8(std::string_view) {
    return std::string {"\xFF\xFE"};
  }

  class std_test_category_t: public std::error_category {
  public:
    const char *name() const noexcept override {
      return "custom";
    }

    std::string message(int ev) const override {
      if (ev == 1) {
        return "permission denied\r\n";
      }
      if (ev == 2) {
        return "";
      }
      if (ev == 3) {
        return "  \r\n\t";
      }
      if (ev == 5) {
        // cp950「存取」加尾端換行
        return "\xA6\x73\xA8\xFA\r\n";
      }
      if (ev == 6) {
        return "\xFF";
      }
      return "unknown";
    }
  };

#ifdef VIPLE_TEST_HAVE_BOOST
  class boost_test_category_t: public boost::system::error_category {
  public:
    const char *name() const noexcept override {
      return "bsys";
    }

    std::string message(int ev) const override {
      if (ev == 1) {
        return "timed out\r\n";
      }
      if (ev == 2) {
        return "";
      }
      return "other";
    }
  };
#endif

  const std_test_category_t &std_test_cat() {
    static const std_test_category_t cat;
    return cat;
  }

#ifdef VIPLE_TEST_HAVE_BOOST
  const boost_test_category_t &boost_test_cat() {
    static const boost_test_category_t cat;
    return cat;
  }
#endif
}  // namespace

TEST(ErrmsgUtf8, ValidUtf8AndAsciiPassThrough) {
  g_convert_calls = 0;
  // 純 ASCII 原樣通過，不應重複呼叫轉碼器
  EXPECT_EQ(utf_utils::format_errmsg("system", 5, "Access denied", &count_and_fail), "system:5 Access denied");
  EXPECT_EQ(utf_utils::acp_to_utf8_with("Access denied", &count_and_fail), "Access denied");
  // 合法 UTF-8（含非 ASCII：「存取被拒」）同樣原樣通過，不應二度轉碼
  const std::string utf8_msg = "\xE5\xAD\x98\xE5\x8F\x96\xE8\xA2\xAB\xE6\x8B\x92";
  EXPECT_TRUE(utf_utils::is_valid_utf8(utf8_msg));
  EXPECT_EQ(utf_utils::format_errmsg("system", 5, utf8_msg, &count_and_fail), "system:5 " + utf8_msg);
  EXPECT_EQ(utf_utils::acp_to_utf8_with(utf8_msg, &count_and_fail), utf8_msg);
  EXPECT_EQ(g_convert_calls, 0);
}

TEST(ErrmsgUtf8, InvalidUtf8Validation) {
  EXPECT_TRUE(utf_utils::is_valid_utf8(""));
  EXPECT_TRUE(utf_utils::is_valid_utf8("hello"));
  EXPECT_TRUE(utf_utils::is_valid_utf8("\xC3\xA9"));  // é
  EXPECT_TRUE(utf_utils::is_valid_utf8("\xE5\xAD\x98"));  // 存
  EXPECT_TRUE(utf_utils::is_valid_utf8("\xF0\x9F\x98\x80"));  // 😀

  // overlong 編碼
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xC0\xAF", 2}));
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xE0\x80\xAF", 3}));
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xF0\x80\x80\xAF", 4}));
  // UTF-16 surrogate
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xED\xA0\x80", 3}));
  // 超過 U+10FFFF
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xF4\x90\x80\x80", 4}));
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xF5\x80\x80\x80", 4}));
  // 孤立續位元組與截斷序列
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\x80", 1}));
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xE5\xAD", 2}));
  EXPECT_FALSE(utf_utils::is_valid_utf8(std::string_view {"\xFF\xFE", 2}));
}

TEST(ErrmsgUtf8, TrimsTrailingWhitespaceAndCrlf) {
  EXPECT_EQ(utf_utils::trim_trailing_ws("  hello world \t\r\n"), "  hello world");
  EXPECT_EQ(utf_utils::format_errmsg("system", 2, "  file not found \r\n\t "), "system:2   file not found");
  EXPECT_EQ(utf_utils::acp_to_utf8_with("bad path\r\n", nullptr), "bad path");
}

TEST(ErrmsgUtf8, EmptyOrWhitespaceOnlyMessage) {
  EXPECT_EQ(utf_utils::format_errmsg("system", 5, "", nullptr), "system:5");
  EXPECT_EQ(utf_utils::format_errmsg("system", 5, " \t\r\n", nullptr), "system:5");
  EXPECT_EQ(utf_utils::format_errmsg("", 7, "", nullptr), "unknown:7");
}

TEST(ErrmsgUtf8, InvalidBytesConvertedOrDroppedAlwaysValidUtf8) {
  g_convert_calls = 0;
  const std::string cp950_bytes = "\xA6\x73\xA8\xFA";
  const std::string expected_utf8 = "\xE5\xAD\x98\xE5\x8F\x96\xE8\xA2\xAB\xE6\x8B\x92\xE3\x80\x82";
  const auto converted = utf_utils::format_errmsg("system", 5, cp950_bytes, &count_and_return_access_denied);
  EXPECT_EQ(g_convert_calls, 1);
  EXPECT_EQ(converted, "system:5 " + expected_utf8);
  EXPECT_TRUE(utf_utils::is_valid_utf8(converted));

  // 轉碼失敗、回傳非法 UTF-8 或無轉碼器時，只回 <類別>:<數值>
  const auto failed = utf_utils::format_errmsg("system", 5, cp950_bytes, &count_and_fail);
  EXPECT_EQ(failed, "system:5");
  EXPECT_TRUE(utf_utils::is_valid_utf8(failed));

  const auto bad_conv = utf_utils::format_errmsg("system", 5, cp950_bytes, &return_invalid_utf8);
  EXPECT_EQ(bad_conv, "system:5");
  EXPECT_TRUE(utf_utils::is_valid_utf8(bad_conv));

  const auto no_conv = utf_utils::format_errmsg("system", 5, cp950_bytes, nullptr);
  EXPECT_EQ(no_conv, "system:5");
  EXPECT_TRUE(utf_utils::is_valid_utf8(no_conv));

  // acp_to_utf8_with 在轉換失敗或無轉碼器時丟棄非法位元組
  const auto stripped1 = utf_utils::acp_to_utf8_with("err: \xFF\xFE", &count_and_fail);
  EXPECT_EQ(stripped1, "err:");
  EXPECT_TRUE(utf_utils::is_valid_utf8(stripped1));

  const auto stripped2 = utf_utils::acp_to_utf8_with("\xFF\xFE", nullptr);
  EXPECT_EQ(stripped2, "");
  EXPECT_TRUE(utf_utils::is_valid_utf8(stripped2));
}

TEST(ErrmsgUtf8, ErrorCodeOverloadsFormatFixed) {
  EXPECT_EQ(utf_utils::errmsg(std::error_code {1, std_test_cat()}), "custom:1 permission denied");
  EXPECT_EQ(utf_utils::errmsg(std::error_code {2, std_test_cat()}), "custom:2");
  EXPECT_EQ(utf_utils::errmsg(std::error_code {3, std_test_cat()}), "custom:3");

#ifdef VIPLE_TEST_HAVE_BOOST
  EXPECT_EQ(utf_utils::errmsg(boost::system::error_code {1, boost_test_cat()}), "bsys:1 timed out");
  EXPECT_EQ(utf_utils::errmsg(boost::system::error_code {2, boost_test_cat()}), "bsys:2");
#endif
}

#ifdef _WIN32
TEST(ErrmsgUtf8, WindowsAcpConversion) {
  const std::string cp950_bytes = "\xA6\x73\xA8\xFA";  // cp950「存取」
  EXPECT_FALSE(utf_utils::is_valid_utf8(cp950_bytes));

  const std::string out_str = utf_utils::acp_to_utf8(cp950_bytes + "\r\n");
  EXPECT_TRUE(utf_utils::is_valid_utf8(out_str));

  const std::string out_ec = utf_utils::errmsg(std::error_code {5, std_test_cat()});
  EXPECT_TRUE(utf_utils::is_valid_utf8(out_ec));

  const std::string out_bad = utf_utils::errmsg(std::error_code {6, std_test_cat()});
  EXPECT_TRUE(utf_utils::is_valid_utf8(out_bad));

  if (GetACP() == 950) {
    EXPECT_EQ(out_str, "\xE5\xAD\x98\xE5\x8F\x96");
    EXPECT_EQ(out_ec, "custom:5 \xE5\xAD\x98\xE5\x8F\x96");
    EXPECT_EQ(out_bad, "custom:6");
  }
}
#endif
