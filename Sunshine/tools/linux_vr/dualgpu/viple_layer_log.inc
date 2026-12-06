// SPDX-License-Identifier: GPL-3.0-only
// 第 1c 階段：layer 的 log 與統計檔一律由背景執行緒寫（佇列＋單一寫入執行緒）。
// 應用程式的執行緒上不可以有同步寫檔：放在機械硬碟上時，日誌 commit 時一次寫入會被擋 0.06～1.6 秒。
// 佇列有上限（筆數與位元組），滿了就丟掉並計數，寫入執行緒追上後印一行「丟了幾筆」。
// 崩潰處理程式（b8e_sigbt 等）仍直接 write(2)，不經這裡。
struct LogJob {
  int kind = 0;  // 0＝stderr、1＝附加到檔案、2＝覆寫檔案
  std::string path, data;
};
struct LogQ {
  std::mutex mu;
  std::condition_variable cv, idle;
  std::deque<LogJob> q;
  size_t bytes = 0;
  bool started = false, busy = false;
  uint64_t total = 0, dropped = 0, reported = 0, qmax = 0;
};
constexpr size_t kLogMaxJobs = 8192, kLogMaxBytes = 256u << 20;

LogQ &lq() {
  static LogQ *p = new LogQ;  // 故意不釋放：行程結束時背景執行緒可能還在用
  return *p;
}

void log_write_all(int fd, const char *p, size_t n) {
  while (n) {
    ssize_t w = write(fd, p, n);
    if (w <= 0) {
      if (w < 0 && errno == EINTR) continue;
      return;
    }
    p += w;
    n -= (size_t) w;
  }
}

void log_thread() {
  LogQ &L = lq();
  for (;;) {
    std::deque<LogJob> take;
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
      char b[128];
      int n = snprintf(b, sizeof b, "[VIPLE-MIRROR] %d log 佇列滿過，丟掉 %llu 筆\n", (int) getpid(), (unsigned long long) lost);
      log_write_all(2, b, (size_t) n);
    }
    for (auto &j : take) {
      if (j.kind == 0) {
        log_write_all(2, j.data.data(), j.data.size());
        continue;
      }
      int fd = open(j.path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (j.kind == 1 ? O_APPEND : O_TRUNC), 0644);
      if (fd < 0) continue;
      log_write_all(fd, j.data.data(), j.data.size());
      close(fd);
    }
  }
}

void log_push(int kind, std::string path, std::string data) {
  LogQ &L = lq();
  {
    std::lock_guard lk(L.mu);
    L.total++;
    if (L.q.size() >= kLogMaxJobs || L.bytes + data.size() > kLogMaxBytes) {
      L.dropped++;
      return;
    }
    L.bytes += data.size();
    L.q.push_back({kind, std::move(path), std::move(data)});
    if (L.q.size() > L.qmax) L.qmax = L.q.size();
    if (!L.started) {
      L.started = true;
      std::thread(log_thread).detach();
    }
  }
  L.cv.notify_one();
}

// 只在關裝置（收場）時用：等背景寫完，最多 ms 毫秒
void log_flush(int ms) {
  LogQ &L = lq();
  std::unique_lock lk(L.mu);
  if (!L.started) return;
  L.idle.wait_for(lk, std::chrono::milliseconds(ms), [&] { return L.q.empty() && !L.busy; });
}

void logf(const char *s) {
  char h[48];
  snprintf(h, sizeof h, "[VIPLE-MIRROR] %d ", (int) getpid());
  std::string line(h);
  line += s;
  line += '\n';
  log_push(0, {}, std::move(line));
}
