// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-WD（2026-12-14）：卡住看門狗。一直開著（不必 VIPLE_MIRROR_TRACE），只在出事時寫 log。
//
// 背景：host 上雙卡開 Tiny Flock 偶爾卡死在第一幀（遊戲執行緒在 layer 裡畫第一幀時停住，之後一行 log 都沒有），
// 原本的 B8e 診斷要 VIPLE_MIRROR_TRACE=1 才開、20 秒門檻、只記一個全域的「最後進入的 hook」（多執行緒會互蓋），
// Windows 又沒有背蹤，所以抓不到是誰卡在哪。
//
// 做法：
//   - 每條執行緒一格（viple_layer_mu.inc 的 WdSlot）：B8eTrace 標過的進入點記「在哪、從何時」；搶不到鎖（SpinMu 自旋完）、
//     等錄製佇列（Bq::wait、佇列滿）記「在等什麼、從何時」。鎖記持有者的執行緒 id；第二張卡的錄製 worker 記正在做的那一筆。
//   - 看門狗執行緒每 250 ms 讀一次：同一次進入或同一次等待超過 2 秒就記一組 log（之後 10、30、120 秒再各記一次），
//     恢復時記停了多久。內容：卡住的執行緒與進入點、等的東西、g.mu 外層／內層與錄製佇列鎖的持有者（以及持有者在哪個進入點）、
//     錄製佇列的進度與 worker 正在做的那一筆、其他在 layer 裡的執行緒；Windows 另外暫停相關的執行緒抓一行堆疊摘要
//     （vos::stack_line），Linux 列每條執行緒的 state／wchan。
//   - 整個行程 5 秒沒有任何 layer 呼叫、也沒有人卡在 layer 裡（卡在 layer 外，例如 runtime 或遊戲自己）時，記一次
//     全部執行緒的堆疊（每個行程最多 3 次）。
// 讀的是別條執行緒的 atomic 與數字，不拿 g.mu（看門狗不可以被它要診斷的鎖擋住）。裝置在 g_wd_mu 底下登記／註銷，
// DestroyDevice 先註銷再拆，看門狗讀 State 時拿著 g_wd_mu，不會讀到拆掉的裝置。
std::mutex g_wd_mu;
State *g_wd_dev = nullptr;  // 受 g_wd_mu 保護（最後一個開始兩張卡錄製的裝置；行程內可能不只一個，見 g_wd_devs）
constexpr int kWdDevs = 4;
State *g_wd_devs[kWdDevs] = {};  // 受 g_wd_mu 保護：開過錄製佇列的每個裝置（遊戲的、runtime 自己的…），回報時每個都看
std::atomic<bool> g_wd_thr {false};
uint8_t g_wd_stk[64 * 1024];  // 只有看門狗執行緒用

const char *wd_obj_name(State *, const void *o, char *b, size_t n) {
  if (!o) return "-";
  for (int i = 0; i < kWdDevs; i++) {
    State *st = g_wd_devs[i];
    if (!st) continue;
    const char *nm = nullptr;
    if (o == &st->mu.outer) nm = "g.mu 外層";
    else if (o == &st->mu.inner) nm = "g.mu 內層";
    else if (st->bq && o == (const void *) st->bq) nm = "第二張卡錄製佇列";
    else if (st->bq && o == (const void *) &st->bq->mu) nm = "錄製佇列的鎖";
    if (nm) {
      snprintf(b, n, "裝置%d %s", i, nm);
      return b;
    }
  }
  snprintf(b, n, "%p", o);
  return b;
}
WdSlot *wd_slot_of(long tid) {
  if (!tid) return nullptr;
  const int n = std::min(g_wd_nslots.load(), kWdSlots);
  for (int i = 0; i < n; i++)
    if (g_wd_slots[i].tid.load(std::memory_order_relaxed) == tid) return &g_wd_slots[i];
  return nullptr;
}
std::string wd_where(WdSlot *s, uint64_t now) {
  if (!s) return "（沒有格子）";
  char b[320];
  const int id = s->id.load(std::memory_order_acquire);
  const char *nm = s->name.load(std::memory_order_relaxed);
  const void *wo = s->wobj.load(std::memory_order_acquire);
  int o = 0;
  if (id) o += snprintf(b + o, sizeof b - o, "在 %s(%d) %.1f s", nm ? nm : "?", id, (double) (now - s->t0.load(std::memory_order_relaxed)) / 1e9);
  else o += snprintf(b + o, sizeof b - o, "不在 layer 的進入點");
  if (wo) {
    const char *w = s->wwhat.load(std::memory_order_relaxed);
    o += snprintf(b + o, sizeof b - o, "，等 %s %.1f s", w ? w : "?", (double) (now - s->wt0.load(std::memory_order_relaxed)) / 1e9);
    // 等的是一把 SpinMu（WdWait("lock", this)）：直接帶出那把鎖和它的持有者，不必猜是哪個裝置的哪把鎖
    if (w && strcmp(w, "lock") == 0 && o > 0 && (size_t) o < sizeof b) {
      char nb[32];
      const char *nm2 = g_wd_dev ? wd_obj_name(g_wd_dev, wo, nb, sizeof nb) : "?";
      snprintf(b + o, sizeof b - o, "（%s，持有者 tid=%ld）", nm2, static_cast<const SpinMu *>(wo)->holder.load(std::memory_order_relaxed));
    }
  }
  return b;
}
// 這條執行緒在等的鎖的持有者（不是在等鎖就回 0）
long wd_wait_holder(WdSlot *s) {
  if (!s) return 0;
  const void *wo = s->wobj.load(std::memory_order_acquire);
  const char *w = s->wwhat.load(std::memory_order_relaxed);
  return wo && w && strcmp(w, "lock") == 0 ? static_cast<const SpinMu *>(wo)->holder.load(std::memory_order_relaxed) : 0;
}
void wd_stack(long tid, const char *who) {
  const std::string l = vos::stack_line(tid, g_wd_stk, sizeof g_wd_stk, 24);
  if (!l.empty()) logfmt("[VIPLE-WD]   堆疊 %s tid=%ld %s", who, tid, l.c_str());
}
void wd_bq_line(State *st) {
  Bq *q = st->bq;
  if (!q) {
    logf("[VIPLE-WD]   錄製佇列：沒開");
    return;
  }
  char fn[200] = "-";
  if (void *r = q->cur_run.load(std::memory_order_relaxed)) {
    vos::ModInfo mi {};
    if (vos::module_of(r, &mi) && mi.base) snprintf(fn, sizeof fn, "%s+0x%llx", mi.file ? (strrchr(mi.file, '/') ? strrchr(mi.file, '/') + 1 : (strrchr(mi.file, '\\') ? strrchr(mi.file, '\\') + 1 : mi.file)) : "?", (unsigned long long) ((char *) r - (char *) mi.base));
    else snprintf(fn, sizeof fn, "%p", r);
  }
  logfmt("[VIPLE-WD]   錄製佇列：已寫 %llu 已公布 %llu 已做完 %llu（還有 %llu 位元組）worker tid=%ld 睡著=%d 正在做=%s 佇列滿等過 %llu 次｜佇列鎖持有=%ld",
    (unsigned long long) q->w.load(std::memory_order_relaxed), (unsigned long long) q->head.load(std::memory_order_relaxed), (unsigned long long) q->tail.load(std::memory_order_relaxed),
    (unsigned long long) (q->w.load(std::memory_order_relaxed) - q->tail.load(std::memory_order_relaxed)), q->wtid.load(), q->sleeping.load(), fn, (unsigned long long) q->n_full,
    q->mu.holder.load(std::memory_order_relaxed));
}
// 一組卡住的 log。primary＝卡住那條執行緒的格子（quiet＝整個行程沒動靜時為 nullptr）
void wd_report(State *st, WdSlot *primary, const char *why, uint64_t now) {
  char ob[32];
  if (primary) {
    const void *wo = primary->wobj.load(std::memory_order_acquire);
    logfmt("[VIPLE-WD] %s：tid=%ld %s（等的東西＝%s）", why, primary->tid.load(), wd_where(primary, now).c_str(), wd_obj_name(st, wo, ob, sizeof ob));
  } else logfmt("[VIPLE-WD] %s", why);
  long ho = 0, hi = 0;
  for (int d = 0; d < kWdDevs; d++) {
    State *sd = g_wd_devs[d];
    if (!sd) continue;
    const long o2 = sd->mu.outer.holder.load(std::memory_order_relaxed), i2 = sd->mu.inner.holder.load(std::memory_order_relaxed);
    if (sd == st || o2 || i2) {  // 主要那個裝置一律印；其他裝置有人拿著鎖才印
      logfmt("[VIPLE-WD]   裝置%d g.mu 外層 持有=%ld（%s）等的=%d｜內層 持有=%ld（%s）等的=%d｜送出中=%d 幀=%llu present=%llu", d, o2, o2 ? wd_where(wd_slot_of(o2), now).c_str() : "-",
        sd->mu.outer.waiters.load(), i2, i2 ? wd_where(wd_slot_of(i2), now).c_str() : "-", sd->mu.inner.waiters.load(), (int) sd->in_submit.load(), (unsigned long long) g_mp.frame.load(),
        (unsigned long long) sd->present_calls);
      wd_bq_line(sd);
    }
    if (!ho) ho = o2;
    if (!hi) hi = i2;
  }
  const int n = std::min(g_wd_nslots.load(), kWdSlots);
  for (int i = 0; i < n; i++) {
    WdSlot &s = g_wd_slots[i];
    if (&s == primary || (!s.id.load(std::memory_order_acquire) && !s.wobj.load(std::memory_order_acquire))) continue;
    logfmt("[VIPLE-WD]   另一條執行緒 tid=%ld %s", s.tid.load(), wd_where(&s, now).c_str());
  }
#if defined(_WIN32)
  long done[8] = {};
  int nd = 0;
  auto one = [&](long tid, const char *who) {
    if (!tid) return;
    for (int i = 0; i < nd; i++)
      if (done[i] == tid) return;
    if (nd < 8) done[nd++] = tid;
    wd_stack(tid, who);
  };
  if (primary) one(primary->tid.load(), "卡住的");
  one(wd_wait_holder(primary), "它等的鎖的持有者");
  one(ho, "外層持有者");
  one(hi, "內層持有者");
  if (st->bq) {
    one(st->bq->mu.holder.load(std::memory_order_relaxed), "佇列鎖持有者");
    one(st->bq->wtid.load(), "錄製 worker");
  }
  if (!primary) {  // 整個行程沒動靜：每條執行緒都看（最多 48 條）
    int k = 0;
    vos::each_thread([&](const char *tid, const char *comm, char, const char *) {
      if (k++ >= 48) return;
      const long t = atol(tid);
      const std::string l = vos::stack_line(t, g_wd_stk, sizeof g_wd_stk, 16);
      logfmt("[VIPLE-WD]   執行緒 %s（%s）%s", tid, comm, l.c_str());
    });
  }
#else
  b8e_thread_dump("[VIPLE-WD]  ");
#endif
}

void wd_loop() {
  pthread_setname_np(pthread_self(), "viple-wd");
  struct Seen {
    uint32_t seq = 0;  // 回報過的那一次進入
    uint64_t wt0 = 0;  // 回報過的那一次等待
    int stage = 0;
    uint64_t last_ms = 0;  // 最後看到還卡著時停了多久
    bool active = false;
  };
  static Seen seen[kWdSlots];
  static const uint64_t kStage[] = {2000, 10000, 30000, 120000};
  uint64_t act_last = 0, act_t = 0;
  bool quiet_done = false;
  int quiet_n = 0;
  for (;;) {
    usleep(250000);
    std::lock_guard wl(g_wd_mu);
    State *st = g_wd_dev;
    if (!st) {
      act_t = 0;
      continue;
    }
    const uint64_t now = now_ns();
    const int n = std::min(g_wd_nslots.load(), kWdSlots);
    uint64_t act = st->bq ? st->bq->tail.load(std::memory_order_relaxed) : 0;
    bool anyone_in = false;
    for (int i = 0; i < n; i++) {
      WdSlot &s = g_wd_slots[i];
      Seen &z = seen[i];
      const uint32_t seq = s.seq.load(std::memory_order_relaxed);
      act += seq;
      const int id = s.id.load(std::memory_order_acquire);
      const void *wo = s.wobj.load(std::memory_order_acquire);
      if (id || wo) anyone_in = true;
      const uint64_t t0 = s.t0.load(std::memory_order_relaxed), wt0 = s.wt0.load(std::memory_order_relaxed);
      const uint64_t e_ms = id && now > t0 ? (now - t0) / 1000000 : 0;
      const uint64_t w_ms = wo && now > wt0 ? (now - wt0) / 1000000 : 0;
      const uint64_t ms = std::max(e_ms, w_ms);
      // 同一次：進入點沒換（seq 一樣）而且等待沒換（wt0 一樣或沒在等）
      if (z.active && wo && !z.wt0 && seq == z.seq) z.wt0 = wt0;  // 同一次進入裡開始等：還是同一次
      const bool same = z.active && seq == z.seq && (!wo || wt0 == z.wt0);
      if (z.active && (!same || ms == 0)) {
        logfmt("[VIPLE-WD] 恢復：tid=%ld 停了至少 %.1f s 之後繼續（%s）", s.tid.load(), (double) z.last_ms / 1000.0, id ? "換了進入點或等待" : "離開 layer 的進入點");
        z = Seen {};
      }
      if (ms < kStage[0]) continue;
      if (!z.active) z.active = true, z.seq = seq, z.wt0 = wo ? wt0 : 0, z.stage = 0;
      z.last_ms = ms;
      if (z.stage < 4 && ms >= kStage[z.stage]) {
        while (z.stage < 4 && ms >= kStage[z.stage]) z.stage++;
        char why[96];
        snprintf(why, sizeof why, "卡住 %.1f s（第 %d 次回報）", (double) ms / 1000.0, z.stage);
        wd_report(st, &s, why, now);
      }
    }
    // 整個行程沒有 layer 呼叫（卡在 layer 外）
    if (act != act_last || anyone_in) {
      act_last = act;
      act_t = now;
      quiet_done = false;
    } else if (act_t && !quiet_done && quiet_n < 3 && now - act_t >= 5000000000ull) {
      quiet_done = true;
      quiet_n++;
      wd_report(st, nullptr, "整個行程 5 秒沒有任何 layer 呼叫、也沒有執行緒卡在 layer 裡（停在 layer 外，或遊戲本來就沒在畫）", now);
    } else if (!act_t) act_t = now;
  }
}

// 這個裝置開始兩張卡都錄（bq_start；持有 g.mu）：看門狗開始看它
void wd_register() {
  std::lock_guard wl(g_wd_mu);
  g_wd_dev = t_dev;
  for (int i = 0; i < kWdDevs; i++)
    if (g_wd_devs[i] == t_dev) break;
    else if (!g_wd_devs[i]) {
      g_wd_devs[i] = t_dev;
      break;
    }
  if (!g_wd_thr.exchange(true)) {
    std::thread(wd_loop).detach();
    logf("[VIPLE-WD] 卡住看門狗開始（進入點或等鎖超過 2 秒才記）");
  }
}
// DestroyDevice 一開始（拆任何東西之前）
void wd_unregister() {
  std::lock_guard wl(g_wd_mu);
  for (int i = 0; i < kWdDevs; i++)
    if (g_wd_devs[i] == t_dev) g_wd_devs[i] = nullptr;
  if (g_wd_dev == t_dev) {
    g_wd_dev = nullptr;
    for (int i = 0; i < kWdDevs && !g_wd_dev; i++) g_wd_dev = g_wd_devs[i];
  }
}
