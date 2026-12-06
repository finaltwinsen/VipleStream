// SPDX-License-Identifier: GPL-3.0-only
// 第 2b 階段：行程內的取樣（這台的 perf_event_paranoid 不准一般使用者用 perf）。VIPLE_MIRROR_PROF=<執行緒名稱開頭>（例如 dxvk-cs）才啟動。
// 那條執行緒第一次進 vkBeginCommandBuffer 時開一個「只算這條執行緒 CPU 時間」的計時器，每 0.5 ms 記一次程式位置；
// 關裝置時把 (模組, 位移) 的次數寫成 <VIPLE_MIRROR_STATS>.prof，離線用 addr2line 對回原始碼（例如 addr2line -f -C -e <.so> <位移>）。
struct ProfRing {
  std::atomic<uint32_t> n {0};
  void *pc[1 << 17];
};
static ProfRing *g_prof = nullptr;
__attribute__((no_stack_protector)) static void prof_sig(int, siginfo_t *, void *uc) {
  ProfRing *p = g_prof;  // 可能打斷 PE 那一側的程式碼：不碰 TLS、不呼叫任何函式
  if (!p) return;
  uint32_t i = p->n.fetch_add(1, std::memory_order_relaxed);
  if (i < (1u << 17)) p->pc[i] = (void *) ((ucontext_t *) uc)->uc_mcontext.gregs[REG_RIP];
}
void prof_thread() {
  static const char *want = getenv("VIPLE_MIRROR_PROF");
  if (!want || !want[0]) return;
  thread_local bool done = false;
  if (done) return;
  done = true;
  char nm[32] = {};
  pthread_getname_np(pthread_self(), nm, sizeof nm);
  if (strncmp(nm, want, strlen(want)) != 0) return;
  if (!g_prof) g_prof = new ProfRing;
  struct sigaction sa {};
  sa.sa_sigaction = prof_sig;
  sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
  sigaction(SIGPROF, &sa, nullptr);
  sigevent se {};
  se.sigev_notify = SIGEV_THREAD_ID;
  se.sigev_signo = SIGPROF;
  se._sigev_un._tid = (pid_t) syscall(SYS_gettid);
  timer_t t;
  if (timer_create(CLOCK_THREAD_CPUTIME_ID, &se, &t) != 0) return;
  itimerspec it {{0, 500000}, {0, 500000}};
  timer_settime(t, 0, &it, nullptr);
  logfmt("取樣：執行緒 %s", nm);
}
void prof_dump() {
  if (!g_prof) return;
  uint32_t n = std::min<uint32_t>(g_prof->n.load(), 1u << 17);
  std::map<std::pair<std::string, uint64_t>, uint32_t> m;
  for (uint32_t i = 0; i < n; i++) {
    Dl_info di {};
    if (dladdr(g_prof->pc[i], &di) && di.dli_fname) m[{di.dli_fname, (uint64_t) ((char *) g_prof->pc[i] - (char *) di.dli_fbase)}]++;
    else m[{"?", 0}]++;
  }
  std::string s = "total " + std::to_string(n) + "\n";
  char b[64];
  for (auto &kv : m) {
    snprintf(b, sizeof b, " 0x%llx %u\n", (unsigned long long) kv.first.second, kv.second);
    s += kv.first.first + b;
  }
  if (FILE *f = fopen((stats_path() + ".prof").c_str(), "w")) {
    fputs(s.c_str(), f);
    fclose(f);
  }
}
