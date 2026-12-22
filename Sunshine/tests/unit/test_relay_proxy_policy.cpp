/**
 * @file tests/unit/test_relay_proxy_policy.cpp
 * @brief §T59：relay 代理端點逾時與背景執行規則（src/relay_proxy_policy.h，純邏輯）。
 */
#include "../tests_common.h"

#include <src/relay_proxy_policy.h>

#include <string_view>

namespace {
  namespace rp = relay_proxy;
}  // namespace

TEST(RelayProxyPolicy, CancelGetsLongTimeoutAndRunsInBackground) {
  EXPECT_TRUE(rp::allowed("/cancel"));
  EXPECT_TRUE(rp::allowed("/cancel?uniqueid=0123456789ABCDEF"));
  EXPECT_TRUE(rp::needs_background("/cancel"));
  EXPECT_EQ(rp::timeout_ms("/cancel"), rp::kSlowTimeoutMs);
  EXPECT_GE(rp::kSlowTimeoutMs, 30000);
}

TEST(RelayProxyPolicy, LaunchAndResumeUseTheSameBackgroundPath) {
  for (const char *p : {"/launch", "/resume", "/launch?appid=1&mode=1920x1080x60", "/resume?rikey=abc"}) {
    EXPECT_TRUE(rp::allowed(p)) << p;
    EXPECT_TRUE(rp::needs_background(p)) << p;
    EXPECT_EQ(rp::timeout_ms(p), rp::kSlowTimeoutMs) << p;
  }
}

TEST(RelayProxyPolicy, FastRequestsStaySynchronous) {
  for (const char *p : {"/serverinfo", "/serverinfo?uniqueid=0123456789ABCDEF", "/applist", "/applist?uniqueid=x"}) {
    EXPECT_TRUE(rp::allowed(p)) << p;
    EXPECT_FALSE(rp::needs_background(p)) << p;
    EXPECT_EQ(rp::timeout_ms(p), rp::kFastTimeoutMs) << p;
  }
}

TEST(RelayProxyPolicy, EndpointIsTakenFromPathOnly) {
  // 查詢字串裡出現 /launch 不可以把 /serverinfo 當成慢端點
  EXPECT_EQ(rp::classify_path("/serverinfo?x=/launch"), rp::endpoint_e::server_info);
  EXPECT_FALSE(rp::needs_background("/serverinfo?x=/cancel"));
  EXPECT_EQ(rp::classify_path("/cancel?next=/launch"), rp::endpoint_e::cancel);
  EXPECT_TRUE(rp::needs_background("/cancel?next=/launch"));
  EXPECT_EQ(rp::classify_path("/serverinfo/"), rp::endpoint_e::other);
  EXPECT_EQ(rp::classify_path("/launchx"), rp::endpoint_e::other);
  EXPECT_FALSE(rp::allowed("/launchx"));
  EXPECT_FALSE(rp::allowed("/"));
}
