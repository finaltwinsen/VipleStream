/**
 * @file src/platform/linux/portal_buffer.h
 * @brief PipeWire 擷取（portal、KWin 虛擬螢幕）的緩衝：能不能留著不還、一個緩衝裡有多少讀得到。純邏輯，只用標準函式庫。
 *
 * 影像走系統記憶體時（合成器跑在別家的顯示卡上、或用軟體編碼），原本每到一張就整張複製出來、還給 PipeWire，取用時再整張
 * 複製一次。串流幀率是螢幕更新率的三分之一時，沒被取用的那兩張也複製，每送出一張要複製 4 次（1440p 約 5.8 毫秒）。
 * 緩衝留到下一張到達才還，取用時直接從它複製，就只剩 1 次（約 1.4 毫秒）；DMA-BUF 一直是這樣做。
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace portal_buffer {
  /**
   * 整組至少這麼多個緩衝才留著一個。合成器畫下一張時我們留著一個、排隊中的可能再占一個，只有兩個的話它送出一張之後常常
   * 沒有緩衝可以畫，就掉一張。KWin 預設 3 個（2～4）、GNOME 16 個；wlroots 的 portal 只要兩個。
   */
  constexpr std::uint32_t k_min_pool_to_hold = 3;

  constexpr bool may_hold(std::uint32_t pool_buffers) {
    return pool_buffers >= k_min_pool_to_hold;
  }

  struct range_t {
    std::size_t offset = 0;
    std::size_t size = 0;  ///< 0＝沒有東西可以讀
  };

  /// chunk 說的位置與大小要整段在對映裡，不然這張不能用：只複製得到一部分的話，後面照整張的大小讀會讀過頭。
  /// chunk 跟合成器共用記憶體，三個值各讀一次傳進來，檢查與複製才會是同一組
  constexpr range_t readable(std::uint32_t offset, std::uint32_t size, std::uint32_t maxsize) {
    if (offset > maxsize || size > maxsize - offset) {
      return {};
    }
    return {offset, size};
  }
}  // namespace portal_buffer
