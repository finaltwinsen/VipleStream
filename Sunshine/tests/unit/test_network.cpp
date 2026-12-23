/**
 * @file tests/unit/test_network.cpp
 * @brief Test src/network.*
 */
#include "../tests_common.h"

#include <src/network.h>

struct MdnsInstanceNameTest: testing::TestWithParam<std::tuple<std::string, std::string>> {};

TEST_P(MdnsInstanceNameTest, Run) {
  auto [input, expected] = GetParam();
  ASSERT_EQ(net::mdns_instance_name(input), expected);
}

INSTANTIATE_TEST_SUITE_P(
  MdnsInstanceNameTests,
  MdnsInstanceNameTest,
  testing::Values(
    std::make_tuple("shortname-123", "shortname-123"),
    std::make_tuple("space 123", "space-123"),
    std::make_tuple("hostname.domain.test", "hostname"),
    // §REVIEW-1213 U091#3：fallback 是 VipleStream（整理不出名稱時加雜湊後綴），UTF-8 名稱照 RFC 6763 保留
    std::make_tuple("", "VipleStream"),
    std::make_tuple("😁", "😁"),
    std::make_tuple("遊戲電腦", "遊戲電腦"),
    std::make_tuple(std::string(128, 'a'), std::string(63, 'a'))
  )
);

/**
 * @brief Test fixture for bind_address tests with setup/teardown
 */
class BindAddressTest: public ::testing::Test {
protected:
  std::string original_bind_address;

  void SetUp() override {
    // Save the original bind_address config
    original_bind_address = config::sunshine.bind_address;
  }

  void TearDown() override {
    // Restore the original bind_address config
    config::sunshine.bind_address = original_bind_address;
  }
};

/**
 * @brief Test that get_bind_address returns wildcard when bind_address is not configured
 */
TEST_F(BindAddressTest, DefaultBehaviorIPv4) {
  // Clear bind_address to test the default behavior
  config::sunshine.bind_address = "";

  const auto bind_addr = net::get_bind_address(net::af_e::IPV4);
  ASSERT_EQ(bind_addr, "0.0.0.0");
}

/**
 * @brief Test that get_bind_address returns wildcard when bind_address is not configured (IPv6)
 */
TEST_F(BindAddressTest, DefaultBehaviorIPv6) {
  // Clear bind_address to test the default behavior
  config::sunshine.bind_address = "";

  const auto bind_addr = net::get_bind_address(net::af_e::BOTH);
  ASSERT_EQ(bind_addr, "::");
}

/**
 * @brief Test that get_bind_address returns configured IPv4 address
 */
TEST_F(BindAddressTest, ConfiguredIPv4Address) {
  // Set a specific IPv4 address
  config::sunshine.bind_address = "192.168.1.100";

  const auto bind_addr = net::get_bind_address(net::af_e::IPV4);
  ASSERT_EQ(bind_addr, "192.168.1.100");
}

/**
 * @brief Test that get_bind_address returns configured IPv6 address
 */
TEST_F(BindAddressTest, ConfiguredIPv6Address) {
  // Set a specific IPv6 address
  config::sunshine.bind_address = "::1";

  const auto bind_addr = net::get_bind_address(net::af_e::BOTH);
  ASSERT_EQ(bind_addr, "::1");
}

/**
 * @brief Test that get_bind_address returns configured address regardless of address family
 */
TEST_F(BindAddressTest, ConfiguredAddressOverridesFamily) {
  // Set a specific IPv6 address but request IPv4 family
  // The configured address should still be returned
  config::sunshine.bind_address = "2001:db8::1";

  const auto bind_addr = net::get_bind_address(net::af_e::IPV4);
  ASSERT_EQ(bind_addr, "2001:db8::1");
}

/**
 * @brief Test with loopback addresses
 */
TEST_F(BindAddressTest, LoopbackAddresses) {
  // Test IPv4 loopback
  config::sunshine.bind_address = "127.0.0.1";
  const auto bind_addr_v4 = net::get_bind_address(net::af_e::IPV4);
  ASSERT_EQ(bind_addr_v4, "127.0.0.1");

  // Test IPv6 loopback
  config::sunshine.bind_address = "::1";
  const auto bind_addr_v6 = net::get_bind_address(net::af_e::BOTH);
  ASSERT_EQ(bind_addr_v6, "::1");
}

/**
 * @brief Test with link-local addresses
 */
TEST_F(BindAddressTest, LinkLocalAddresses) {
  // Test IPv4 link-local
  config::sunshine.bind_address = "169.254.1.1";
  const auto bind_addr_v4 = net::get_bind_address(net::af_e::IPV4);
  ASSERT_EQ(bind_addr_v4, "169.254.1.1");

  // Test IPv6 link-local
  config::sunshine.bind_address = "fe80::1";
  const auto bind_addr_v6 = net::get_bind_address(net::af_e::BOTH);
  ASSERT_EQ(bind_addr_v6, "fe80::1");
}

/**
 * @brief §REVIEW-1223 U1：指定 IPv4 的 bind_address 時，address_family=both 也要用 IPv4 的 socket
 */
TEST_F(BindAddressTest, EffectiveAddressFamily) {
  config::sunshine.bind_address = "";
  ASSERT_EQ(net::get_effective_address_family(net::af_e::BOTH), net::af_e::BOTH);
  ASSERT_EQ(net::get_effective_address_family(net::af_e::IPV4), net::af_e::IPV4);

  config::sunshine.bind_address = "127.0.0.1";
  ASSERT_EQ(net::get_effective_address_family(net::af_e::BOTH), net::af_e::IPV4);

  config::sunshine.bind_address = "::1";
  ASSERT_EQ(net::get_effective_address_family(net::af_e::BOTH), net::af_e::BOTH);
}

/**
 * @brief §REVIEW-1223 U1：開網頁介面用的主機名稱
 */
TEST_F(BindAddressTest, BindAddressUrlHost) {
  config::sunshine.bind_address = "";
  ASSERT_EQ(net::get_bind_address_url_host(), "localhost");
  config::sunshine.bind_address = "0.0.0.0";
  ASSERT_EQ(net::get_bind_address_url_host(), "localhost");
  config::sunshine.bind_address = "127.0.0.1";
  ASSERT_EQ(net::get_bind_address_url_host(), "127.0.0.1");
  config::sunshine.bind_address = "::1";
  ASSERT_EQ(net::get_bind_address_url_host(), "[::1]");
}

/**
 * @brief §REVIEW-1223 U1（上游 Sunshine 127b4948）：奇數個十六進位數字，最高位不可以不見
 */
TEST(HexTest, OddDigitCount) {
  ASSERT_EQ(util::from_hex<std::uint32_t>("ABC"), 0xABCu);
  ASSERT_EQ(util::from_hex<std::uint32_t>("0ABC"), 0xABCu);
  ASSERT_EQ(util::from_hex<std::uint32_t>(""), 0u);
  ASSERT_EQ(util::from_hex<std::uint32_t>("123456789"), 0x23456789u);
}

/**
 * @brief Test that af_to_any_address_string still works correctly
 */
TEST_F(BindAddressTest, WildcardAddressFunction) {
  ASSERT_EQ(net::af_to_any_address_string(net::af_e::IPV4), "0.0.0.0");
  ASSERT_EQ(net::af_to_any_address_string(net::af_e::BOTH), "::");
}
