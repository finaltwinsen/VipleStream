/**
 * @file tools/browser_gateway/src/login_table.h
 * @brief 已配對的瀏覽器輸入驗證器的 6 位數之後，這一次使用的登入。
 *
 * 只在記憶體：閘道重啟就要重新輸入。串流（WebSocket）連著的期間一直有效，連線都斷了之後再放著不用滿 k_idle_ms 就失效，
 * 所以短暫斷線重連、主機換版重新載入頁面都不用再輸入。只在主執行緒用。
 */
#pragma once

#include "util.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace gw {
  class login_table_t {
  public:
    static constexpr uint64_t k_idle_ms = 10 * 60 * 1000;
    static constexpr size_t k_max = 64;

    /// 傳回給 cookie 的 token；表裡只留雜湊
    std::string create(std::string_view device, uint64_t now) {
      expire(now);
      if (entries.size() >= k_max) {
        entries.erase(std::min_element(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
          return std::pair {a.second.connected, a.second.last} < std::pair {b.second.connected, b.second.last};
        }));
      }
      auto token = to_hex(random_bytes(32));
      entries[sha256_hex(token)] = {std::string {device}, now, false};
      return token;
    }

    /// 有效就算用了一次，回傳這次登入的代號（給 connections 對）；空的＝要重新輸入
    std::string use(std::string_view token, std::string_view device, uint64_t now) {
      expire(now);
      if (token.empty()) {
        return {};
      }
      const auto it = entries.find(sha256_hex(token));
      if (it == entries.end() || it->second.device != device) {
        return {};
      }
      it->second.last = now;
      return it->first;
    }

    /// 連線集合有變動時呼叫；connected＝這個代號現在有沒有串流或遙控器連著
    void connections(uint64_t now, const std::function<bool(std::string_view)> &connected) {
      for (auto &[key, e] : entries) {
        const bool on = connected(key);
        if (on || e.connected) {
          e.last = now;  // 剛斷線的從現在開始算閒置
        }
        e.connected = on;
      }
    }

    void drop_device(std::string_view device) {
      std::erase_if(entries, [&](const auto &e) {
        return e.second.device == device;
      });
    }

    void clear() {
      entries.clear();
    }

  private:
    struct entry_t {
      std::string device;
      uint64_t last;
      bool connected;
    };

    void expire(uint64_t now) {
      std::erase_if(entries, [&](const auto &e) {
        return !e.second.connected && now >= e.second.last + k_idle_ms;
      });
    }

    std::map<std::string, entry_t> entries;
  };
}  // namespace gw
