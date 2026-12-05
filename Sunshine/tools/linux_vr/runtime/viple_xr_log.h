// §LINUX-VR runtime 的 log：一律交給背景執行緒寫 stderr，遊戲的執行緒只把字串放進佇列。
//
// 為什麼：Proton 把遊戲行程的 stderr 接到一個 log 檔（PROTON_LOG_DIR）。那個檔在機械硬碟的 ext4 上時，
// 日誌 commit 或回寫進行中的一次 write() 會被核心擋 0.1～1.2 秒（執行緒狀態 D）。原本每 5 秒一行的統計是在
// xrEndFrame 裡直接 fprintf＋fflush，被擋的就是遊戲交幀的那條執行緒，整個遊戲跟著停住、而且成串發生
// （2026-12-05 用 stall_log 抓到：`state=D syscall=1(write) fd=2`，停頓每次都緊接在統計行之後）。
//
// 佇列有上限（筆數與位元組），滿了就丟掉並計數，寫入執行緒追上後補一行「丟了幾筆」。
// fork 出來的子行程沒有寫入執行緒（也可能繼承到鎖著的 mutex），在那裡改成直接寫。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include <errno.h>
#include <unistd.h>

namespace viple_xr {

  struct LogQueue {
    std::mutex mu;
    std::condition_variable cv, idle;
    std::deque<std::string> q;
    size_t bytes = 0;
    bool started = false, busy = false;
    pid_t owner = 0;
    uint64_t dropped = 0, reported = 0;
  };

  constexpr size_t kLogMaxLines = 4096, kLogMaxBytes = 4u << 20;

  inline LogQueue &log_queue() {
    static LogQueue *p = new LogQueue;  // 故意不釋放：行程結束時寫入執行緒可能還在用
    return *p;
  }

  inline void log_write_all(const char *p, size_t n) {
    while (n) {
      const ssize_t w = write(2, p, n);
      if (w <= 0) {
        if (w < 0 && errno == EINTR) continue;
        return;
      }
      p += w;
      n -= (size_t) w;
    }
  }

  inline void log_writer() {
    LogQueue &L = log_queue();
    for (;;) {
      std::deque<std::string> take;
      uint64_t lost = 0;
      {
        std::unique_lock lk(L.mu);
        L.busy = false;
        if (L.q.empty()) L.idle.notify_all();
        L.cv.wait(lk, [&] { return !L.q.empty(); });
        take.swap(L.q);
        L.bytes = 0;
        L.busy = true;
        lost = L.dropped - L.reported;
        L.reported = L.dropped;
      }
      if (lost) {
        char b[96];
        const int n = snprintf(b, sizeof(b), "[VIPLE-XR-RT] log queue was full, dropped %llu lines\n", (unsigned long long) lost);
        log_write_all(b, (size_t) n);
      }
      for (const std::string &s : take) log_write_all(s.data(), s.size());
    }
  }

  // 一行 log（不必帶換行）。不會阻塞呼叫端。
  inline void log_line(const char *s) {
    std::string line(s);
    line.push_back('\n');
    LogQueue &L = log_queue();
    const pid_t me = getpid();
    if (L.owner != 0 && L.owner != me) {  // fork 出來的子行程：沒有寫入執行緒，鎖的狀態也不可信
      log_write_all(line.data(), line.size());
      return;
    }
    std::lock_guard lk(L.mu);
    if (!L.started) {
      L.started = true;
      L.owner = me;
      std::thread(log_writer).detach();
    }
    if (L.q.size() >= kLogMaxLines || L.bytes + line.size() > kLogMaxBytes) {
      L.dropped++;
      return;
    }
    L.bytes += line.size();
    L.q.push_back(std::move(line));
    L.cv.notify_one();
  }

  // 等佇列寫完（收尾時用），最多等 timeout_ms。
  inline void log_flush(int timeout_ms) {
    LogQueue &L = log_queue();
    if (L.owner != getpid()) return;
    std::unique_lock lk(L.mu);
    L.idle.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return L.q.empty() && !L.busy; });
  }

}  // namespace viple_xr
