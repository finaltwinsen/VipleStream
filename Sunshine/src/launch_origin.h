/**
 * @file src/launch_origin.h
 * @brief 等待中的場次是誰開的：RTSP 連線的來源要和發出 /launch、/resume 的那一端對得上（純函式，單元測試
 *        tests/unit/test_launch_origin.cpp）。
 */
#pragma once

#include <boost/asio/ip/address.hpp>

namespace launch_origin {
  struct endpoint_t {
    boost::asio::ip::address address;  ///< 正規化過的（IPv4-mapped 換回 IPv4）
    bool lan = false;  ///< 迴環或私有位址（net::from_address 不是 WAN）；只給 log 寫類別用
  };

  enum class verdict_e {
    unknown,  ///< 沒記到開場的位址：照舊接受
    local,  ///< 從本機連進來：中繼隧道與瀏覽器閘道，它們各自有自己的身分檢查
    same,  ///< 同一個位址
    keyed,  ///< 位址不同，但 RTSP 有加密：能解開的就是開場的那一端
    refuse,  ///< 不是開場的那一端
  };

  constexpr bool accepted(verdict_e v) {
    return v != verdict_e::refuse;
  }

  constexpr const char *name(verdict_e v) {
    switch (v) {
      case verdict_e::unknown:
        return "unknown";
      case verdict_e::local:
        return "local";
      case verdict_e::same:
        return "same";
      case verdict_e::keyed:
        return "keyed";
      case verdict_e::refuse:
        return "refuse";
    }
    return "?";
  }

  /**
   * @brief 這一條 RTSP 連線能不能接上等待中的場次。
   *
   * 用戶端的 /launch 與 RTSP 連的是同一個主機位址，正常情況下主機看到的來源也相同。同一台裝置也可能從不同位址來：
   * 開場經本機的代理、主機名稱同時有 IPv4 與 IPv6、NAT 替每一條連線挑不同的出口，或開場途中從 VPN 換成區網、
   * 換了網卡。所以 RTSP 有加密（@p keyed，用開場時交出的金鑰）時不看位址，解得開就是開場的那一端，位址不同只記一行。
   * 沒有加密的場次除了位址沒有別的依據，一定要相同。
   */
  inline verdict_e check(const endpoint_t &opener, const endpoint_t &peer, bool keyed) {
    if (opener.address.is_unspecified()) {
      return verdict_e::unknown;
    }
    if (peer.address.is_loopback()) {
      return verdict_e::local;
    }
    if (peer.address == opener.address) {
      return verdict_e::same;
    }
    return keyed ? verdict_e::keyed : verdict_e::refuse;
  }
}  // namespace launch_origin
