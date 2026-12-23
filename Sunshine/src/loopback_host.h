/**
 * @file src/loopback_host.h
 * @brief §REVIEW-1223 R3-L2：請求的 Host 標頭是不是在講「這台機器自己」（純函式，可獨立測試）。
 *
 * 有些 HTTP 端點對本機的程式回比較完整的內容，除了來源位址再多檢查這一項。本機的工具用的都是 127.0.0.1、localhost 或 [::1]。
 */
#pragma once

#include "csrf_origin.h"

#include <string_view>

namespace loopback_host {
  /// host_header＝Host 標頭原文（可帶埠）。空的、格式不對的都不算
  inline bool matches(std::string_view host_header) {
    constexpr std::string_view blank = " \t";
    const auto b = host_header.find_first_not_of(blank);
    if (b == std::string_view::npos) {
      return false;
    }
    auto host = host_header.substr(b, host_header.find_last_not_of(blank) - b + 1);
    // 去掉埠：IPv6 寫在中括號裡，埠在後面
    std::string_view port;
    if (host.front() == '[') {
      const auto close = host.find(']');
      if (close == std::string_view::npos) {
        return false;
      }
      port = host.substr(close + 1);
      host = host.substr(0, close + 1);
    } else if (const auto colon = host.find(':'); colon != std::string_view::npos) {
      port = host.substr(colon);
      host = host.substr(0, colon);
    }
    if (!port.empty() && (port.front() != ':' || port.find_first_not_of("0123456789", 1) != std::string_view::npos)) {
      return false;
    }
    return host == "127.0.0.1" || host == "[::1]" || csrf_origin::iequals(host, "localhost");
  }
}  // namespace loopback_host
