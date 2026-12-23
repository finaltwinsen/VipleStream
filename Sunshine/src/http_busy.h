/**
 * @file src/http_busy.h
 * @brief §SHUTDOWN-BUSY（LD-018）：把 SimpleWeb 伺服器已登記的處理常式包一層，記進 busy_slot，太久的留一行 log。
 */
#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "busy_slot.h"
#include "logging.h"

namespace http_busy {
  /// 處理超過這麼久就記一行：這段時間同一個伺服器的其他請求都在排隊
  inline constexpr std::int64_t k_slow_handler_ms = 5000;

  /// 要在 resource／default_resource 都登記完、start() 之前呼叫一次。
  template<class Server>
  void track_handlers(Server &server, busy_slot::slot_t &slot) {
    const auto wrap = [&slot](auto &handler, const std::string &route) {
      if (!handler) {
        return;
      }
      // 強制結束時由另一條執行緒讀這個指標，伺服器物件可能正在解構：複製一份永久的（每個端點一次，不釋放）
      const char *name = (new std::string {route})->c_str();
      handler = [inner = std::move(handler), &slot, name](auto response, auto request) {
        const busy_slot::scope_t busy {slot, name};
        inner(std::move(response), std::move(request));
        if (const auto ms = busy.elapsed_ms(); ms >= k_slow_handler_ms) {
          BOOST_LOG(info) << "[VIPLE-HTTP] slow request handler: server=" << slot.server << " route=" << name << " ms=" << ms;
        }
      };
    };
    for (auto &[route, methods] : server.resource) {
      for (auto &[method, handler] : methods) {
        wrap(handler, route.str);
      }
    }
    for (auto &[method, handler] : server.default_resource) {
      wrap(handler, "default");
    }
  }
}  // namespace http_busy
