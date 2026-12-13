/**
 * @file src/relay_tunnel_rate.h
 * @brief §REVIEW-1214 RELAY-WS-RATE：host 自己經 relay 的 WebSocket 送串流時的碼率上限（純計算，不碰 session）。
 *
 * 為什麼要有：經 relay 串流時有兩種載體——relay 的 UDP（多一跳的 UDP），或包在 relay 的 WebSocket（TCP／TLS）裡。
 * WebSocket 撐不住高碼率：TCP 一塞就整段排隊，relay 那邊超過 128 KB 寫入緩衝就整幀丟，畫面停住。
 * client 只有在「自己」走 WebSocket 時才在 SDP 把碼率壓到 1500 kbps（moonlight-qt 的 relaystreamplan.h），
 * host 走 WebSocket（udp_tunnel_mode=ws，或 UDP 送失敗中途退回 WebSocket）時 client 不知道，照原本的碼率送，
 * host 也不壓——host→relay 那段 WebSocket 就塞爆。
 *
 * 規則：
 *   - host 的載體是 WebSocket 時，這一輪 ABR 的上限是 k_ws_cap_kbps（和 client 的上限同一個值）；
 *   - 目前的碼率比上限高就直接壓到上限（沒開自動碼率的場次也要壓：WebSocket 撐不住使用者指定的固定碼率）；
 *   - 每一輪都檢查（隧道是場次開始後才非同步建好、UDP 也可能中途退回 WebSocket），不做成只觸發一次；
 *   - 載體是 UDP 或還沒有隧道時一律不動。TunnelSession 退回 WebSocket 之後不會再換回 UDP，所以不需要還原。
 */
#pragma once

#include <algorithm>

namespace relay_tunnel_rate {

  constexpr int k_ws_cap_kbps = 1500;  ///< 與 client 的 RelayStreamPlan::kWsTunnelBitrateCapKbps 一致

  /// 這一輪 ABR 用的上限：載體是 WebSocket 時封頂，其他情況原樣傳回
  inline int cap_kbps(bool ws_carrier, int max_kbps) {
    if (!ws_carrier || max_kbps <= 0) {
      return max_kbps;
    }
    return std::min(max_kbps, k_ws_cap_kbps);
  }

  /// 現在要不要把碼率壓下來：要的話回傳目標碼率，不用回傳 0。
  /// applied_kbps＝目前套用的碼率（≤0 表示還沒調整過、編碼器跑的是 configured_kbps）
  inline int lower_to_kbps(bool ws_carrier, int applied_kbps, int configured_kbps) {
    if (!ws_carrier || configured_kbps <= 0) {
      return 0;
    }
    const int applied = applied_kbps > 0 ? applied_kbps : configured_kbps;
    const int to = cap_kbps(true, configured_kbps);
    return applied > to ? to : 0;
  }

}  // namespace relay_tunnel_rate
