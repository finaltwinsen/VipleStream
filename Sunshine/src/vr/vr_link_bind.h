/**
 * @file src/vr/vr_link_bind.h
 * @brief §ML-LINUX（2026-12-06）：多連線在 Linux 主機上的兩個判斷（純函式，單元測試直接 include）。
 *
 * 1. 平面場次的多連線（FLAT_ML）在哪些平台宣告、接受。原本只有 Windows；hub、打洞（§VR-LINK-PUNCH）、QoS 在 Linux
 *    都已跑過（VR 場次），所以 Linux 也宣告。macOS 沒跑過，照舊不宣告。/serverinfo 的位元與 /launch 的接受用同一個條件。
 * 2. server 端綁網卡。Linux 是 weak host：socket 只綁位址時，送出照路由表走——兩張網卡在同一個網段時，綁在第二張卡
 *    位址上的連線照樣從 metric 小的那張卡出去，「每張網卡一條路」只剩一半。非主連線的 socket 設 SO_BINDTODEVICE
 *    綁到擁有那個位址的介面。只在「那個位址的介面和另一張非 VPN 介面同網段」時才綁：不同網段本來就照網段走，
 *    沒有綁的必要。主連線不綁（和 client 端 VrMultiLink.c 一致）。
 *    arp_ignore = 0 而且沒開 arp_filter 時不綁：那種機器上別張卡也會回應這個位址的 ARP（ARP flux），client 送來的封包
 *    可能從另一張卡進來，綁了介面的 socket 收不到，連線反而永遠不確認。
 */
#pragma once

// standard includes
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace vr::multilink {

  /// 這個平台有沒有平面多連線（hub 跑過、client 要求時會接受）。macOS 沒跑過。
#if defined(_WIN32) || defined(__linux__)
  constexpr bool flat_ml_platform_supported = true;
#else
  constexpr bool flat_ml_platform_supported = false;
#endif

  /**
   * @brief /serverinfo 要不要宣告 VIPLE_VR_SERVER_CAP_FLAT_ML。
   * @param platform_supported 呼叫端傳 flat_ml_platform_supported。
   * @param multilink_disabled 設定鍵 vr_multilink = disabled。
   */
  constexpr bool flat_ml_advertise(bool platform_supported, bool multilink_disabled) {
    return platform_supported && !multilink_disabled;
  }

  /**
   * @brief /launch、/resume 要不要接受 client 的 flatMl=1。帶 vr=1 的請求不理（VR 有自己的協商）。
   */
  constexpr bool flat_ml_accept(bool platform_supported, bool multilink_disabled, bool client_asked, bool vr_request) {
    return flat_ml_advertise(platform_supported, multilink_disabled) && client_asked && !vr_request;
  }

  /// 一張介面的一個 IPv4 位址（位址與遮罩都是主機位元組序）
  struct iface_v4_t {
    std::string name;
    uint32_t addr = 0;
    uint32_t mask = 0;
  };

  /// 和 platform/linux/misc.cpp 的 enum_net_interfaces 同一套分類：tun／tap／wg／tailscale 開頭的是 VPN
  inline bool iface_name_is_vpn(std::string_view name) {
    for (std::string_view p : {std::string_view {"tun"}, std::string_view {"tap"}, std::string_view {"wg"}, std::string_view {"tailscale"}}) {
      if (name.substr(0, p.size()) == p) {
        return true;
      }
    }
    return false;
  }

  enum class bind_reason_e {
    bind,  ///< 要綁：ifname 是擁有 server 位址的介面
    primary,  ///< 主連線不綁
    not_local,  ///< 這個位址不在任何介面上（bind 本身會失敗，這裡不管）
    vpn,  ///< 位址在 VPN 介面上：交給 VPN 自己的路由
    single_subnet,  ///< 沒有另一張非 VPN 介面和它同網段：照路由走本來就對
  };

  struct bind_decision_t {
    bind_reason_e reason = bind_reason_e::not_local;
    std::string ifname;  ///< 擁有 server 位址的介面（找得到時都會填，不只 bind）
  };

  /// 兩個網段重疊（用比較寬的那個遮罩比）
  constexpr bool same_subnet(uint32_t a, uint32_t a_mask, uint32_t b, uint32_t b_mask) {
    const uint32_t m = a_mask & b_mask;
    return (a & m) == (b & m);
  }

  /**
   * @brief 一條連線的 socket 要不要綁到介面。
   * @param ifs 本機所有已啟用、非 loopback 介面的 IPv4 位址（同一張介面可以有好幾筆）。
   * @param server_addr client 配給這條連線的 server 位址（主機位元組序）。
   * @param primary 這條是不是主連線（session 位址那條）。
   */
  inline bind_decision_t pick_bind_device(const std::vector<iface_v4_t> &ifs, uint32_t server_addr, bool primary) {
    bind_decision_t d;
    const iface_v4_t *own = nullptr;
    for (const auto &i : ifs) {
      if (i.addr == server_addr) {
        own = &i;
        break;
      }
    }
    if (!own) {
      d.reason = bind_reason_e::not_local;
      return d;
    }
    d.ifname = own->name;
    if (primary) {
      d.reason = bind_reason_e::primary;
      return d;
    }
    if (iface_name_is_vpn(own->name)) {
      d.reason = bind_reason_e::vpn;
      return d;
    }
    for (const auto &i : ifs) {
      if (i.name == own->name || iface_name_is_vpn(i.name)) {
        continue;
      }
      if (same_subnet(own->addr, own->mask, i.addr, i.mask)) {
        d.reason = bind_reason_e::bind;
        return d;
      }
    }
    d.reason = bind_reason_e::single_subnet;
    return d;
  }

  /// net.ipv4.conf.{all,<dev>}.rp_filter 的有效值：兩者取大（kernel 的規則）。讀不到的傳 -1
  constexpr int sysctl_effective_max(int all, int dev) {
    return all > dev ? all : dev;
  }

  /// rp_filter 有效值 1＝嚴格：從非主路由介面進來的封包（第二條連線的 PING）會被 kernel 丟掉
  constexpr bool rp_filter_strict(int effective) {
    return effective == 1;
  }

  /**
   * @brief ARP 設定允不允許綁介面。arp_ignore 有效值 ≥ 1（只回應目的位址在收到 ARP 的那張卡上）或 arp_filter 開著
   *        （all 或 dev 任一為 1）時，client 送到這個位址的封包會從擁有它的介面進來。讀不到（-1）當成不允許。
   */
  constexpr bool arp_allows_bind(int arp_ignore_effective, int arp_filter_all, int arp_filter_dev) {
    return arp_ignore_effective >= 1 || arp_filter_all == 1 || arp_filter_dev == 1;
  }

  constexpr const char *bind_reason_name(bind_reason_e r) {
    switch (r) {
      case bind_reason_e::bind:
        return "bind";
      case bind_reason_e::primary:
        return "primary";
      case bind_reason_e::not_local:
        return "not_local";
      case bind_reason_e::vpn:
        return "vpn";
      case bind_reason_e::single_subnet:
        return "single_subnet";
    }
    return "?";
  }
}  // namespace vr::multilink
