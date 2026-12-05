/**
 * @file src/platform/windows/dup_retry.h
 * @brief 桌面複製（DuplicateOutput）失敗時的重試間隔（純函式，單元測試直接 include）。
 *
 * 遊戲切換顯示模式的瞬間 DuplicateOutput 會失敗一小段時間。原本是試 2 次、每次失敗睡 200 ms，
 * 模式其實幾十毫秒就切好，多出來的等待直接變成畫面空檔。改成前 4 次失敗各睡 50 ms、第 5 次睡 200 ms：
 * 最壞情況的總等待一樣是 400 ms（外層重建擷取的節奏不變），但模式一切好最慢 50 ms 就接上。
 */
#pragma once

namespace platf::dxgi::dup_retry {
  inline constexpr int k_fast_attempts = 4;  ///< 前幾次失敗用短間隔
  inline constexpr int k_fast_delay_ms = 50;
  inline constexpr int k_slow_delay_ms = 200;
  inline constexpr int k_attempts = k_fast_attempts + 1;
  /// 原本的總等待：2 次 × 200 ms。
  inline constexpr int k_total_delay_ms = 400;

  /// 第 attempt 次（從 0 起算）失敗之後要睡多久。
  constexpr int delay_ms(int attempt) {
    return attempt < k_fast_attempts ? k_fast_delay_ms : k_slow_delay_ms;
  }

  constexpr int total_delay_ms() {
    int sum = 0;
    for (int i = 0; i < k_attempts; ++i) {
      sum += delay_ms(i);
    }
    return sum;
  }

  static_assert(total_delay_ms() == k_total_delay_ms, "retry schedule must keep the original 400 ms worst case");
}  // namespace platf::dxgi::dup_retry
