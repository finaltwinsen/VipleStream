/**
 * @file tests/unit/test_csrf_origin.cpp
 * @brief §REVIEW-1213 H28：Web UI CSRF 的同源判斷（src/csrf_origin.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_csrf_origin（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/csrf_origin.h>

using csrf_origin::same_origin_as_host;

TEST(CsrfOrigin, SameOriginLanAddress) {
  EXPECT_TRUE(same_origin_as_host("https://10.0.0.5:47990", "10.0.0.5:47990"));
  EXPECT_TRUE(same_origin_as_host("https://10.0.0.5:47990/config", "10.0.0.5:47990"));  // Referer 帶路徑
  EXPECT_TRUE(same_origin_as_host("HTTPS://MyHost.lan:47990", "myhost.lan:47990"));  // 大小寫不計
  EXPECT_TRUE(same_origin_as_host("https://[fe80::1]:47990/", "[fe80::1]:47990"));
  EXPECT_TRUE(same_origin_as_host("https://10.0.0.5:47990?x=1", " 10.0.0.5:47990 "));
}

TEST(CsrfOrigin, CrossSiteRejected) {
  EXPECT_FALSE(same_origin_as_host("https://evil.example", "10.0.0.5:47990"));
  EXPECT_FALSE(same_origin_as_host("https://10.0.0.5:47991", "10.0.0.5:47990"));  // 埠不同
  EXPECT_FALSE(same_origin_as_host("https://10.0.0.5", "10.0.0.5:47990"));
  EXPECT_FALSE(same_origin_as_host("http://10.0.0.5:47990", "10.0.0.5:47990"));  // 只認 https
  EXPECT_FALSE(same_origin_as_host("https://10.0.0.5:47990.evil.example", "10.0.0.5:47990"));
  EXPECT_FALSE(same_origin_as_host("https://user@10.0.0.5:47990", "10.0.0.5:47990"));
}

TEST(CsrfOrigin, MalformedRejected) {
  EXPECT_FALSE(same_origin_as_host("null", "10.0.0.5:47990"));
  EXPECT_FALSE(same_origin_as_host("", "10.0.0.5:47990"));
  EXPECT_FALSE(same_origin_as_host("https://", "10.0.0.5:47990"));
  EXPECT_FALSE(same_origin_as_host("https://10.0.0.5:47990", ""));
  EXPECT_FALSE(same_origin_as_host("https:///path", "10.0.0.5:47990"));
  EXPECT_FALSE(same_origin_as_host("https://10.0.0.5 :47990", "10.0.0.5 :47990"));
}
