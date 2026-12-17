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
 * 等待有上限（收場不能被卡住的送出拖死），逾時的那一包怎麼辦（§BCAST-KEEPALIVE，R086）。重現順序：
 *   1. VR 場次退回單一路徑，本機出口塞住，影像執行緒卡在這一場的一次送出裡；
 *   2. client 離開，session::join 等 3 秒逾時、照樣收完，呼叫端放掉最後一個參照，session_t 被釋放；
 *   3. 出口通了，送出返回，影像執行緒接著寫 session->video.…＝寫到已釋放的記憶體。
 * 現在送出本身有期限（send_deadline.h，每幀約 100 ms），正常等不到 3 秒；真的逾時時 close() 把呼叫端交來的擁有權掛在閘門上，
 * 閘門由廣播執行緒的通行證撐著，等那一包處理完、通行證放掉，場次才跟著釋放。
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
      std::shared_ptr<const void> keep;  ///< close() 逾時時才有：場次的擁有權，跟著閘門一起放掉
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
     * @param owner 場次的擁有權。逾時時由閘門接手，等那一包做完才放掉（§BCAST-KEEPALIVE）；等到了就不留。
     *        這時場次可能在廣播執行緒上解構，呼叫端要先把不能在那裡解構的成員（broadcast_ref）放掉。
     * @return true＝等到了；false＝逾時（仍標成關閉，之後的封包都會丟；呼叫端記 log）。沒登記過也回 true。
     */
    bool close(const void *key, std::chrono::milliseconds timeout, std::shared_ptr<const void> owner = {}) {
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
      if (!got) {
        g->keep = std::move(owner);  // 只有解構 gate_t 的人會再碰它，這裡手上還有一個 g，不會同時發生
      }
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
