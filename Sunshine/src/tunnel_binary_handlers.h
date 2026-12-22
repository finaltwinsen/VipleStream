/**
 * @file src/tunnel_binary_handlers.h
 * @brief 中繼送來的二進位封包要交給哪些隧道的登記表（每條隧道一格，互不覆蓋）。
 *
 * 以前全行程只有一格：第二條隧道建起來就蓋掉第一條，任一條收掉又會把別人的清空，兩台裝置同時經中繼
 * （WebSocket 載體）串流時，其中一台的輸入與控制連線會整個收不到。現在用擁有者指標當鍵，每個封包逐一交給
 * 各條隧道，由它們自己用 flow_id 與 HMAC 決定收不收。只依賴標準函式庫（單元測試 test_tunnel_binary_handlers.cpp）。
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <utility>

namespace relay {

  class tunnel_binary_handlers_t {
  public:
    using handler_t = std::function<void(const std::uint8_t *, std::size_t)>;

    /// 登記或換掉 owner 的那一格。回來之後不會再有舊的呼叫在跑。
    void add(const void *owner, handler_t cb) {
      std::unique_lock lk(mtx_);
      if (cb) {
        handlers_[owner] = std::move(cb);
      } else {
        handlers_.erase(owner);
      }
    }

    /// 移除 owner 的那一格，別人的不動；可以重複呼叫。會等執行中的呼叫結束，回來之後 owner 才可以釋放。
    void remove(const void *owner) {
      std::unique_lock lk(mtx_);
      handlers_.erase(owner);
    }

    /// 把一個封包交給每一格。呼叫期間持共用鎖，所以 handler 內不可以呼叫 add／remove（會死結）。
    void deliver(const std::uint8_t *data, std::size_t len) const {
      std::shared_lock lk(mtx_);
      for (const auto &[owner, cb] : handlers_) {
        cb(data, len);
      }
    }

  private:
    mutable std::shared_mutex mtx_;
    std::map<const void *, handler_t> handlers_;
  };

}  // namespace relay
