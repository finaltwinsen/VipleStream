/**
 * @file tests/unit/test_self_update_policy.cpp
 * @brief 主機自我更新的純規則（src/self_update_policy.h）單元測試。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_self_update_policy（header-only，沒有其他來源）。
 */
#include "../tests_common.h"

#include <string>

#include <src/self_update_policy.h>

namespace p = self_update_policy;

TEST(SelfUpdatePolicySha256, ValidHex) {
  EXPECT_TRUE(p::sha256_hex_valid(std::string(64, 'a')));
  EXPECT_TRUE(p::sha256_hex_valid(std::string(64, '0')));
  EXPECT_TRUE(p::sha256_hex_valid(std::string(64, 'F')));
  EXPECT_FALSE(p::sha256_hex_valid(""));
  EXPECT_FALSE(p::sha256_hex_valid(std::string(63, 'a')));
  EXPECT_FALSE(p::sha256_hex_valid(std::string(65, 'a')));
  EXPECT_FALSE(p::sha256_hex_valid(std::string(64, 'g')));
  EXPECT_FALSE(p::sha256_hex_valid("none"));
}

TEST(SelfUpdatePolicySha256, CompareIsCaseInsensitiveAndFailsClosed) {
  const std::string download = std::string(64, 'a');
  const std::string recomputed = std::string(64, 'A');
  EXPECT_TRUE(p::sha256_hex_matches(download, recomputed));
  EXPECT_TRUE(p::sha256_hex_matches(recomputed, download));

  std::string different = download;
  different.back() = 'b';
  EXPECT_FALSE(p::sha256_hex_matches(download, different));

  // 下載後沒驗到值、或算出來不是 64 字元十六進位：一律不採用
  EXPECT_FALSE(p::sha256_hex_matches("", download));
  EXPECT_FALSE(p::sha256_hex_matches(download, ""));
  EXPECT_FALSE(p::sha256_hex_matches("none", "none"));
  EXPECT_FALSE(p::sha256_hex_matches(std::string(63, 'a'), std::string(63, 'a')));
}

TEST(SelfUpdatePolicyQuote, PathsWithSpacesAndTrailingBackslash) {
  // 服務路徑：Program Files 含空白，一定要整串包起來
  EXPECT_EQ(p::quote_windows_arg(L"C:\\Program Files\\VipleStream-Server\\tools\\viplestream-svc.exe"),
            L"\"C:\\Program Files\\VipleStream-Server\\tools\\viplestream-svc.exe\"");
  // 沒有空白也照樣加引號，呼叫端不必自己判斷
  EXPECT_EQ(p::quote_windows_arg(L"C:\\VipleStream"), L"\"C:\\VipleStream\"");
  // 結尾反斜線要加倍，否則會把結尾的引號逃逸掉
  EXPECT_EQ(p::quote_windows_arg(L"C:\\Program Files\\VipleStream-Server\\"),
            L"\"C:\\Program Files\\VipleStream-Server\\\\\"");
  // 路徑裡不可能有引號，但規則仍要正確
  EXPECT_EQ(p::quote_windows_arg(L"a\"b"), L"\"a\\\"b\"");
  EXPECT_EQ(p::quote_windows_arg(L""), L"\"\"");
}

TEST(SelfUpdatePolicyTimeout, OnlyStartingMayBeTerminated) {
  EXPECT_EQ(p::timeout_action("starting"), p::timeout_action_e::terminate);
  EXPECT_TRUE(p::timeout_left_running("starting") == false);

  // 已經開始動服務或檔案：不可以中途殺掉
  EXPECT_EQ(p::timeout_action("replacing"), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("restarting"), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("done"), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("failed"), p::timeout_action_e::leave_running);

  // 沒寫、讀不到、未知值：寧可留著讓它走完回滾
  EXPECT_EQ(p::timeout_action(""), p::timeout_action_e::leave_running);
  EXPECT_EQ(p::timeout_action("whatever"), p::timeout_action_e::leave_running);
  EXPECT_TRUE(p::timeout_left_running("replacing"));
  EXPECT_TRUE(p::timeout_left_running(""));
}
