/**
 * @file src/media_share_list_cache.h
 * @brief 影片分享目錄清單的有上限快取（純邏輯，單元測試直接 include）。
 *
 * key 由呼叫端從實際開到的目錄 handle 取得：路徑、目錄身分（volume＋file index 或 dev＋ino）與修改時間。
 * 目錄一被改動，修改時間或身分就不同，查不到舊項目；目錄數與總項目數都有上限，超過時淘汰最久沒用的。
 * 檔案內容變大不會動到目錄的修改時間，所以另外有存活秒數（時間由呼叫端給，測試不用等）。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace media_share::list_cache {

  struct key_t {
    std::string path;
    std::uint64_t id_a = 0;
    std::uint64_t id_b = 0;
    std::int64_t time_a = 0;
    std::int64_t time_b = 0;

    bool operator==(const key_t &o) const {
      return path == o.path && id_a == o.id_a && id_b == o.id_b && time_a == o.time_a && time_b == o.time_b;
    }
  };

  template<class Entry>
  class cache_t {
  public:
    using entries_ptr = std::shared_ptr<const std::vector<Entry>>;

    /// ttl_s：存多久（秒），0＝不限
    cache_t(std::size_t max_dirs, std::size_t max_entries, std::int64_t ttl_s = 0):
        max_dirs_(max_dirs),
        max_entries_(max_entries),
        ttl_s_(ttl_s) {}

    entries_ptr get(const key_t &key, std::int64_t now_s = 0) {
      std::lock_guard<std::mutex> lk(mu_);
      for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->key == key) {
          if (ttl_s_ > 0 && (now_s < it->at_s || now_s - it->at_s >= ttl_s_)) {
            total_entries_ -= it->entries->size();
            items_.erase(it);
            return {};
          }
          if (it != items_.begin()) {
            items_.splice(items_.begin(), items_, it);
          }
          return items_.front().entries;
        }
      }
      return {};
    }

    void put(const key_t &key, std::vector<Entry> entries, std::int64_t now_s = 0) {
      auto stored = std::make_shared<const std::vector<Entry>>(std::move(entries));
      std::lock_guard<std::mutex> lk(mu_);
      for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->key == key) {
          total_entries_ -= it->entries->size();
          items_.erase(it);
          break;
        }
      }
      if (max_dirs_ == 0 || max_entries_ == 0 || stored->size() > max_entries_) {
        return;
      }
      while (!items_.empty() && (items_.size() >= max_dirs_ || total_entries_ + stored->size() > max_entries_)) {
        total_entries_ -= items_.back().entries->size();
        items_.pop_back();
      }
      total_entries_ += stored->size();
      items_.push_front(item_t {key, std::move(stored), now_s});
    }

    void clear() {
      std::lock_guard<std::mutex> lk(mu_);
      items_.clear();
      total_entries_ = 0;
    }

    std::size_t directories() const {
      std::lock_guard<std::mutex> lk(mu_);
      return items_.size();
    }

    std::size_t entries() const {
      std::lock_guard<std::mutex> lk(mu_);
      return total_entries_;
    }

  private:
    struct item_t {
      key_t key;
      entries_ptr entries;
      std::int64_t at_s = 0;
    };

    mutable std::mutex mu_;
    std::list<item_t> items_;
    std::size_t max_dirs_;
    std::size_t max_entries_;
    std::int64_t ttl_s_;
    std::size_t total_entries_ = 0;
  };

}  // namespace media_share::list_cache
