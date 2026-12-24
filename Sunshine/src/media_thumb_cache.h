/**
 * @file src/media_thumb_cache.h
 * @brief §VR-PLAYER-THUMB：主機影片縮圖的行程內快取（純邏輯，單元測試直接 include）。
 *
 * 為什麼要有：Linux 每次沒有 freedesktop 快取就呼叫 ffmpegthumbnailer／ffmpeg 轉一張，轉完的輸出檔就刪掉不留；
 * Windows 的 Shell 縮圖雖然有系統快取，還是要重跑 COM 與解碼。client 自己會把拿到的縮圖存在 vthumbs，但換一台
 * client、清掉 client 快取或同一個檔同時被兩個 client 要時，主機還是會重轉。這裡只留記憶體，不寫磁碟。
 *
 * 規則：
 * - key 帶檔案身分（Linux dev＋ino、Windows volume serial＋file index）、已解析路徑、大小與修改時間；任一不同就不命中。
 * - 成功縮圖同時受張數與總位元組上限限制，超過時淘汰最久沒用的；單張超過總上限就不存。
 * - 失敗只留短時間（預設 10 秒），時間到自動失效；負面結果不會蓋掉同一個 key 的成功結果。
 * - 同一個 key 同時被要兩次只會有一個 leader 去轉，其他呼叫端 join 同一張 flight 等結果；卡住的 flight 過期後
 *   可以再起新的，不會永遠擋住同一個檔。
 * - 檔案剛被寫入（修改時間在 quiet_after_s 之內）時不存成功也不存失敗；時間由呼叫端傳入，測試不用等。
 * 鎖的順序：cache_t::mu_ 只保護快取與 flight 清單；flight_t::mu 只保護該次結果與 done。finish 先放掉 mu_
 * 才去鎖 flight_t::mu，兩者不巢狀。
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace media_share::thumb_cache {

  inline constexpr std::size_t k_max_entries = 64;
  inline constexpr std::size_t k_max_bytes = 16u * 1024u * 1024u;
  inline constexpr std::int64_t k_failure_ttl_ms = 10000;
  inline constexpr std::size_t k_max_failures = 256;
  inline constexpr std::int64_t k_flight_ttl_ms = 60000;  // 跟 media_thumb 的「卡住」門檻同級；卡住後可以再起一個
  inline constexpr std::size_t k_max_flights = 32;
  inline constexpr std::int64_t k_quiet_after_s = 120;  // 跟清單快取一樣：最近兩分鐘有變動的檔先不信

  struct key_t {
    std::string path;  ///< 已解析的絕對路徑（UTF-8）
    std::uint64_t id_a = 0;  ///< Linux：st_dev；Windows：volume serial number
    std::uint64_t id_b = 0;  ///< Linux：st_ino；Windows：file index
    std::uint64_t size = 0;
    std::int64_t mtime = 0;  ///< epoch 秒；拿不到為 0

    bool operator==(const key_t &) const = default;
  };

  /// 沒有路徑或沒有修改時間就分不出同一個路徑是不是換過檔，不用快取
  inline bool usable(const key_t &key) {
    return !key.path.empty() && key.mtime != 0;
  }

  struct value_t {
    std::string data;
    std::string content_type;
  };

  struct result_t {
    bool ok = false;
    std::shared_ptr<const value_t> value;
    std::string error;
  };

  enum class kind_e {
    hit,     ///< 快取裡有成功縮圖
    failed,  ///< 快取裡有還沒過期的失敗結果
    join,    ///< 同一個 key 已經有人在轉，等那張 flight
    leader,  ///< 這次負責去轉，完成後要呼叫 finish
    bypass,  ///< 不能用快取（key 不完整或 flight 名額滿），直接照原本流程做
    miss,    ///< 只有 peek/lookup 會回：快取沒有、也沒在等
  };

  struct flight_t {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    result_t result;
    std::int64_t created_ms = 0;  ///< callers 加入佇列的時間（還沒真的開始轉）
    std::atomic<std::int64_t> started_ms {0};  ///< worker 真的拿到序列鎖開始轉的時間；0＝還在排隊
  };

  struct acquire_t {
    kind_e kind = kind_e::bypass;
    std::shared_ptr<const value_t> value;
    std::string error;
    std::shared_ptr<flight_t> flight;
  };

  struct wait_t {
    bool completed = false;
    result_t result;
  };

  /// 這個檔現在可不可以存進快取：修改時間太新（可能還在被寫）或 key 不完整就不存
  inline bool should_store(const key_t &key, std::int64_t now_wall_s, std::int64_t quiet_after_s = k_quiet_after_s) {
    if (!usable(key)) {
      return false;
    }
    if (now_wall_s < key.mtime) {
      return false;
    }
    return quiet_after_s <= 0 || now_wall_s - key.mtime >= quiet_after_s;
  }

  struct config_t {
    std::size_t max_entries = k_max_entries;
    std::size_t max_bytes = k_max_bytes;
    std::int64_t failure_ttl_ms = k_failure_ttl_ms;
    std::size_t max_failures = k_max_failures;
    std::int64_t flight_ttl_ms = k_flight_ttl_ms;
    std::size_t max_flights = k_max_flights;
    std::int64_t quiet_after_s = k_quiet_after_s;
  };

  class cache_t {
  public:
    explicit cache_t(config_t cfg = config_t {}):
        cfg_(cfg) {}

    cache_t(const cache_t &) = delete;
    cache_t &operator=(const cache_t &) = delete;

    /// 只查快取（成功或負面）與淘汰過期項目，不建立 flight；讓呼叫端在還不需要排隊前先看有沒有現成的
    acquire_t lookup(const key_t &key, std::int64_t now_ms) {
      std::lock_guard lk(mu_);
      prune_locked(now_ms);
      acquire_t out;
      if (!usable(key)) {
        out.kind = kind_e::bypass;
        return out;
      }
      const auto hit = find_cached_locked(key, now_ms);
      out.kind = hit.kind;
      out.value = hit.value;
      out.error = hit.error;
      return out;
    }

    /// 查快取；沒有就加入既有的 flight 或用新的 leader flight 去轉
    acquire_t acquire(const key_t &key, std::int64_t now_ms) {
      std::lock_guard lk(mu_);
      prune_locked(now_ms);
      acquire_t out;
      if (!usable(key)) {
        out.kind = kind_e::bypass;
        return out;
      }
      const auto hit = find_cached_locked(key, now_ms);
      if (hit.kind != kind_e::miss) {
        out.kind = hit.kind;
        out.value = hit.value;
        out.error = hit.error;
        return out;
      }
      for (const auto &entry : flights_) {
        if (entry.key == key) {
          out.kind = kind_e::join;
          out.flight = entry.flight;
          return out;
        }
      }
      if (cfg_.max_flights == 0 || flights_.size() >= cfg_.max_flights) {
        out.kind = kind_e::bypass;
        return out;
      }
      auto flight = std::make_shared<flight_t>();
      flight->created_ms = now_ms;
      flights_.push_back(flight_entry_t {key, flight});
      out.kind = kind_e::leader;
      out.flight = std::move(flight);
      return out;
    }

    /// 等一張 flight 完成；timeout_ms<=0 只檢查是不是已經好了
    wait_t wait(const std::shared_ptr<flight_t> &flight, std::int64_t timeout_ms) const {
      wait_t out;
      if (!flight) {
        return out;
      }
      std::unique_lock lk(flight->mu);
      if (timeout_ms <= 0) {
        if (!flight->done) {
          return out;
        }
      } else if (!flight->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
                   return flight->done;
                 })) {
        return out;
      }
      out.completed = true;
      out.result = flight->result;
      return out;
    }

    /// leader 做完：交付結果給等的人、視情況存成功或失敗快取、拿掉 flight 登記
    void finish(const key_t &key, const std::shared_ptr<flight_t> &flight, result_t result, std::int64_t now_wall_s,
                std::int64_t now_ms, bool allow_cache = true) {
      if (!flight) {
        return;
      }
      {
        std::lock_guard lk(mu_);
        std::erase_if(flights_, [&](const flight_entry_t &entry) {
          return entry.flight == flight;
        });
        if (allow_cache && usable(key) && should_store(key, now_wall_s, cfg_.quiet_after_s)) {
          if (result.ok && result.value) {
            put_success_locked(key, result.value);
          } else if (!result.ok && !has_success_locked(key)) {
            put_failure_locked(key, result.error, now_ms);
          }
        }
      }
      {
        std::lock_guard lk(flight->mu);
        flight->result = std::move(result);
        flight->done = true;
      }
      flight->cv.notify_all();
    }

    void clear() {
      std::lock_guard lk(mu_);
      items_.clear();
      failures_.clear();
      flights_.clear();
      total_bytes_ = 0;
    }

    std::size_t entries() const {
      std::lock_guard lk(mu_);
      return items_.size();
    }

    std::size_t bytes() const {
      std::lock_guard lk(mu_);
      return total_bytes_;
    }

    std::size_t failures() const {
      std::lock_guard lk(mu_);
      return failures_.size();
    }

    std::size_t flights() const {
      std::lock_guard lk(mu_);
      return flights_.size();
    }

  private:
    struct item_t {
      key_t key;
      std::shared_ptr<const value_t> value;
      std::size_t bytes = 0;
    };

    struct failure_t {
      key_t key;
      std::string error;
      std::int64_t expires_ms = 0;
    };

    struct flight_entry_t {
      key_t key;
      std::shared_ptr<flight_t> flight;
    };

    struct cached_t {
      kind_e kind = kind_e::miss;
      std::shared_ptr<const value_t> value;
      std::string error;
    };

    void prune_locked(std::int64_t now_ms) {
      std::erase_if(failures_, [&](const failure_t &f) {
        return now_ms >= f.expires_ms;
      });
      if (cfg_.flight_ttl_ms > 0) {
        std::erase_if(flights_, [&](const flight_entry_t &entry) {
          const auto started = entry.flight->started_ms.load();
          // 已經開始轉的從開始時間算（跟 media_thumb 的 busy_since 一樣）；還在排隊的從建立時間算，避免卡住的舊世代永遠擋著
          const auto since = started != 0 ? started : entry.flight->created_ms;
          return now_ms >= since && now_ms - since >= cfg_.flight_ttl_ms;
        });
      }
    }

    cached_t find_cached_locked(const key_t &key, std::int64_t now_ms) {
      for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->key == key) {
          if (it != items_.begin()) {
            items_.splice(items_.begin(), items_, it);
          }
          return cached_t {kind_e::hit, items_.front().value, {}};
        }
      }
      for (auto it = failures_.begin(); it != failures_.end(); ++it) {
        if (it->key == key) {
          if (now_ms < it->expires_ms) {
            return cached_t {kind_e::failed, {}, it->error};
          }
          failures_.erase(it);
          break;
        }
      }
      return cached_t {};
    }

    bool has_success_locked(const key_t &key) const {
      return std::any_of(items_.begin(), items_.end(), [&](const item_t &it) {
        return it.key == key;
      });
    }

    void erase_failure_locked(const key_t &key) {
      std::erase_if(failures_, [&](const failure_t &f) {
        return f.key == key;
      });
    }

    void put_success_locked(const key_t &key, const std::shared_ptr<const value_t> &value) {
      std::erase_if(items_, [&](const item_t &it) {
        if (it.key == key) {
          total_bytes_ -= it.bytes;
          return true;
        }
        return false;
      });
      erase_failure_locked(key);
      const std::size_t bytes = value ? value->data.size() : 0;
      if (cfg_.max_entries == 0 || cfg_.max_bytes == 0 || bytes > cfg_.max_bytes) {
        return;
      }
      while (!items_.empty() && (items_.size() >= cfg_.max_entries || total_bytes_ + bytes > cfg_.max_bytes)) {
        total_bytes_ -= items_.back().bytes;
        items_.pop_back();
      }
      items_.push_front(item_t {key, value, bytes});
      total_bytes_ += bytes;
    }

    void put_failure_locked(const key_t &key, const std::string &error, std::int64_t now_ms) {
      erase_failure_locked(key);
      if (cfg_.max_failures == 0 || cfg_.failure_ttl_ms <= 0) {
        return;
      }
      while (failures_.size() >= cfg_.max_failures) {
        failures_.pop_back();
      }
      failures_.push_front(failure_t {key, error, now_ms + cfg_.failure_ttl_ms});
    }

    mutable std::mutex mu_;
    config_t cfg_;
    std::list<item_t> items_;  // 最前面最近用過
    std::list<failure_t> failures_;
    std::vector<flight_entry_t> flights_;
    std::size_t total_bytes_ = 0;
  };

}  // namespace media_share::thumb_cache
