// SPDX-License-Identifier: GPL-3.0-only
// 第 1c 階段：影子的髒頁追蹤（userfaultfd 的非同步寫保護＋PAGEMAP_SCAN，Linux 6.7 起，不需要特權）。
// DXVK 會把數十到數百 MiB 的主機可見記憶體一直映射著；每筆提交整塊 memcmp（256 MiB 約 40 ms）做不下去，
// 改成只比對「上次掃過之後寫過的頁」（掃 256 MiB 約 0.1～0.2 ms）。掃描會同時把那些頁重新上寫保護，之後的寫入下次一定看得到。
// 建不起來（舊核心、被擋）或設 VIPLE_MIRROR_NOWP=1 就退回整塊 memcmp。
// §LOCK-PRESCAN（2026-12-29）：跟 Windows 共用 viple_layer.cpp 的 s1b_prescan／viple_layer_scan_par.inc，
// 送出時在鎖外多執行緒掃（page_region 緩衝放堆疊、統計改原子；pagemap fd 可多執行緒同時 ioctl）。
struct WpCtx {
  const char *name = "pagemap";  ///< 統計行（s1b_stats_lines）用的機制名稱
  int uffd = -1, pm = -1;
  bool tried = false, ok = false;
  std::atomic<uint64_t> scans {0}, scan_ns {0}, pages {0}, fail {0};  // §LOCK-PRESCAN：送出時在鎖外掃，計數要原子
};
static WpCtx g_wp;

bool wp_reg(void *p, size_t n) {
  if (!g_wp.tried) {
    g_wp.tried = true;
    const char *e = vcfg("VIPLE_MIRROR_NOWP");
    if (!(e && e[0] == '1')) {
      g_wp.uffd = (int) syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
      uffdio_api a {};
      a.api = UFFD_API;
      a.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
      g_wp.pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
      g_wp.ok = g_wp.uffd >= 0 && g_wp.pm >= 0 && ioctl(g_wp.uffd, UFFDIO_API, &a) == 0;
    }
    logfmt("髒頁追蹤：%s", g_wp.ok ? "非同步寫保護＋PAGEMAP_SCAN" : "用不了，退回整塊 memcmp");
  }
  if (!g_wp.ok) return false;
  uffdio_register r {};
  r.range.start = (uintptr_t) p;
  r.range.len = (n + 4095) & ~(size_t) 4095;
  r.mode = UFFDIO_REGISTER_MODE_WP;
  return ioctl(g_wp.uffd, UFFDIO_REGISTER, &r) == 0;
}

// 列出 [lo,hi) 裡寫過的頁（位移，已夾進範圍），並重新上寫保護。失敗回 false（呼叫端整段比對）。
bool wp_scan(void *base, uint64_t lo, uint64_t hi, std::vector<std::pair<uint64_t, uint64_t>> &out) {
  // §LOCK-PRESCAN：送出時在鎖外掃，多條執行緒可能同時進來。放堆疊（12 KB），不可以用 thread_local：
  // layer 用 initial-exec 的 TLS，額度只有一兩 KB，超過就整個載入失敗（build.sh 會擋）
  page_region v[512];
  uint64_t t0 = now_ns(), b = (uint64_t) (uintptr_t) base;
  pm_scan_arg s {};
  s.size = sizeof s;
  s.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
  s.start = b + (lo & ~4095ull);
  s.end = b + ((hi + 4095) & ~4095ull);
  s.vec = (uint64_t) (uintptr_t) v;
  s.vec_len = 512;
  s.category_mask = s.return_mask = PAGE_IS_WRITTEN;
  while (s.start < s.end) {
    long k = ioctl(g_wp.pm, PAGEMAP_SCAN, &s);
    if (k < 0) {
      if (errno == EINTR) continue;
      g_wp.fail.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    for (long i = 0; i < k; i++) {
      uint64_t p = std::max<uint64_t>(v[i].start - b, lo), q = std::min<uint64_t>(v[i].end - b, hi);
      if (q > p) out.push_back({p, q});
      g_wp.pages.fetch_add((v[i].end - v[i].start) / 4096, std::memory_order_relaxed);
    }
    s.start = s.walk_end;
  }
  g_wp.scans.fetch_add(1, std::memory_order_relaxed);
  g_wp.scan_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
  return true;
}

#include "viple_layer_scan_par.inc"  // §SCAN-PAR：鎖外掃描的輔助執行緒池（Windows／Linux 共用）
