/**
 * @file src/http_gate.h
 * @brief 把 SimpleWeb 伺服器已登記的處理常式包一層：每個請求先問可不可以處理，不可以就改由拒絕的回應處理。
 *
 * 純樣板，沒有相依（單元測試 tests/unit/test_http_gate.cpp）。
 */
#pragma once

#include <utility>

namespace http_gate {
  /**
   * @brief 要在 resource／default_resource 都登記完、start() 之前呼叫一次。
   * @param allowed bool(const 請求指標 &)。
   * @param deny void(回應指標, 請求指標)：不可以處理時代替原本的處理常式。
   */
  template<class Server, class Allowed, class Deny>
  void guard_handlers(Server &server, const Allowed &allowed, const Deny &deny) {
    const auto wrap = [&](auto &handler) {
      if (!handler) {
        return;
      }
      handler = [inner = std::move(handler), allowed, deny](auto response, auto request) {
        if (!allowed(request)) {
          deny(std::move(response), std::move(request));
          return;
        }
        inner(std::move(response), std::move(request));
      };
    };
    for (auto &[route, methods] : server.resource) {
      for (auto &[method, handler] : methods) {
        wrap(handler);
      }
    }
    for (auto &[method, handler] : server.default_resource) {
      wrap(handler);
    }
  }
}  // namespace http_gate
