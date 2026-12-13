/**
 * @file src/tray_apply_queue.h
 * @brief 常駐圖示更新的排隊與專用套用執行緒（§REVIEW-1213 U057#2）。
 *
 * 舊做法：背景執行緒（串流開始／停止、配對、更新檢查）持 s_tray_mtx 呼叫 tray_update，
 * 而 tray_update 會同步等托盤執行緒（Linux 是 g_main_context_invoke＋條件變數，
 * Windows 是 SendMessage）。托盤執行緒若正好在選單回呼裡（檔案傳輸、檢查更新）
 * 也要拿 s_tray_mtx，兩邊互等，常駐圖示與關機一起卡死。呼叫端自己若還拿著別的鎖
 * （例如 stream.cpp 的 running_sessions_mtx），同樣會被拖進去。
 *
 * 新做法：要顯示的內容先複製成一份自帶字串的快照放進佇列（只拿佇列自己的鎖、不等任何人），
 * 由一條專用執行緒在不持任何鎖的情況下逐筆呼叫 tray_update。所有呼叫者（包含托盤執行緒自己的
 * 選單回呼）排隊後立刻返回，誰都不會同步等托盤執行緒。
 */
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace system_tray {

  template<class Op>
  class apply_worker_t {
  public:
    using apply_fn = std::function<void(Op &)>;

    explicit apply_worker_t(apply_fn apply):
        apply_(std::move(apply)) {}

    ~apply_worker_t() {
      stop();
    }

    apply_worker_t(const apply_worker_t &) = delete;
    apply_worker_t &operator=(const apply_worker_t &) = delete;

    /**
     * 排一筆（只拿佇列的鎖，不會等托盤執行緒）。第一次呼叫時才開套用執行緒。
     * 外層若要讓「改狀態＋排隊」的順序一致，可以在自己的鎖裡呼叫 post。
     * @return false 表示執行緒開不起來或已停止，這筆被丟掉。
     */
    bool post(Op op) {
      std::lock_guard<std::mutex> lg(mu_);
      if (stopped_) {
        return false;
      }
      if (!thread_.joinable()) {
        try {
          thread_ = std::thread([this] {
            run();
          });
        } catch (...) {
          return false;
        }
      }
      q_.push_back(std::move(op));
      cv_.notify_one();
      return true;
    }

    /** 測試用：佇列裡還沒開始套用的筆數。 */
    std::size_t pending() {
      std::lock_guard<std::mutex> lg(mu_);
      return q_.size();
    }

    /**
     * 停止並 join（測試與正常解構用）。套用中的那一筆若永遠不返回，join 會等下去，
     * 所以行程內的靜態實例改用 detach_on_exit()。
     */
    void stop() {
      std::thread t;
      {
        std::lock_guard<std::mutex> lg(mu_);
        stopped_ = true;
        cv_.notify_all();
        t = std::move(thread_);
      }
      if (t.joinable()) {
        if (t.get_id() == std::this_thread::get_id()) {
          t.detach();
        } else {
          t.join();
        }
      }
    }

    /** 行程結束前呼叫：不再接新的、不等套用執行緒（它可能卡在已停止的托盤 loop 上）。 */
    void detach_on_exit() {
      std::lock_guard<std::mutex> lg(mu_);
      stopped_ = true;
      q_.clear();
      cv_.notify_all();
      if (thread_.joinable()) {
        thread_.detach();
      }
    }

  private:
    void run() {
      for (;;) {
        Op cur;
        {
          std::unique_lock<std::mutex> lk(mu_);
          cv_.wait(lk, [this] {
            return stopped_ || !q_.empty();
          });
          if (stopped_ && q_.empty()) {
            return;
          }
          cur = std::move(q_.front());
          q_.pop_front();
        }
        // 不持任何鎖套用：這裡可能同步等托盤執行緒。
        try {
          apply_(cur);
        } catch (...) {
          // 一筆失敗不影響後面的
        }
      }
    }

    apply_fn apply_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Op> q_;
    std::thread thread_;
    bool stopped_ = false;
  };

}  // namespace system_tray
