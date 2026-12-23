/**
 * @file tests/unit/test_config_keep.cpp
 * @brief §REVIEW-1223 R3-L1：存設定時保留沒動過的鍵（src/config_keep.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_config_keep（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/config_keep.h>

using config_keep::parse;
using keys_t = std::vector<std::string_view>;

TEST(ConfigKeep, ParsesKnownKeys) {
  EXPECT_EQ(parse("browser_stream"), (keys_t {"browser_stream"}));
  EXPECT_EQ(parse(" log_upload , browser_stream"), (keys_t {"log_upload", "browser_stream"}));
  EXPECT_EQ(parse("browser_stream,browser_stream"), (keys_t {"browser_stream"}));
}

// 其他鍵不能用這條路保留：沒送＝回到預設值
TEST(ConfigKeep, IgnoresEverythingElse) {
  EXPECT_TRUE(parse("").empty());
  EXPECT_TRUE(parse(" , ,").empty());
  EXPECT_TRUE(parse("relay_psk").empty());
  EXPECT_TRUE(parse("Browser_Stream").empty());
  EXPECT_EQ(parse("sunshine_name,log_upload"), (keys_t {"log_upload"}));
}
