/**
 * @file src/bcast_session_gate.h
 * @brief §REVIEW-1213 H9：全域廣播執行緒與場次生命週期之間的閘門。
 *
 * 影像與音訊封包進的是行程共用的佇列，封包只帶一個裸的 session 指標（channel_data）。session::join 只等這一場的
 * 擷取執行緒，不等兩條廣播執行緒處理完佇列裡這一場的封包；join 返回後 session_t 就可能被釋放，廣播執行緒下一次
 * 用到它就是 use-after-free。
 *
 * 做法：每場一個閘門，以 session 指標當 key 登記。廣播執行緒 pop 出封包後、第一次碰 session 之前 enter()：
 * 查不到（已收場）或已關閉就丟掉這包；查到就持共享鎖處理完整包。join 在擷取執行緒都結束（不會再有新封包）之後
 * close()：撤除登記，再取獨佔鎖等正在處理的那一包做完。影像與音訊兩條廣播執行緒彼此不擋（都是共享鎖）。
 *
 * 已知限制：key 是指標。舊場次釋放後新場次配到同一個位址、而舊封包還留在佇列裡時，舊封包會被當成新場次的送出
 * （記憶體安全，但那幾包內容錯）。要佇列卡住超過一次 RTSP 開場的時間才會發生。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace bcast_gate {

  class registry_t {
    struct gate_t {
      std::shared_timed_mutex m;
      std::atomic<bool> alive {true};
    };

  public:
    /// 廣播執行緒持有的通行證。為空（!ok()）就不要碰那個 session。成員順序：先放鎖再放閘門。
    class hold_t {
    public:
      hold_t() = default;
      hold_t(hold_t &&) noexcept = default;
      // §REVIEW-1215 R086：預設 move assignment 按成員宣告順序先換 gate_ 再換 lock_。舊 gate_ 若已是最後一個持有者，
      // 會在舊鎖還沒解開時就被釋放，接著 lock_ 的 move assignment 對已釋放的 mutex 解鎖。改為先換鎖（舊 gate_ 還活著時解鎖）再換閘門。
      hold_t &operator=(hold_t &&other) noexcept {
        if (this != &other) {
          lock_ = std::move(other.lock_);
          gate_ = std::move(other.gate_);
        }
        return *this;
      }

      bool ok() const {
        return lock_.owns_lock();
      }

      explicit operator bool() const {
        return ok();
      }

    private:
      friend class registry_t;
      std::shared_ptr<gate_t> gate_;  // 宣告在前、解構在後：鎖先放掉，閘門才可能被釋放
      std::shared_lock<std::shared_timed_mutex> lock_;
    };

    /// 場次開始（影像／音訊執行緒建立之前）登記。同一個 key 再登記會換成新的閘門（舊的已經 close 過）。
    void open(const void *key) {
      auto g = std::make_shared<gate_t>();
      std::lock_guard lk(mtx_);
      gates_[key] = std::move(g);
    }

    /// 廣播執行緒：pop 之後、第一次碰 session 之前呼叫。
    hold_t enter(const void *key) {
      hold_t h;
      {
        std::lock_guard lk(mtx_);
        auto it = gates_.find(key);
        if (it == gates_.end()) {
          return h;
        }
        h.gate_ = it->second;
      }
      std::shared_lock lk(h.gate_->m);
      if (!h.gate_->alive.load(std::memory_order_acquire)) {
        // §REVIEW-1215 H3：先解鎖再放掉閘門。close() 已經把閘門移出登記表，這裡可能是最後一個持有者，
        // reset() 會釋放 mutex；鎖留到函式結束才解，就是對已釋放的 mutex 解鎖。
        lk.unlock();
        h.gate_.reset();
        return h;
      }
      h.lock_ = std::move(lk);
      return h;
    }

    /**
     * @brief 場次收尾：撤除登記並等正在處理的封包做完。
     * @return true＝等到了；false＝逾時（仍標成關閉，之後的封包都會丟；呼叫端記 log）。沒登記過也回 true。
     * §REVIEW-1215 R086：已設逾時回 false 後呼叫端可能繼續釋放 session 的風險；不修的原因：呼叫端 stream.cpp 已有
     * §REVIEW-1213 H9 的 3 秒上限與 10 秒 join 看門狗，且 §REVIEW-1215 R022 已補 VR 單一路徑的有限送出期限（既有取捨）。
     */
    bool close(const void *key, std::chrono::milliseconds timeout) {
      std::shared_ptr<gate_t> g;
      {
        std::lock_guard lk(mtx_);
        auto it = gates_.find(key);
        if (it == gates_.end()) {
          return true;
        }
        g = std::move(it->second);
        gates_.erase(it);
      }
      std::unique_lock lk(g->m, std::defer_lock);
      const bool got = lk.try_lock_for(timeout);
      g->alive.store(false, std::memory_order_release);
      return got;
    }

    std::size_t size() const {
      std::lock_guard lk(mtx_);
      return gates_.size();
    }

  private:
    mutable std::mutex mtx_;
    std::unordered_map<const void *, std::shared_ptr<gate_t>> gates_;
  };

}  // namespace bcast_gate
