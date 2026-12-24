/**
 * @file src/opening_pace.h
 * @brief §PACE-2D 開場：還沒有路徑資訊時，第一張影像分散送出的上限與速度（純邏輯）。
 *
 * 只依賴標準函式庫，單元測試直接 include（tests/unit/test_opening_pace.cpp）。
 *
 * 開場第一張通常是很大的 IDR；在全新的 QUIC／VPN 路徑上，一次全部排進送出佇列會讓
 * picoquic 在起始壅塞視窗放行第一批後，等 ACK 一到就把剩下的封包整批推出。VPN 的
 * 介面佇列接不住這個突發，後段整段消失，client 的 jitter buffer 只好跳過缺口，整張
 * 救不回來。這裡只決定「開場第一張要花最多 60 ms 送完」的節奏；一般幀仍走原本的
 * 線速或 §PACE-2D，區網（非遠端）完全不分散，不增加開場延遲。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace opening_pace {
  constexpr int64_t k_max_spread_us = 60000;  ///< 開場第一張最多攤在 60 ms 內送完
  constexpr int64_t k_packet_gap_us = 1000;  ///< 不到 60 個封包時維持約 1 個／ms

  /// 這一張要分散多久（微秒）。packets <= 1 不需要分散。
  constexpr int64_t spread_us(int packets) {
    if (packets <= 1) {
      return 0;
    }
    const int64_t us = (int64_t) packets * k_packet_gap_us;
    return us < k_max_spread_us ? us : k_max_spread_us;
  }

  /// 只有開場第一張、遠端（VPN／WAN）、且還不知道這條路徑收得到影像時才分散；區網不減速。
  constexpr bool should_spread(bool first_frame, bool remote_peer, bool path_known, int packets) {
    return first_frame && remote_peer && !path_known && packets > 1;
  }

  /// 分散 spread 微秒時每 1 ms 送幾個封包。上限是原本的線速 line_rate。
  constexpr std::size_t packets_per_ms(int packets, int64_t spread, std::size_t line_rate) {
    if (packets <= 0 || spread <= 0) {
      return line_rate;
    }
    const auto rate = (std::size_t) (((int64_t) packets * 1000 + spread - 1) / spread);
    return std::min(std::max<std::size_t>(rate, 1), line_rate);
  }

  /// 以 rate 個／ms 送完 packets 個封包大約要幾毫秒（含第一包，向上取整）。
  constexpr int64_t duration_ms(int packets, std::size_t rate) {
    if (packets <= 0 || rate == 0) {
      return 0;
    }
    return ((int64_t) packets + (int64_t) rate - 1) / (int64_t) rate;
  }
}  // namespace opening_pace
