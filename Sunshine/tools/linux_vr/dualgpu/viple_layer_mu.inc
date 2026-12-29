// SPDX-License-Identifier: GPL-3.0-only
// 第 2b 階段：裝置狀態的鎖。每個 draw 都要進來好幾次，pthread 的遞迴鎖太貴，而且送出那條執行緒拿著鎖抄資料時會擋住錄製。
// 分成兩層，順序一定是外層 → 內層：
//   外層（遞迴）：送出、讀回、記憶體、物件生命週期。
//   內層：錄製熱路徑（descriptor set、綁定、draw）用到的表。熱路徑只拿內層。
//   一般的 hook 兩層都拿（lock／unlock）。表的插入與刪除一定兩層都拿著；只讀的話拿任一層都可以。
//   送出、等待這類又久又不碰熱路徑表的，拿到之後用 drop_inner() 放掉內層，錄製就不會被擋。
// 持有內層的熱路徑不可以再去拿外層。
// §DUAL-WD（2026-12-14）：卡住看門狗用的「每條執行緒一格」。平常只做幾個 relaxed 寫入（進出 hook、搶不到鎖時），
// 看門狗執行緒（viple_layer_wd.inc）每 250 ms 讀一次：某條執行緒在同一次進入點停超過 2 秒、或等鎖／等佇列超過 2 秒，
// 才記一次 log。格子不回收（執行緒很少換）；用完了大家共用最後一格（記的資料不準，但不會壞）。
struct WdSlot {
  std::atomic<long> tid {0};
  std::atomic<int> id {0};  // 目前在哪個進入點（B8eTrace 的編號；0＝不在 layer 的進入點裡）
  std::atomic<const char *> name {nullptr};
  std::atomic<uint64_t> t0 {0};  // 這次進入的時間
  std::atomic<uint32_t> seq {0};  // 每進入一次 +1（看門狗用它分辨「同一次」）
  std::atomic<const void *> wobj {nullptr};  // 正在等的東西（鎖、佇列）
  std::atomic<const char *> wwhat {nullptr};
  std::atomic<uint64_t> wt0 {0};
  int depth = 0;  // 巢狀進入的深度（只有自己這條執行緒讀寫）
};
constexpr int kWdSlots = 192;
inline WdSlot g_wd_slots[kWdSlots + 1];
inline std::atomic<int> g_wd_nslots {0};
inline thread_local WdSlot *t_wd = nullptr;
inline WdSlot *wd_me() {
  WdSlot *s = t_wd;
  if (__builtin_expect(s != nullptr, 1)) return s;
  const int i = g_wd_nslots.fetch_add(1, std::memory_order_relaxed);
  s = &g_wd_slots[i < kWdSlots ? i : kWdSlots];
  s->tid.store(vos::tid_now(), std::memory_order_relaxed);
  t_wd = s;
  return s;
}
// 慢路徑的等待（搶不到鎖、等錄製佇列）：記下在等什麼、從什麼時候開始。巢狀時只記最外層
struct WdWait {
  WdSlot *s = nullptr;
  WdWait(const char *what, const void *obj) {
    WdSlot *m = wd_me();
    if (m->wobj.load(std::memory_order_relaxed)) return;
    s = m;
    s->wwhat.store(what, std::memory_order_relaxed);
    s->wt0.store(now_ns(), std::memory_order_relaxed);
    s->wobj.store(obj, std::memory_order_release);
  }
  ~WdWait() {
    if (s) s->wobj.store(nullptr, std::memory_order_release);
  }
};

struct SpinMu {  // 沒人搶時一次 cmpxchg＋一次普通寫入；搶不到先自旋再用 futex 睡（有逾時，漏掉喚醒最多晚 0.1 ms）
  std::atomic<int> v {0}, waiters {0};
  std::atomic<uint64_t> wait_ns {0}, wait_n {0};  // 等鎖的總時間（只在搶不到時才量）
  std::atomic<long> holder {0};  // §DUAL-WD：目前持有的執行緒（看門狗印「誰拿著鎖」用）
  void lock() {
    int e = 0;
    if (v.compare_exchange_strong(e, 1, std::memory_order_acquire)) {
      holder.store(wd_me()->tid.load(std::memory_order_relaxed), std::memory_order_relaxed);
      return;
    }
    uint64_t t0 = now_ns();
    slow();
    holder.store(wd_me()->tid.load(std::memory_order_relaxed), std::memory_order_relaxed);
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
    WdWait wdw("lock", this);  // §DUAL-WD：自旋完還搶不到，才記「在等這把鎖」
    waiters.fetch_add(1);
    for (;;) {
      e = 0;
      if (v.compare_exchange_strong(e, 1, std::memory_order_acquire)) break;
      vos::futex_wait((int *) &v, 1, 100000);
    }
    waiters.fetch_sub(1);
  }
  void unlock() {
    holder.store(0, std::memory_order_relaxed);
    v.store(0, std::memory_order_release);
    if (waiters.load(std::memory_order_relaxed) > 0) vos::futex_wake((int *) &v);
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
    // §THREAD-WAIT（內層 Lock）：量「等外層鎖」這一段，跟 SpinMu::lock() 搶不到時才量
    // wait_ns 是同一種量法——拿鎖之前取一次時間、拿到之後把差加進累計——只是記到這條
    // 執行緒的列上。已經在量內層（Bq／WaitB）時不重複記，和其餘內層互斥。
    // tw_table() 第一次建表可能讀設定，所以要在真正拿 outer.lock() 之前呼叫（這裡還沒持有外層鎖）。
    viple_dual_thread_wait::Table &tw = tw_table();
    viple_dual_thread_wait::Row *tw_row = tw.enabled() ? tw.me() : nullptr;
    const bool tw_timing = tw_row && tw_row->inside_depth.load(std::memory_order_relaxed) == 0;
    const uint64_t tw_t0 = tw_timing ? tw.now_ns() : 0;
    outer.lock();
    owner.store(&t_mu_id, std::memory_order_relaxed);
    depth = 1;
    has_inner = false;
    if (tw_timing) tw.add_to_row(tw_row, TwKind::Lock, tw.now_ns() - tw_t0);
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
