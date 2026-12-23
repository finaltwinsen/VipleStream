// SPDX-License-Identifier: GPL-3.0-only
// 每幀統計的樣本陣列只留最近一段（純函式，單元測試直接引入）。
#pragma once

#include <cstddef>
#include <vector>

namespace viple_dual_stats {

  /// 陣列最多這麼多筆；滿了砍掉較舊的一半，所以留著的是最近 1024～2048 筆（90 Hz 約 11～23 秒）。
  inline constexpr std::size_t kMaxRecent = 2048;

  /**
   * §REVIEW-1224 P9-8：每幀都加一筆的統計一律經過這裡，不可直接 push_back。
   * 這些陣列原本整場都留著：每小時約 30～40 MB，關裝置時還要在鎖裡逐一複製、排序，玩越久關得越慢。
   */
  inline void keep_recent(std::vector<double> &v, double x) {
    if (v.size() >= kMaxRecent) {
      v.erase(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(kMaxRecent / 2));
    }
    v.push_back(x);
  }

}  // namespace viple_dual_stats
