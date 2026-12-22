/**
 * @file src/relay_proxy_policy.h
 * @brief §T59：relay 代理轉給本機 nvhttp 的端點分類、逾時與是否放背景執行（純邏輯）。
 *
 * 原本所有請求都在 relay 執行緒上同步做本機 HTTP，/cancel 逾時 5 秒就回 500：
 *   - /cancel 會等行程優雅結束（exit_timeout 預設 5 秒）與串流場次 join，VR 遊戲十幾秒很常見；
 *   - 等待期間同一條 relay 連線上的其他 client 請求（/serverinfo 等）全部沒有回應。
 * 所以 /launch、/resume、/cancel 改由背景執行緒做本機 HTTP 並等 30 秒，其餘維持同步 5 秒。
 * 單元測試在 tests/unit/test_relay_proxy_policy.cpp。
 */
#pragma once

#include <string_view>

namespace relay_proxy {

  constexpr int kFastTimeoutMs = 5000;
  constexpr int kSlowTimeoutMs = 30000;

  enum class endpoint_e {
    server_info,
    app_list,
    launch,
    resume,
    cancel,
    other,
  };

  inline std::string_view path_only(std::string_view path) {
    const auto q = path.find('?');
    return q == std::string_view::npos ? path : path.substr(0, q);
  }

  inline endpoint_e classify_path(std::string_view path) {
    const auto p = path_only(path);
    if (p == "/serverinfo") return endpoint_e::server_info;
    if (p == "/applist") return endpoint_e::app_list;
    if (p == "/launch") return endpoint_e::launch;
    if (p == "/resume") return endpoint_e::resume;
    if (p == "/cancel") return endpoint_e::cancel;
    return endpoint_e::other;
  }

  inline bool allowed(std::string_view path) {
    return classify_path(path) != endpoint_e::other;
  }

  /// 這些端點可能合法地花上好幾秒（探測編碼器、等遊戲結束／收串流），不可卡住 relay 執行緒。
  inline bool needs_background(std::string_view path) {
    const auto e = classify_path(path);
    return e == endpoint_e::launch || e == endpoint_e::resume || e == endpoint_e::cancel;
  }

  inline int timeout_ms(std::string_view path) {
    return needs_background(path) ? kSlowTimeoutMs : kFastTimeoutMs;
  }

}  // namespace relay_proxy
