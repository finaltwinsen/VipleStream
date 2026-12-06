/**
 * @file tests/unit/test_vr_link_bind.cpp
 * @brief §ML-LINUX：平面多連線的宣告／接受條件、Linux 主機綁網卡的判斷（vr/vr_link_bind.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_link_bind.h>

namespace ml = vr::multilink;

namespace {
  constexpr uint32_t ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | d;
  }

  constexpr uint32_t k24 = 0xFFFFFF00u;
  constexpr uint32_t k16 = 0xFFFF0000u;

  // 雙網卡 Linux 主機的典型形狀：有線與 Wi-Fi 同在 192.168.1.0/24，另有 Tailscale 與 docker
  std::vector<ml::iface_v4_t> cachy() {
    return {
      {"eno1", ip(192, 168, 1, 211), k24},
      {"wlan0", ip(192, 168, 1, 129), k24},
      {"tailscale0", ip(100, 64, 0, 5), 0xFFFFFFFFu},
      {"docker0", ip(172, 17, 0, 1), k16},
    };
  }
}  // namespace

// ── 平面多連線的宣告與接受 ──────────────────────────────────────────

TEST(FlatMlPolicy, AdvertiseFollowsPlatformAndSwitch) {
  EXPECT_TRUE(ml::flat_ml_advertise(true, false));
  EXPECT_FALSE(ml::flat_ml_advertise(true, true));  // vr_multilink = disabled
  EXPECT_FALSE(ml::flat_ml_advertise(false, false));  // macOS
}

TEST(FlatMlPolicy, AcceptNeedsClientAskAndNoVr) {
  EXPECT_TRUE(ml::flat_ml_accept(true, false, true, false));
  EXPECT_FALSE(ml::flat_ml_accept(true, false, false, false));  // 舊 client 沒送 flatMl
  EXPECT_FALSE(ml::flat_ml_accept(true, false, true, true));  // VR 請求有自己的協商
  EXPECT_FALSE(ml::flat_ml_accept(true, true, true, false));  // 設定關
  EXPECT_FALSE(ml::flat_ml_accept(false, false, true, false));  // 平台不支援
}

TEST(FlatMlPolicy, WindowsAndLinuxSupported) {
#if defined(_WIN32) || defined(__linux__)
  EXPECT_TRUE(ml::flat_ml_platform_supported);
#else
  EXPECT_FALSE(ml::flat_ml_platform_supported);
#endif
}

// Windows 的行為不可變：舊條件是「flatMl=1 且不是 vr=1 且 vr_multilink != disabled」，逐一窮舉比對
TEST(FlatMlPolicy, MatchesTheOldWindowsCondition) {
  for (int m = 0; m < 8; ++m) {
    const bool disabled = m & 1, asked = m & 2, vr = m & 4;
    const bool old_accept = asked && !vr && !disabled;
    EXPECT_EQ(ml::flat_ml_accept(true, disabled, asked, vr), old_accept) << m;
    EXPECT_EQ(ml::flat_ml_advertise(true, disabled), !disabled) << m;
  }
}

// ── 綁網卡 ─────────────────────────────────────────────────────────

TEST(LinkBind, SecondCardOnSameSubnetIsBound) {
  const auto d = ml::pick_bind_device(cachy(), ip(192, 168, 1, 129), false);
  EXPECT_EQ(d.reason, ml::bind_reason_e::bind);
  EXPECT_EQ(d.ifname, "wlan0");
}

TEST(LinkBind, WiredAddressOfANonPrimaryLinkIsAlsoBound) {
  // client 的 Wi-Fi 那條配到 server 的有線位址（同網段第一個）：綁 eno1，和路由表的選擇一樣，沒有壞處
  const auto d = ml::pick_bind_device(cachy(), ip(192, 168, 1, 211), false);
  EXPECT_EQ(d.reason, ml::bind_reason_e::bind);
  EXPECT_EQ(d.ifname, "eno1");
}

TEST(LinkBind, PrimaryIsNeverBound) {
  const auto d = ml::pick_bind_device(cachy(), ip(192, 168, 1, 129), true);
  EXPECT_EQ(d.reason, ml::bind_reason_e::primary);
  EXPECT_EQ(d.ifname, "wlan0");
}

TEST(LinkBind, VpnAddressIsLeftToTheVpn) {
  const auto d = ml::pick_bind_device(cachy(), ip(100, 64, 0, 5), false);
  EXPECT_EQ(d.reason, ml::bind_reason_e::vpn);
}

TEST(LinkBind, SingleCardPerSubnetIsNotBound) {
  // 有線與 Wi-Fi 在不同網段（例如 Wi-Fi 接頭盔熱點）：照網段走本來就對
  std::vector<ml::iface_v4_t> ifs = {
    {"eno1", ip(192, 168, 1, 211), k24},
    {"wlan0", ip(10, 42, 0, 7), k24},
  };
  EXPECT_EQ(ml::pick_bind_device(ifs, ip(10, 42, 0, 7), false).reason, ml::bind_reason_e::single_subnet);
  EXPECT_EQ(ml::pick_bind_device(ifs, ip(192, 168, 1, 211), false).reason, ml::bind_reason_e::single_subnet);
}

TEST(LinkBind, VpnOnTheSameSubnetDoesNotCount) {
  std::vector<ml::iface_v4_t> ifs = {
    {"eno1", ip(192, 168, 1, 211), k24},
    {"wg0", ip(192, 168, 1, 250), k24},
  };
  EXPECT_EQ(ml::pick_bind_device(ifs, ip(192, 168, 1, 211), false).reason, ml::bind_reason_e::single_subnet);
}

TEST(LinkBind, SecondAddressOnTheSameCardDoesNotCount) {
  std::vector<ml::iface_v4_t> ifs = {
    {"eno1", ip(192, 168, 1, 211), k24},
    {"eno1", ip(192, 168, 1, 212), k24},
  };
  EXPECT_EQ(ml::pick_bind_device(ifs, ip(192, 168, 1, 212), false).reason, ml::bind_reason_e::single_subnet);
}

TEST(LinkBind, OverlappingPrefixesCountAsSameSubnet) {
  std::vector<ml::iface_v4_t> ifs = {
    {"eno1", ip(192, 168, 1, 211), k24},
    {"wlan0", ip(192, 168, 7, 3), k16},  // /16 蓋住 eno1 的 /24
  };
  EXPECT_EQ(ml::pick_bind_device(ifs, ip(192, 168, 7, 3), false).reason, ml::bind_reason_e::bind);
  EXPECT_EQ(ml::pick_bind_device(ifs, ip(192, 168, 1, 211), false).reason, ml::bind_reason_e::bind);
}

TEST(LinkBind, UnknownAddressIsNotLocal) {
  const auto d = ml::pick_bind_device(cachy(), ip(192, 168, 1, 99), false);
  EXPECT_EQ(d.reason, ml::bind_reason_e::not_local);
  EXPECT_TRUE(d.ifname.empty());
}

TEST(LinkBind, VpnNames) {
  EXPECT_TRUE(ml::iface_name_is_vpn("tailscale0"));
  EXPECT_TRUE(ml::iface_name_is_vpn("wg0"));
  EXPECT_TRUE(ml::iface_name_is_vpn("tun0"));
  EXPECT_TRUE(ml::iface_name_is_vpn("tap1"));
  EXPECT_FALSE(ml::iface_name_is_vpn("wlan0"));
  EXPECT_FALSE(ml::iface_name_is_vpn("eno1"));
  EXPECT_FALSE(ml::iface_name_is_vpn("w"));
}

TEST(LinkBind, Sysctls) {
  // rp_filter：all 與 dev 取大；1＝嚴格
  EXPECT_EQ(ml::sysctl_effective_max(1, 2), 2);  // 常見發行版：all=1、各介面 2 → 有效 2（寬鬆）
  EXPECT_FALSE(ml::rp_filter_strict(ml::sysctl_effective_max(1, 2)));
  EXPECT_TRUE(ml::rp_filter_strict(ml::sysctl_effective_max(1, 0)));
  EXPECT_TRUE(ml::rp_filter_strict(ml::sysctl_effective_max(0, 1)));
  EXPECT_FALSE(ml::rp_filter_strict(ml::sysctl_effective_max(0, 0)));
  EXPECT_EQ(ml::sysctl_effective_max(-1, -1), -1);  // 讀不到
  // ARP：arp_ignore ≥ 1 或 arp_filter 開著才綁；讀不到當成不允許
  EXPECT_TRUE(ml::arp_allows_bind(1, 0, 0));  // 常見設定
  EXPECT_TRUE(ml::arp_allows_bind(2, 0, 0));
  EXPECT_TRUE(ml::arp_allows_bind(0, 1, 0));
  EXPECT_TRUE(ml::arp_allows_bind(0, 0, 1));
  EXPECT_FALSE(ml::arp_allows_bind(0, 0, 0));  // 多數發行版的預設：ARP flux
  EXPECT_FALSE(ml::arp_allows_bind(-1, -1, -1));
}
