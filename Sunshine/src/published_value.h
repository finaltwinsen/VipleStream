/**
 * @file src/published_value.h
 * @brief 跨執行緒發布一個值的小容器（§REVIEW-1213 U092#4）。
 *
 * 用途：http::unique_id 由 nvhttp 執行緒在 load_state() 裡寫入，中繼（relay）執行緒在同一段時間
 * 輪詢等它出現。舊做法兩邊直接讀寫同一個 std::string，沒有任何同步：讀取端可能在寫入端換掉
 * heap buffer 的同時複製，讀到已釋放的記憶體（UUID 36 字元，超過 SSO）。
 *
 * 做法：寫入端每次改 unique_id 都另外 set() 一份到這個容器；別的執行緒只用 get() 拿一份複本。
 * 複本在鎖內完成，和寫入建立 happens-before。不含 boost／logging，可單獨編單元測試。
 */
#pragma once

#include <mutex>
#include <utility>

namespace util {
  template<class T>
  class published_value_t {
  public:
    void set(T v) {
      std::lock_guard lk(_mtx);
      _value = std::move(v);
    }

    /// 回傳目前值的複本（鎖內複製）。
    T get() const {
      std::lock_guard lk(_mtx);
      return _value;
    }

  private:
    mutable std::mutex _mtx;
    T _value {};
  };
}  // namespace util
