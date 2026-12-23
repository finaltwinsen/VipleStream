/**
 * @file src/config_keep.h
 * @brief §REVIEW-1223 R3-L1：網頁存設定時，使用者沒動過的鍵保留設定檔裡現在的值（純函式，可獨立測試）。
 *
 * 設定頁送出的是載入時抄下來的整份內容。有兩個鍵在別的頁面也能改、改了立刻生效：browser_stream（PIN 頁）與 log_upload
 * （疑難排解頁）。設定頁開著的期間別頁改過，再按設定頁的儲存就會把舊值寫回去，下次啟動才發現。
 * 沒動過由網頁自己講（X-Viple-Keep 標頭），server 不從內容猜：直接呼叫 API 的人可能靠「沒送＝回到預設值」。
 */
#pragma once

#include <algorithm>
#include <array>
#include <string_view>
#include <vector>

namespace config_keep {
  inline constexpr const char *k_header = "X-Viple-Keep";

  /// 只有這幾個鍵可以要求保留
  inline constexpr std::array<std::string_view, 2> k_keys {"browser_stream", "log_upload"};

  /// 標頭（逗號分隔）裡認得的鍵，不重複；不認得的忽略
  inline std::vector<std::string_view> parse(std::string_view header) {
    std::vector<std::string_view> out;
    while (!header.empty()) {
      const auto comma = header.find(',');
      auto item = header.substr(0, comma);
      header = comma == std::string_view::npos ? std::string_view {} : header.substr(comma + 1);
      const auto b = item.find_first_not_of(" \t");
      if (b == std::string_view::npos) {
        continue;
      }
      item = item.substr(b, item.find_last_not_of(" \t") - b + 1);
      const auto known = std::find(k_keys.begin(), k_keys.end(), item);
      if (known != k_keys.end() && std::find(out.begin(), out.end(), *known) == out.end()) {
        out.push_back(*known);  // 指向常數，不指向標頭
      }
    }
    return out;
  }
}  // namespace config_keep
