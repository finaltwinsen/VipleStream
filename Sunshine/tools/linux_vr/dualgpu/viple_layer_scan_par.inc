// SPDX-License-Identifier: GPL-3.0-only
// §SCAN-PAR（2026-12-09）：送出時的鎖外髒頁掃描分給幾條輔助執行緒一起做（Windows／Linux 共用）。
// 呼叫端已釘住影子、放掉外層鎖才進來；輔助執行緒只碰工作指到的位址與各自的結果陣列，不拿鎖、不寫 log。
//   - wp_scan_par 回來之前每個工作一定都做完（沒有逾時），之後才 RESET 的頁不會沒人抄。
//   - 等待先短自旋（<20 µs），之後用 futex／WaitOnAddress 睡，不長時間吃 CPU。
//   - VIPLE_MIRROR_SCAN_THREADS=0 關掉（全部在呼叫端上掃）；VIPLE_MIRROR_SCAN_SPIN_US 調自旋長度。
struct WpJob {
  void *base = nullptr;
  uint64_t lo = 0, hi = 0;
  size_t tag = 0;  // 呼叫端用：屬於哪一塊
  bool ok = false;
  std::vector<std::pair<uint64_t, uint64_t>> rgs;
  // §DUAL-READBACK 工作 2：掃到髒頁後順便在鎖外比對影子與 last，記下真的不同的 4 KB 塊
  void *last = nullptr;
  std::mutex *snap_mu = nullptr;
  bool compare = false;
  std::vector<uint64_t> blocks;
  uint64_t cmp_bytes = 0;
};

static void wp_compare_job(WpJob &w) {
  w.blocks.clear();
  w.cmp_bytes = 0;
  if (!w.compare || !w.ok || !w.last || !w.snap_mu) return;
  const uint64_t B = viple_dual_cmp::kBlock;
  std::vector<uint64_t> ids;
  for (auto &r : w.rgs) {
    const uint64_t a = std::max(w.lo, r.first), b = std::min(w.hi, r.second);
    if (b <= a) continue;
    const uint64_t f = a / B, l = (b - 1) / B;
    for (uint64_t id = f; id <= l; id++) {
      ids.push_back(id);
      if (id == UINT64_MAX / B) break;
    }
  }
  if (ids.empty()) return;
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  const auto *sh = static_cast<const uint8_t *>(w.base);
  const auto *ls = static_cast<const uint8_t *>(w.last);
  for (uint64_t id : ids) {
    uint64_t a = 0, b = 0;
    if (!viple_dual_cmp::block_bounds(id, w.lo, w.hi, a, b, B)) continue;
    bool diff = false;
    {
      // 鎖外比對只讀影子與 last；layer 在 prescan_busy > 0 時改這兩個緩衝也拿同一把鎖（不拿 g.mu）
      std::lock_guard<std::mutex> lk(*w.snap_mu);
      diff = viple_dual_cmp::any_difference(sh + a, ls + a, b - a);
    }
    w.cmp_bytes += b - a;
    if (diff) w.blocks.push_back(id);
  }
}
struct WpBatch {
  WpJob *jobs = nullptr;
  size_t n = 0;
  uint64_t t0 = 0;
  std::atomic<size_t> next {0};
  std::atomic<int> done {0};
  std::atomic<uint64_t> first_helper_ns {0};
};
struct WpPool {
  std::mutex use;                      // 一次一個呼叫端
  std::atomic<uint32_t> seq {0};       // 喚醒序號（futex 等它變）
  std::atomic<WpBatch *> cur {nullptr};
  std::atomic<int> inside {0};         // 正在看 cur 的輔助執行緒數：呼叫端等它歸零才讓 batch 離開堆疊
  std::atomic<uint64_t> warm_until {0};
  std::atomic<bool> started {false};
  std::once_flag once;
  int nthreads = 0;
#if defined(_WIN32)
  uint64_t spin_ns = 400000;  // Windows 原本的 400 µs 自旋，維持既有行為
#else
  uint64_t spin_ns = 15000;   // Linux 只用不到 20 µs 的短自旋，之後就睡在 futex
#endif
  // 統計（PRESCAN-STAT）
  std::atomic<uint64_t> batches {0}, jobs {0}, helper_jobs {0}, lag_ns {0}, lag_n {0}, busy_serial {0};
};
static WpPool g_wpp;

static void wp_batch_run(WpBatch *b, bool helper) {
  for (size_t j; (j = b->next.fetch_add(1, std::memory_order_relaxed)) < b->n;) {
    if (helper) {
      uint64_t z = 0;
      if (b->first_helper_ns.load(std::memory_order_relaxed) == 0) b->first_helper_ns.compare_exchange_strong(z, now_ns());
      g_wpp.helper_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    WpJob &w = b->jobs[j];
    w.ok = wp_scan(w.base, w.lo, w.hi, w.rgs);
    if (w.ok) wp_compare_job(w);
    if (b->done.fetch_add(1, std::memory_order_release) + 1 == (int) b->n) vos::futex_wake_all((int *) &b->done);  // 結果（ok、rgs、blocks）在這之前寫好
  }
}

static void wp_helper_loop() {
  pthread_setname_np(pthread_self(), "viple-scan");
  uint32_t seen = g_wpp.seq.load(std::memory_order_acquire);
  for (;;) {
    for (;;) {
      const uint32_t s = g_wpp.seq.load(std::memory_order_acquire);
      if (s != seen) {
        seen = s;
        break;
      }
      // 先短自旋（Linux 預設 15 µs、Windows 沿用原本 400 µs）；自旋結束還是沒工作就用 futex 睡
      const uint64_t spin_lim = g_wpp.warm_until.load(std::memory_order_relaxed);
      for (int k = 0;; k++) {
        if (g_wpp.seq.load(std::memory_order_acquire) != seen) break;
        if ((k & 63) == 63 && now_ns() >= spin_lim) {
          vos::futex_wait((int *) &g_wpp.seq, (int) seen, 1000000000L);
          k = 0;
          if (g_wpp.seq.load(std::memory_order_acquire) != seen) break;
          if (now_ns() >= spin_lim) continue;
        }
        __builtin_ia32_pause();
      }
      if (g_wpp.seq.load(std::memory_order_acquire) != seen) continue;
    }
    g_wpp.inside.fetch_add(1, std::memory_order_seq_cst);
    if (WpBatch *b = g_wpp.cur.load(std::memory_order_seq_cst)) wp_batch_run(b, true);
    if (g_wpp.inside.fetch_sub(1, std::memory_order_seq_cst) == 1) vos::futex_wake_all((int *) &g_wpp.inside);
  }
}

static bool wp_pool_start() {
  std::call_once(g_wpp.once, [] {
    const char *e = vcfg("VIPLE_MIRROR_SCAN_THREADS");
    const unsigned hc = std::thread::hardware_concurrency();
#if defined(_WIN32)
    const int def = 3;
#else
    // PAGEMAP_SCAN 每筆才約 0.1 ms，而且重新上寫保護要動整個行程的頁表：4 核實測在呼叫端自己掃 76 fps，
    // 用一條輔助執行緒 58、三條 55
    const int def = 0;
#endif
    int n = e && *e ? atoi(e) : def;
    if (hc) n = std::min<int>(n, (int) hc / 2 - 1);  // 至少留一半的邏輯核心給遊戲
    n = std::max(0, std::min(n, 8));
    if (const char *s = vcfg("VIPLE_MIRROR_SCAN_SPIN_US"); s && *s) g_wpp.spin_ns = (uint64_t) std::max(0, atoi(s)) * 1000;
    vos::pin_self();  // 背景執行緒不可跑到已卸載的程式碼（negotiate 時已經釘過，這裡保險）
    int made = 0;
    for (int i = 0; i < n; i++) {
      try {
        std::thread(wp_helper_loop).detach();
        made++;
      } catch (...) {
        break;
      }
    }
    g_wpp.nthreads = made;
    g_wpp.started.store(true, std::memory_order_release);
    logfmt("髒頁掃描：送出時用 %d 條輔助執行緒一起掃（自旋 %llu us；VIPLE_MIRROR_SCAN_THREADS=0 關掉）", made, (unsigned long long) (g_wpp.spin_ns / 1000));
  });
  return g_wpp.nthreads > 0;
}

// QueueSubmit2 一進來（還沒拿鎖）呼叫：輔助執行緒已經在用的話先叫醒，等一下的掃描就不用付喚醒延遲。只影響效能
void wp_pool_prewarm() {
  if (!g_wpp.started.load(std::memory_order_acquire) || g_wpp.nthreads <= 0 || !g_wpp.spin_ns) return;
  const uint64_t now = now_ns();
  if (g_wpp.warm_until.load(std::memory_order_relaxed) > now + g_wpp.spin_ns / 2) return;  // 還醒著
  g_wpp.warm_until.store(now + g_wpp.spin_ns, std::memory_order_relaxed);
  g_wpp.seq.fetch_add(1, std::memory_order_release);
  vos::futex_wake_all((int *) &g_wpp.seq);
}

// 掃 n 個工作（各自寫自己的 ok／rgs）。回來時每一個都做完了
void wp_scan_par(WpJob *jobs, size_t n) {
  auto serial = [&] {
    for (size_t i = 0; i < n; i++) {
      jobs[i].ok = wp_scan(jobs[i].base, jobs[i].lo, jobs[i].hi, jobs[i].rgs);
      if (jobs[i].ok) wp_compare_job(jobs[i]);
    }
  };
  if (n < 2 || !wp_pool_start()) return serial();
  std::unique_lock<std::mutex> ul(g_wpp.use, std::try_to_lock);
  if (!ul.owns_lock()) {
    g_wpp.busy_serial.fetch_add(1, std::memory_order_relaxed);
    return serial();
  }
  WpBatch b;
  b.jobs = jobs;
  b.n = n;
  b.t0 = now_ns();
  g_wpp.cur.store(&b, std::memory_order_seq_cst);
  g_wpp.seq.fetch_add(1, std::memory_order_release);
  vos::futex_wake_all((int *) &g_wpp.seq);
  wp_batch_run(&b, false);
  // 輔助執行緒手上還在做的工作：先短自旋，之後睡在 futex 等最後一筆完成
  for (int k = 0;; k++) {
    const int d = b.done.load(std::memory_order_acquire);
    if (d >= (int) n) break;
    if (k < 64) __builtin_ia32_pause();
    else vos::futex_wait((int *) &b.done, d, 1000000000L);
  }
  g_wpp.cur.store(nullptr, std::memory_order_seq_cst);
  for (int k = 0;; k++) {  // 已經拿到 b 指標、還沒放手的
    const int x = g_wpp.inside.load(std::memory_order_seq_cst);
    if (x == 0) break;
    if (k < 64) __builtin_ia32_pause();
    else vos::futex_wait((int *) &g_wpp.inside, x, 1000000000L);
  }
  const uint64_t end = now_ns();
  if (g_wpp.spin_ns) g_wpp.warm_until.store(end + g_wpp.spin_ns, std::memory_order_relaxed);  // 同一幀的下一筆送出通常很快就來
  g_wpp.batches.fetch_add(1, std::memory_order_relaxed);
  g_wpp.jobs.fetch_add(n, std::memory_order_relaxed);
  if (const uint64_t f = b.first_helper_ns.load(std::memory_order_relaxed); f > b.t0) {
    g_wpp.lag_ns.fetch_add(f - b.t0, std::memory_order_relaxed);
    g_wpp.lag_n.fetch_add(1, std::memory_order_relaxed);
  }
}
