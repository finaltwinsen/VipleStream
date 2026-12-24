/**
 * @file src/datagram_retry.h
 * @brief §Q-DGRAM-RETRY：picoquic 拒收的 datagram 什麼時候放回待送佇列重排，什麼時候計數丟棄（純邏輯）。
 *
 * 只依賴標準函式庫，單元測試直接 include（tests/unit/test_datagram_retry.cpp）。
 *
 * 佇列滿或暫時失敗時直接丟掉，log 只在前 20 次出現，之後就看不出掉了幾個。影音
 * datagram 遲到一點還有價值：放回 pending 佇列最前面、保有原本順序，下一個 IO 迴圈
 * 再試；重試次數有限，真的送不出去才計入最終丟棄數，不會無限重排。
 */
#pragma once

namespace datagram_retry {
  constexpr unsigned int k_max_requeue = 4;  ///< 同一個 datagram 最多重排幾次

  /// is_stream＝可靠 stream #0（不可重排）；reinject＝多路重送的副本（重送會重複）；closing＝連線已關。
  constexpr bool should_requeue(bool is_stream, bool reinject, bool closing, unsigned int attempts) {
    return !is_stream && !reinject && !closing && attempts < k_max_requeue;
  }
}  // namespace datagram_retry
