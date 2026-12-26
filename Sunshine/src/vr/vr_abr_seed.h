/**
 * @file src/vr/vr_abr_seed.h
 * @brief VipleStream 2.0 §VR-ABR-WAN-SEED：外地場次沿用上一場量到的容量（純邏輯、無 I/O）。
 *
 * 現況：外地場次沒有參考值時一律從 20000 kbps 起跑、每秒加 25%；實測第一次塞車常在 24～43 Mbps，
 * 線路其實只有 13～23 Mbps，開場都先塞一次。這裡只記住上一場「最後一次容量類降碼之後」的碼率，
 * 下一場同一 client、同一路徑種類、往返最低值相差 30% 以內、30 分鐘以內才拿出來當起始參考；
 * 任一條件不符就丟掉整筆。不在這裡判斷控制器怎麼用、也不儲存到磁碟。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>

namespace vr::abr {

  using steady = std::chrono::steady_clock;

  enum class wan_path_e {
    unknown,
    direct,
    relay,
  };

  inline const char *wan_path_name(wan_path_e p) {
    switch (p) {
      case wan_path_e::direct:
        return "direct";
      case wan_path_e::relay:
        return "relay";
      case wan_path_e::unknown:
        break;
    }
    return "unknown";
  }

  /// 記憶體中的上一場紀錄。client 只用呼叫端給的識別（不寫進 log），路徑用種類不記位址。
  struct wan_seed_t {
    std::string client;
    wan_path_e path = wan_path_e::unknown;
    int rtt_min_ms = 0;
    int kbps = 0;
    steady::time_point at {};
  };

  enum class seed_take_e {
    ok,
    none,
    age,
    rtt,
    path,
    client,
  };

  inline const char *seed_take_name(seed_take_e r) {
    switch (r) {
      case seed_take_e::ok:
        return "ok";
      case seed_take_e::age:
        return "age";
      case seed_take_e::rtt:
        return "rtt";
      case seed_take_e::path:
        return "path";
      case seed_take_e::client:
        return "client";
      case seed_take_e::none:
        break;
    }
    return "none";
  }

  struct seed_take_t {
    seed_take_e result = seed_take_e::none;
    int kbps = 0;
    int saved_rtt_ms = 0;
    int cur_rtt_ms = 0;
    long long age_s = 0;
  };

  class wan_seed_store_t {
  public:
    static constexpr auto k_max_age = std::chrono::minutes(30);
    static constexpr double k_rtt_tolerance = 0.30;

    /// 場次結束時呼叫：只有外地規則（remote）才記。有容量類降碼（capacity_kbps > 0）就存這一場的值；
    /// 沒有就代表這一場證明線路沒塞，舊值若同一個 client 要清掉（別人的舊值不動）。
    void finish_session(std::string_view client, wan_path_e path, int rtt_min_ms, bool remote, int capacity_kbps,
                        steady::time_point now) {
      if (!remote || client.empty()) {
        return;
      }
      if (capacity_kbps > 0) {
        store(client, path, rtt_min_ms, capacity_kbps, now);
      } else if (has_ && seed_.client == client) {
        has_ = false;
        seed_ = {};
      }
    }

    /// 直接存一筆（單元測試與 finish_session 共用）。
    void store(std::string_view client, wan_path_e path, int rtt_min_ms, int kbps,
               steady::time_point now) {
      if (client.empty() || kbps <= 0) {
        return;
      }
      seed_.client.assign(client);
      seed_.path = path;
      seed_.rtt_min_ms = std::max(0, rtt_min_ms);
      seed_.kbps = kbps;
      seed_.at = now;
      has_ = true;
    }

    /// 取出這筆。條件全符合才回 ok；任一不符就把整筆丟掉（清空後回該原因）。
    seed_take_t take(std::string_view client, wan_path_e path, int rtt_min_ms,
                     steady::time_point now) {
      seed_take_t out;
      out.cur_rtt_ms = std::max(0, rtt_min_ms);
      if (!has_) {
        out.result = seed_take_e::none;
        return out;
      }
      out.saved_rtt_ms = seed_.rtt_min_ms;
      out.kbps = seed_.kbps;
      out.age_s = now >= seed_.at ? std::chrono::duration_cast<std::chrono::seconds>(now - seed_.at).count() : -1;
      const bool age_ok = now >= seed_.at && now - seed_.at <= k_max_age;
      const bool client_ok = seed_.client == client;
      const bool path_ok = seed_.path == path;
      // 相差 30% 以內：以記憶中的往返最低值為基準（20 ms 容許 ±6 ms）。
      const bool rtt_ok = seed_.rtt_min_ms > 0 ?
                              std::abs(rtt_min_ms - seed_.rtt_min_ms) <= k_rtt_tolerance * seed_.rtt_min_ms :
                              rtt_min_ms == seed_.rtt_min_ms;
      seed_take_e bad = seed_take_e::ok;
      if (!age_ok) {
        bad = seed_take_e::age;
      } else if (!client_ok) {
        bad = seed_take_e::client;
      } else if (!path_ok) {
        bad = seed_take_e::path;
      } else if (!rtt_ok) {
        bad = seed_take_e::rtt;
      }
      if (bad != seed_take_e::ok) {
        out.result = bad;
        out.kbps = 0;
        has_ = false;
        seed_ = {};
        return out;
      }
      out.result = seed_take_e::ok;
      return out;
    }

    bool has() const { return has_; }
    const wan_seed_t *peek() const { return has_ ? &seed_ : nullptr; }
    void clear() {
      has_ = false;
      seed_ = {};
    }

  private:
    bool has_ = false;
    wan_seed_t seed_;
  };

}  // namespace vr::abr
