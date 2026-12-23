/**
 * @file src/task_waker.h
 * @brief TaskPool 的叫醒執行緒這一次睡多久、用哪一種睡法。純邏輯，只用標準函式庫。
 *
 * 延遲工作要準時（滑鼠左鍵放開、按鍵連發），所以到期前用平台的高精度計時器睡，每次最多 2 ms，好接住中途排進來、更早到期
 * 的工作。但 DS4 手把每 100 ms 重送一次狀態，整場都有一件延遲工作掛著，就變成每秒醒 470 次、約 0.5% 單核心，什麼都沒做。
 *
 * 排進新的延遲工作時本來就會通知條件變數，所以離到期還久時可以直接等它，不必輪流看；條件變數在 Windows 上會晚一到兩個
 * 15.6 ms 的系統刻度，因此提早 k_waker_margin 醒來，最後這一段才用高精度計時器。準時的程度不變。
 */
#pragma once

#include <algorithm>
#include <chrono>

namespace thread_pool_util {
  struct nap_t {
    bool interruptible = false;  ///< true＝等條件變數（排進新工作會立刻醒）；false＝高精度計時器，睡完為止
    std::chrono::steady_clock::duration length {};
  };

  constexpr std::chrono::milliseconds k_waker_step {2};
  constexpr std::chrono::milliseconds k_waker_margin {35};  ///< 要大於條件變數會晚的量：Windows 實測中位數 14 ms、最多 29 ms

  /// @param until_due 離最早的延遲工作到期還有多久（大於 0）
  constexpr nap_t next_nap(std::chrono::steady_clock::duration until_due) {
    if (until_due > k_waker_margin + k_waker_step) {
      return {true, until_due - k_waker_margin};
    }
    return {false, std::min<std::chrono::steady_clock::duration>(until_due, k_waker_step)};
  }
}  // namespace thread_pool_util
