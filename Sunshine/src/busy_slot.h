/**
 * @file src/busy_slot.h
 * @brief §SHUTDOWN-BUSY（LD-018）：記住每條伺服器執行緒「現在正在處理哪個請求、處理多久了」。
 *
 * nvhttp（HTTPS、HTTP）、confighttp、RTSP 各只有一條處理請求的執行緒。處理常式卡住時，main 收尾的 join
 * 就跟著卡住，10 秒後被強制結束；只有「卡在 join-confighttp」查不出是哪個端點。這裡只存字串常值／永久字串的
 * 指標與開始時間，強制結束時另一條執行緒直接讀。純標頭、只用標準函式庫，單元測試直接 include。
 *
 * 只記端點的比對樣式（^/launch$ 這種寫死的字串）或 RTSP 指令名稱，不記網址參數。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace busy_slot {

  struct slot_t {
    const char *server;  ///< 伺服器名稱（字串常值）
    std::atomic<const char *> what {nullptr};  ///< 正在處理的端點；nullptr＝閒置
    std::atomic<std::int64_t> since_ms {0};
  };

  // 每條處理執行緒一格（SimpleWeb 的 thread_pool_size 都是 1）
  inline slot_t nvhttp_https {"nvhttp-https"};
  inline slot_t nvhttp_http {"nvhttp-http"};
  inline slot_t confighttp {"confighttp"};
  inline slot_t rtsp {"rtsp"};

  inline std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  /// 處理期間佔住一格；解構時還原（巢狀時還原成外層那一個）
  class scope_t {
  public:
    scope_t(slot_t &slot, const char *what, std::int64_t now = now_ms()):
        slot_ {slot},
        prev_ {slot.what.load(std::memory_order_relaxed)},
        prev_since_ {slot.since_ms.load(std::memory_order_relaxed)},
        start_ {now} {
      slot_.since_ms.store(now, std::memory_order_relaxed);
      slot_.what.store(what, std::memory_order_release);
    }

    ~scope_t() {
      slot_.since_ms.store(prev_since_, std::memory_order_relaxed);
      slot_.what.store(prev_, std::memory_order_release);
    }

    scope_t(const scope_t &) = delete;
    scope_t &operator=(const scope_t &) = delete;

    std::int64_t elapsed_ms(std::int64_t now = now_ms()) const {
      return now - start_;
    }

  private:
    slot_t &slot_;
    const char *prev_;
    std::int64_t prev_since_;
    std::int64_t start_;
  };

  /// 一格的說明：「confighttp ^/api/covers/upload$ 12034ms」；閒置回空字串
  inline std::string describe(const slot_t &slot, std::int64_t now = now_ms()) {
    const char *what = slot.what.load(std::memory_order_acquire);
    if (what == nullptr) {
      return {};
    }
    return std::string {slot.server} + ' ' + what + ' ' + std::to_string(now - slot.since_ms.load(std::memory_order_relaxed)) + "ms";
  }

  /// 全部忙碌中的格子，以「; 」分隔；都閒置回 "none"
  inline std::string describe_all(std::int64_t now = now_ms()) {
    std::string out;
    for (const slot_t *slot : {&nvhttp_https, &nvhttp_http, &confighttp, &rtsp}) {
      const auto text = describe(*slot, now);
      if (!text.empty()) {
        out += (out.empty() ? "" : "; ") + text;
      }
    }
    return out.empty() ? "none" : out;
  }

}  // namespace busy_slot
