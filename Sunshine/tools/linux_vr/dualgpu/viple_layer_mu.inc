// SPDX-License-Identifier: GPL-3.0-only
// 第 2b 階段：裝置狀態的鎖。每個 draw 都要進來好幾次，pthread 的遞迴鎖太貴，而且送出那條執行緒拿著鎖抄資料時會擋住錄製。
// 分成兩層，順序一定是外層 → 內層：
//   外層（遞迴）：送出、讀回、記憶體、物件生命週期。
//   內層：錄製熱路徑（descriptor set、綁定、draw）用到的表。熱路徑只拿內層。
//   一般的 hook 兩層都拿（lock／unlock）。表的插入與刪除一定兩層都拿著；只讀的話拿任一層都可以。
//   送出、等待這類又久又不碰熱路徑表的，拿到之後用 drop_inner() 放掉內層，錄製就不會被擋。
// 持有內層的熱路徑不可以再去拿外層。
struct SpinMu {  // 沒人搶時一次 cmpxchg＋一次普通寫入；搶不到先自旋再用 futex 睡（有逾時，漏掉喚醒最多晚 0.1 ms）
  std::atomic<int> v {0}, waiters {0};
  std::atomic<uint64_t> wait_ns {0}, wait_n {0};  // 等鎖的總時間（只在搶不到時才量）
  void lock() {
    int e = 0;
    if (v.compare_exchange_strong(e, 1, std::memory_order_acquire)) return;
    uint64_t t0 = now_ns();
    slow();
    wait_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
    wait_n.fetch_add(1, std::memory_order_relaxed);
  }
  void slow() {
    int e = 0;
    for (int i = 0; i < 400; i++) {
      __builtin_ia32_pause();
      e = 0;
      if (v.load(std::memory_order_relaxed) == 0 && v.compare_exchange_weak(e, 1, std::memory_order_acquire)) return;
    }
    waiters.fetch_add(1);
    for (;;) {
      e = 0;
      if (v.compare_exchange_strong(e, 1, std::memory_order_acquire)) break;
      timespec ts {0, 100000};
      syscall(SYS_futex, (int *) &v, FUTEX_WAIT_PRIVATE, 1, &ts, nullptr, 0);
    }
    waiters.fetch_sub(1);
  }
  void unlock() {
    v.store(0, std::memory_order_release);
    if (waiters.load(std::memory_order_relaxed) > 0) syscall(SYS_futex, (int *) &v, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  }
};
inline thread_local char t_mu_id;
struct DevMu {
  SpinMu outer, inner;
  std::atomic<void *> owner {nullptr};
  int depth = 0;
  bool has_inner = false;  // 外層持有者才看、才改

  void lock_outer() {
    if (owner.load(std::memory_order_relaxed) == &t_mu_id) {
      depth++;
      return;
    }
    outer.lock();
    owner.store(&t_mu_id, std::memory_order_relaxed);
    depth = 1;
    has_inner = false;
  }
  void take_inner() {
    if (!has_inner) inner.lock(), has_inner = true;
  }
  void drop_inner() {
    if (has_inner) has_inner = false, inner.unlock();
  }
  void lock() {
    lock_outer();
    take_inner();
  }
  void unlock() {
    if (--depth) return;
    drop_inner();
    owner.store(nullptr, std::memory_order_relaxed);
    outer.unlock();
  }
  // 長時間的抄寫中途把鎖讓給正在等的人（只拿外層、深度 1 時才可以）：放掉、等對方拿走、再拿回來
  void yield_outer() {
    if (depth != 1 || has_inner || outer.waiters.load(std::memory_order_relaxed) <= 0) return;
    unlock();
    for (int i = 0; i < 2000 && outer.waiters.load(std::memory_order_relaxed) > 0; i++) __builtin_ia32_pause();
    lock_outer();
  }
  bool try_lock() {
    lock();
    return true;
  }
};
struct HostLock {  // 只拿外層
  DevMu &m;
  explicit HostLock(DevMu &x) : m(x) { m.lock_outer(); }
  ~HostLock() { m.unlock(); }
};
inline thread_local DevMu *t_hot = nullptr;
struct HotLock {  // 只拿內層；同一條執行緒可以重入
  DevMu &m;
  bool own;
  explicit HotLock(DevMu &x) : m(x), own(t_hot != &x && !(x.owner.load(std::memory_order_relaxed) == &t_mu_id && x.has_inner)) {
    if (own) m.inner.lock(), t_hot = &m;
  }
  ~HotLock() {
    if (own) t_hot = nullptr, m.inner.unlock();
  }
};
struct RecLock {  // 錄製用：一般只要內層，full＝兩層都要
  DevMu &m;
  bool full, own = false;
  RecLock(DevMu &x, bool f) : m(x), full(f) {
    if (full) m.lock();
    else if (t_hot != &x && !(x.owner.load(std::memory_order_relaxed) == &t_mu_id && x.has_inner)) m.inner.lock(), t_hot = &m, own = true;
  }
  ~RecLock() {
    if (full) m.unlock();
    else if (own) t_hot = nullptr, m.inner.unlock();
  }
};
