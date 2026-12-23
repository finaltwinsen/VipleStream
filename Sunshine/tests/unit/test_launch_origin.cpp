/**
 * @file tests/unit/test_launch_origin.cpp
 * @brief 等待中的場次只接受開場那一端的 RTSP 連線（src/launch_origin.h）。位址都是文件用的範例。
 */
#include "../tests_common.h"

#include <src/launch_origin.h>

using launch_origin::endpoint_t;
using launch_origin::verdict_e;

namespace {
  endpoint_t lan(const char *a) {
    return {boost::asio::ip::make_address(a), true};
  }

  endpoint_t wan(const char *a) {
    return {boost::asio::ip::make_address(a), false};
  }
}  // namespace

// 一般用戶端（新舊都一樣）：/launch 與 RTSP 從同一個位址來
TEST(LaunchOriginTest, SameAddressIsAcceptedWithOrWithoutEncryption) {
  for (const bool keyed : {true, false}) {
    EXPECT_EQ(launch_origin::check(lan("192.0.2.10"), lan("192.0.2.10"), keyed), verdict_e::same);
    EXPECT_EQ(launch_origin::check(wan("203.0.113.5"), wan("203.0.113.5"), keyed), verdict_e::same);
    EXPECT_EQ(launch_origin::check(wan("2001:db8::5"), wan("2001:db8::5"), keyed), verdict_e::same);
  }
}

// 中繼（代理送 /launch、隧道送 RTSP）與瀏覽器閘道都從本機進來
TEST(LaunchOriginTest, RelayAndBrowserGatewayComeFromThisMachine) {
  for (const bool keyed : {true, false}) {
    EXPECT_EQ(launch_origin::check(lan("127.0.0.1"), lan("127.0.0.1"), keyed), verdict_e::local);
    EXPECT_EQ(launch_origin::check(lan("127.0.0.1"), lan("::1"), keyed), verdict_e::local);
    // 直接送 /launch、RTSP 走中繼隧道
    EXPECT_EQ(launch_origin::check(lan("192.168.1.10"), lan("127.0.0.1"), keyed), verdict_e::local);
  }
}

// 位址不同：有加密才接受（同一台也可能換了位址）
TEST(LaunchOriginTest, AnotherAddressNeedsTheSessionKey) {
  const struct {
    endpoint_t opener;
    endpoint_t peer;
  } cases[] = {
    {wan("203.0.113.5"), wan("203.0.113.77")},  // 電信業者的 NAT 每條連線換一個出口
    {lan("192.168.1.10"), wan("2001:db8::5")},  // 主機名稱同時有 IPv4 與 IPv6
    {wan("2001:db8::5"), wan("203.0.113.5")},
    {lan("127.0.0.1"), lan("192.168.1.10")},  // 開場經本機的代理
    {lan("100.64.0.9"), lan("192.168.1.10")},  // 開場途中從 VPN 換成區網
    {lan("192.168.1.10"), lan("192.168.1.11")},  // 換了網卡，或出口是一組私有位址的 NAT
    {lan("192.168.1.10"), wan("203.0.113.5")},
    {wan("203.0.113.5"), lan("192.168.1.10")},
    {wan("2001:db8::5"), wan("2001:db8::6")},  // IPv6 的臨時位址換了
  };
  for (const auto &c : cases) {
    EXPECT_EQ(launch_origin::check(c.opener, c.peer, true), verdict_e::keyed);
    EXPECT_EQ(launch_origin::check(c.opener, c.peer, false), verdict_e::refuse);
  }
}

TEST(LaunchOriginTest, UnknownOpenerKeepsTheOldBehaviour) {
  EXPECT_EQ(launch_origin::check({}, lan("192.168.1.10"), false), verdict_e::unknown);
  EXPECT_TRUE(launch_origin::accepted(verdict_e::unknown));
  EXPECT_FALSE(launch_origin::accepted(verdict_e::refuse));
}
