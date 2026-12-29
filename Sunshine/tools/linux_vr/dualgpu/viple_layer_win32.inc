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

#include "viple_layer_scan_par.inc"  // §SCAN-PAR：鎖外掃描的輔助執行緒池（Windows／Linux 共用）

void prof_thread() {
  static const char *want = vcfg("VIPLE_MIRROR_PROF");
  if (!want || !want[0]) return;
  static std::atomic<bool> said {false};
  if (!said.exchange(true)) logf("取樣：Windows 版沒有行程內取樣（VIPLE_MIRROR_PROF 不生效）");
}

void prof_dump() {}
