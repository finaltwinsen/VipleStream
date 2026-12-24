/**
 * @file keep_direct.h
 * @brief §TS-ALWAYS（瀏覽器閘道）：哪些位址要請主機打洞、什麼時候叫。純邏輯，不碰時間／網路／執行緒。
 */
#pragma once

#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace gw::keep_direct {
  /// 同一個位址（或同一輪的不同位址）兩次呼叫之間隔；上一次還沒回來時這一輪跳過。
  inline constexpr std::uint64_t interval_ms = 3000;
  /// 同時監看的位址上限：超過時只留字典序最小的幾個，避免很多 Tailscale 來源讓計時器與工作佇列變大。
  inline constexpr std::size_t max_addresses = 8;

  /// 嚴格的點分十進位 IPv4，且落在 100.64.0.0/10。不認 IPv6、port、空白與前導零。
  inline bool is_tailscale_ipv4(std::string_view s) {
    unsigned char octets[4] {};
    std::size_t at = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      const auto begin = at;
      unsigned value = 0;
      while (at < s.size() && s[at] != '.') {
        const auto c = static_cast<unsigned char>(s[at]);
        if (c < '0' || c > '9' || at - begin >= 3) {
          return false;
        }
        value = value * 10 + static_cast<unsigned>(c - '0');
        if (value > 255) {
          return false;
        }
        ++at;
      }
      if (at == begin || (at - begin > 1 && s[begin] == '0')) {
        return false;
      }
      octets[i] = static_cast<unsigned char>(value);
      if (i < 3) {
        if (at >= s.size() || s[at] != '.') {
          return false;
        }
        ++at;
      }
    }
    return at == s.size() && octets[0] == 100 && octets[1] >= 64 && octets[1] <= 127;
  }

  /**
   * @brief 目前有哪些位址要叫、下一次什麼時候叫。
   *
   * update() 由連線變動或每一輪計時器觸發時呼叫；due() 只在到期時回傳這輪要叫的位址，並把 next 推到 now + interval_ms。
   * 同一個位址在 finished() 之前不會再從 due() 出來（不堆積）；active 變空時 next 清掉（呼叫端不再排計時器）。
   */
  class plan_t {
  public:
    /// 換上目前的連線位址（可重複；不是 100.64.0.0/10 的忽略）。回傳現在有沒有需要監看的位址。
    bool update(const std::vector<std::string> &addresses, std::uint64_t now) {
      std::set<std::string> selected;
      for (const auto &address : addresses) {
        if (!is_tailscale_ipv4(address)) {
          continue;
        }
        selected.insert(address);
        if (selected.size() > max_addresses) {
          selected.erase(std::prev(selected.end()));
        }
      }
      active_ = std::move(selected);
      if (active_.empty()) {
        next_ms_.reset();
        return false;
      }
      if (!next_ms_) {
        next_ms_ = now;  // 第一次出現：這一刻就叫，不用先等一個週期
      }
      return true;
    }

    bool active() const {
      return !active_.empty();
    }

    /// 下一次該醒來的時刻；nullopt＝現在沒有符合的連線，不要排計時器。
    std::optional<std::uint64_t> next_ms() const {
      return next_ms_;
    }

    /// 到期時呼叫。回傳這一輪要叫的位址（排除還在等回應的），並把排程往後推一個 interval_ms。
    std::vector<std::string> due(std::uint64_t now) {
      std::vector<std::string> out;
      if (active_.empty() || !next_ms_ || now < *next_ms_) {
        return out;
      }
      next_ms_ = now + interval_ms;
      for (const auto &address : active_) {
        if (in_flight_.insert(address).second) {
          out.push_back(address);
        }
      }
      return out;
    }

    /// 一輪呼叫回來了（成功、失敗都算）；這個位址下一次到期可以再叫。
    void finished(std::string_view address) {
      in_flight_.erase(std::string {address});
    }

    /// 停止監看（關機或主機不支援這個端點）。
    void clear() {
      active_.clear();
      in_flight_.clear();
      next_ms_.reset();
    }

  private:
    std::set<std::string> active_;
    std::set<std::string> in_flight_;
    std::optional<std::uint64_t> next_ms_;
  };
}  // namespace gw::keep_direct
