// SPDX-License-Identifier: GPL-3.0-only
// 第 2a 階段：每個 VkDevice 一份狀態（State）。DXVK／Wine 會先建探測裝置再建正式裝置，同一個行程也可能同時有好幾個裝置。
//   dispatchable handle（VkDevice、VkQueue、VkCommandBuffer）開頭的第一個指標是 loader 的分派表，同一個裝置底下都相同，
//   拿它當鍵就能從任何一個 handle 找到狀態；VkInstance 與 VkPhysicalDevice 同理找到 instance。
//   進入點一律經過 Ent<> 包裝：先把 t_dev 指到這個 handle 的狀態，再進原本的 hook。程式裡的 g 就是 *t_dev。
//   State 不釋放（背景執行緒可能還在收尾），裝置關掉時只從表裡移除。
struct InstInfo {
  VkInstance inst = VK_NULL_HANDLE;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkLayerCreateDevice create = nullptr;
  PFN_vkLayerDestroyDevice destroy = nullptr;
  std::string app, engine;
  bool has_surf_maint1 = false;
  bool keep = false;  // §DUAL-BFAIL：底下還有留到行程結束的第二張卡裝置，不可以往下銷毀
};
std::mutex g_reg_mu;
std::unordered_map<void *, InstInfo> g_insts;
std::unordered_map<void *, State *> g_devs;
std::atomic<uint64_t> g_reg_gen {1};
std::atomic<int> g_dev_no {0};
InstInfo g_last_inst;

template <class H>
void *disp_key(H h) {
  return h ? *(void **) h : nullptr;
}

template <class H>
InstInfo inst_of(H h) {
  std::lock_guard lk(g_reg_mu);
  auto it = g_insts.find(disp_key(h));
  return it != g_insts.end() ? it->second : g_last_inst;
}

State *dev_by_key(void *key) {
  thread_local void *ck = nullptr;
  thread_local State *cs = nullptr;
  thread_local uint64_t cg = 0;
  uint64_t gen = g_reg_gen.load(std::memory_order_acquire);
  if (key == ck && cg == gen && cs) return cs;
  std::lock_guard lk(g_reg_mu);
  auto it = g_devs.find(key);
  if (it == g_devs.end()) return nullptr;
  ck = key;
  cs = it->second;
  cg = gen;
  return cs;
}

struct DevScope {
  State *old;
  explicit DevScope(State *s) : old(t_dev) { t_dev = s ? s : &g_none; }
  ~DevScope() { t_dev = old; }
};

// 停頓診斷：VIPLE_MIRROR_SLOW_MS=<毫秒> 時，任何一個進入點（含它在裡面等鎖、等第二張卡、叫驅動的時間）超過這個值就印一行。
int slow_ms_cfg() {
  static const int v = [] { const char *e = vcfg("VIPLE_MIRROR_SLOW_MS"); return e && e[0] ? atoi(e) : 0; }();
  return v;
}
void slow_note(const char *fn, uint64_t d) {
  static std::atomic<int> lines {0};
  if (lines.fetch_add(1) > 6000) return;
  char nm[72] = "?";
  if (const char *p = strrchr(fn, '=')) {
    p += 2;
    size_t n = strcspn(p, ";]");
    if (n >= sizeof nm) n = sizeof nm - 1;
    memcpy(nm, p, n);
    nm[n] = 0;
  }
  char th[32] = {};
  pthread_getname_np(pthread_self(), th, sizeof th);
  timespec w {};
  clock_gettime(CLOCK_REALTIME, &w);
  tm t {};
  vos::local_time(w.tv_sec, &t);
  logfmt("SLOW %s %.1fms 結束於 %02d:%02d:%02d.%03ld 執行緒=%s", nm, (double) d / 1e6, t.tm_hour, t.tm_min, t.tm_sec, w.tv_nsec / 1000000, th);
}
struct SlowScope {
  const char *fn;
  uint64_t lim, t0;
  SlowScope(const char *f, int ms) : fn(f), lim((uint64_t) ms * 1000000ull), t0(ms ? now_ns() : 0) {}
  ~SlowScope() {
    if (!lim) return;
    const uint64_t d = now_ns() - t0;
    if (d > lim) slow_note(fn, d);
  }
};

template <auto Fn>
struct Ent;
template <class R, class H, class... A, R(VKAPI_PTR *Fn)(H, A...)>
struct Ent<Fn> {
  static VKAPI_ATTR R VKAPI_CALL call(H h, A... a) {
    DevScope sc(dev_by_key(disp_key(h)));
    SlowScope slow(__PRETTY_FUNCTION__, slow_ms_cfg());
    return Fn(h, a...);
  }
};

// 統計檔一個行程、一個裝置一份：<VIPLE_MIRROR_STATS>.<pid>-<第幾個裝置>
std::string stats_path() {
  const char *p = vcfg("VIPLE_MIRROR_STATS");
  if (!p || !p[0]) return "";
  return std::string(p) + "." + std::to_string(getpid()) + "-" + std::to_string(g.devno);
}
