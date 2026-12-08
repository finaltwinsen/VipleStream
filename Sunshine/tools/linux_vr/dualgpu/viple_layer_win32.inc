// SPDX-License-Identifier: GPL-3.0-only
// §VR-DUALGPU-WIN（2026-12-08，異色瞳 Windows 化 W4）Linux 專屬的 viple_layer_dirty.inc 與 viple_layer_prof.inc 在 Windows 的對應。
// 在 viple_layer.cpp 的匿名命名空間裡、跟那兩個檔同一個位置被引入，提供同樣的名稱（wp_reg／wp_scan／g_wp、prof_thread／prof_dump）。
//
// ── 髒頁追蹤：寫入監看（MEM_WRITE_WATCH＋GetWriteWatch）──
// 跟 Linux 的 userfaultfd 非同步寫保護＋PAGEMAP_SCAN 是同一個用途：每筆提交只比對「上次掃過之後 CPU 寫過的頁」，不必整塊 memcmp。
//   - 影子要在配置時就帶 MEM_WRITE_WATCH（vos::shadow_alloc(n, true)，s1b_ensure_shadow 的 sh）；wp_reg() 只確認那塊真的有。
//   - wp_scan() 用 GetWriteWatch(WRITE_WATCH_FLAG_RESET)：列出寫過的頁、同時把它們的狀態清掉（之後的寫入下次一定看得到），
//     等於 PAGEMAP_SCAN 的 PM_SCAN_WP_MATCHING。相鄰的頁併成一段。
//   - 代價：系統要逐頁看 PTE 的 dirty 位元，掃描時間跟「範圍大小」成正比（不是跟寫過的頁數）；寫入本身不會多一次缺頁
//     （跟 Linux 的寫保護不同：寫保護下每頁第一次寫會多一次核心處理）。實測數字見 W4 報告。
//   - 跟 Linux 一樣的限制：只看得到 CPU 寫入；GPU 寫主機可見記憶體不會被標成寫過。
//   - VIPLE_MIRROR_NOWP=1 或確認失敗就退回整塊比對。
//
// ── 行程內取樣（VIPLE_MIRROR_PROF）──
// Linux 用 SIGPROF＋執行緒 CPU 計時器；Windows 沒有對應的做法，這裡只記一行「不支援」。

struct WpCtx {
  const char *name = "write-watch";  ///< 統計行（s1b_stats_lines）用的機制名稱
  bool tried = false, ok = false;
  std::atomic<uint64_t> scans {0}, scan_ns {0}, pages {0}, fail {0};  // §LOCK-PRESCAN：送出時在鎖外掃，計數要原子
};
static WpCtx g_wp;

bool wp_reg(void *p, size_t n) {
  if (!g_wp.tried) {
    g_wp.tried = true;
    const char *e = vcfg("VIPLE_MIRROR_NOWP");
    g_wp.ok = !(e && e[0] == '1');
    logfmt("髒頁追蹤：%s", g_wp.ok ? "寫入監看（MEM_WRITE_WATCH＋GetWriteWatch）" : "用不了，退回整塊 memcmp");
  }
  if (!g_wp.ok || !p || !n) return false;
  // 不重設、只問一頁：這塊不是帶 MEM_WRITE_WATCH 配置的話會失敗（ERROR_INVALID_PARAMETER）
  PVOID one[1];
  ULONG_PTR cnt = 1;
  ULONG gran = 0;
  if (GetWriteWatch(0, p, n, one, &cnt, &gran) != 0) {
    static std::atomic<int> warned {0};
    if (warned++ < 4) logfmt("髒頁追蹤：影子 %p（%zu 位元組）沒有寫入監看，這塊整段比對", p, n);
    return false;
  }
  return true;
}

// 列出 [lo,hi) 裡寫過的頁（位移，已夾進範圍），並清掉它們的寫入狀態。失敗回 false（呼叫端整段比對）。
bool wp_scan(void *base, uint64_t lo, uint64_t hi, std::vector<std::pair<uint64_t, uint64_t>> &out) {
  thread_local PVOID v[512];  // §LOCK-PRESCAN：送出時在鎖外掃，可能跟 Flush／Unmap 同時進來，每條執行緒一份
  uint64_t t0 = now_ns(), b = (uint64_t) (uintptr_t) base;
  uint64_t start = b + (lo & ~4095ull);
  const uint64_t end = b + ((hi + 4095) & ~4095ull);
  while (start < end) {
    ULONG_PTR cnt = 512;
    ULONG gran = 0;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (PVOID) (uintptr_t) start, (SIZE_T) (end - start), v, &cnt, &gran) != 0 || gran == 0) {
      g_wp.fail++;
      return false;
    }
    for (ULONG_PTR i = 0; i < cnt; i++) {
      const uint64_t pg = (uint64_t) (uintptr_t) v[i];
      uint64_t p = std::max<uint64_t>(pg - b, lo), q = std::min<uint64_t>(pg + gran - b, hi);
      if (q > p) {
        if (!out.empty() && out.back().second == p) out.back().second = q;
        else out.push_back({p, q});
      }
      g_wp.pages++;
    }
    if (cnt < 512) break;
    start = (uint64_t) (uintptr_t) v[cnt - 1] + gran;  // 陣列滿了：從最後一頁之後接著掃（已回報的頁已經清掉）
  }
  g_wp.scans++;
  g_wp.scan_ns += now_ns() - t0;
  return true;
}

// ── §SCAN-PAR（2026-12-09）送出時的鎖外掃描分給幾條輔助執行緒一起做 ──
// GetWriteWatch 的時間跟範圍大小成正比（host 的 E5-2667 v4 約 1.8 ms/GB，沒寫過的頁一樣要看；不 RESET、只問一頁也一樣貴，
// 所以沒有便宜的「這塊有沒有寫過」可以先問）。桌球 240 Hz 每幀約 3.5 次送出、每次掃約 280 MB、一次約 0.5 ms，全壓在 dxvk-submit。
// 不同的配置（各自一個 VAD）可以平行掃；同一個 VAD 切段平行效果差（核心裡每個 VAD 有自己的鎖），所以工作照「塊」交錯排。
// host 微型量測（5 塊 × 60 MB）：單執行緒 530 us；輔助執行緒醒著時 4 條 115 us，睡著才叫醒只剩 300 us 上下（喚醒要 100 us 以上）。
// 所以 QueueSubmit2 一進來（還沒拿鎖）先叫醒（wp_pool_prewarm），讓它們短暫自旋等工作；做完再自旋一小段接同一幀的下一筆送出，
// 之後就睡（WaitOnAddress），不會一直佔著核心。
//   - 輔助執行緒只碰呼叫端給的影子指標／範圍／各自的結果陣列（呼叫端已釘住、不會被釋放），不碰 g／t_dev、不拿鎖、不寫 log。
//   - wp_scan_par 回來之前，每一個工作一定都做完了（沒有逾時）：之後才 RESET 的頁不會沒人抄。
//   - 同時只有一個呼叫端用這組執行緒；另一個裝置剛好同時要掃就自己一條一條掃（結果一樣）。
//   - VIPLE_MIRROR_SCAN_THREADS=0 關掉（全部在送出執行緒上掃，跟 bd3ba697 一樣）；VIPLE_MIRROR_SCAN_SPIN_US 調自旋長度。
struct WpJob {
  void *base = nullptr;
  uint64_t lo = 0, hi = 0;
  size_t tag = 0;  // 呼叫端用：屬於哪一塊
  bool ok = false;
  std::vector<std::pair<uint64_t, uint64_t>> rgs;
};
struct WpBatch {
  WpJob *jobs = nullptr;
  size_t n = 0;
  uint64_t t0 = 0;
  std::atomic<size_t> next {0}, done {0};
  std::atomic<uint64_t> first_helper_ns {0};
};
struct WpPool {
  std::mutex use;                      // 一次一個呼叫端
  std::atomic<uint32_t> seq {0};       // 喚醒序號（WaitOnAddress 等它變）
  std::atomic<WpBatch *> cur {nullptr};
  std::atomic<int> inside {0};         // 正在看 cur 的輔助執行緒數：呼叫端等它歸零才讓 batch 離開堆疊
  std::atomic<uint64_t> warm_until {0};
  std::atomic<bool> started {false};
  std::once_flag once;
  int nthreads = 0;
  uint64_t spin_ns = 400000;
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
    b->done.fetch_add(1, std::memory_order_release);  // 結果（ok、rgs）在這之前寫好
  }
}

static void wp_helper_loop() {
  pthread_setname_np(pthread_self(), "viple-scan");
  uint32_t seen = g_wpp.seq.load(std::memory_order_acquire);
  for (;;) {
    for (int k = 0;; k++) {
      const uint32_t s = g_wpp.seq.load(std::memory_order_acquire);
      if (s != seen) {
        seen = s;
        break;
      }
      if ((k & 63) != 63 || now_ns() < g_wpp.warm_until.load(std::memory_order_relaxed)) {
        YieldProcessor();
        continue;
      }
      WaitOnAddress(&g_wpp.seq, &seen, sizeof seen, INFINITE);
    }
    g_wpp.inside.fetch_add(1, std::memory_order_seq_cst);
    if (WpBatch *b = g_wpp.cur.load(std::memory_order_seq_cst)) wp_batch_run(b, true);
    g_wpp.inside.fetch_sub(1, std::memory_order_seq_cst);
  }
}

static bool wp_pool_start() {
  std::call_once(g_wpp.once, [] {
    const char *e = vcfg("VIPLE_MIRROR_SCAN_THREADS");
    const unsigned hc = std::thread::hardware_concurrency();
    int n = e && *e ? atoi(e) : 3;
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
  WakeByAddressAll(&g_wpp.seq);
}

// 掃 n 個工作（各自寫自己的 ok／rgs）。回來時每一個都做完了
void wp_scan_par(WpJob *jobs, size_t n) {
  auto serial = [&] {
    for (size_t i = 0; i < n; i++) jobs[i].ok = wp_scan(jobs[i].base, jobs[i].lo, jobs[i].hi, jobs[i].rgs);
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
  WakeByAddressAll(&g_wpp.seq);
  wp_batch_run(&b, false);
  // 輔助執行緒手上還在做的工作：等到全部做完（工作一個 100 us 上下；被搶走 CPU 就讓出時間片）
  for (int k = 0; b.done.load(std::memory_order_acquire) < n; k++) {
    if (k < 20000) YieldProcessor();
    else SwitchToThread();
  }
  g_wpp.cur.store(nullptr, std::memory_order_seq_cst);
  for (int k = 0; g_wpp.inside.load(std::memory_order_seq_cst) != 0; k++) {  // 已經拿到 b 指標、還沒放手的
    if (k < 20000) YieldProcessor();
    else SwitchToThread();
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

void prof_thread() {
  static const char *want = vcfg("VIPLE_MIRROR_PROF");
  if (!want || !want[0]) return;
  static std::atomic<bool> said {false};
  if (!said.exchange(true)) logf("取樣：Windows 版沒有行程內取樣（VIPLE_MIRROR_PROF 不生效）");
}

void prof_dump() {}
