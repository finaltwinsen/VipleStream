// SPDX-License-Identifier: GPL-3.0-only
// 一次繪製畫兩眼（single-pass instanced／multiview）的偵查：只記錄，不改任何繪圖行為。
// VIPLE_MIRROR_MVS=1 才開；要搭配 VIPLE_MIRROR_MP=probe（或 1）與 VIPLE_MIRROR_OUT=local。
//
// 記什麼：
//   - shader（vkCreateShaderModule 與 pipeline 的 pStages 直接帶的 SPIR-V）：頂點那一側有沒有寫 gl_Layer／gl_ViewportIndex、
//     有沒有讀 gl_InstanceIndex／gl_ViewIndex、有沒有 gl_ClipDistance；fragment 有沒有讀 gl_Layer／gl_ViewIndex。
//   - pipeline：各 stage 的旗標合在一起，加上 VkPipelineRenderingCreateInfo::viewMask。
//   - draw：直接繪製的 instance 數（成對＝偶數）、間接繪製的次數、當時綁的 pipeline 旗標、這一層繪圖的 layerCount／viewMask。
//   - 每 5 秒一行 MVS-STAT；VIPLE_MIRROR_MPLOG 指定的那幾幀逐筆印 MVS 行。
//   - VIPLE_MIRROR_MVS_DUMP=<目錄>：把會寫 gl_Layer 或讀 gl_ViewIndex 的頂點側 SPIR-V 存檔（最多 24 個，另存 4 個不寫的當對照）。
//
// 旗標（pf）：
//   0x001 頂點側寫 Layer      0x002 頂點側寫 ViewportIndex   0x004 頂點側讀 InstanceIndex   0x008 頂點側讀 ViewIndex
//   0x010 ClipDistance        0x020 CullDistance             0x040 有 geometry stage         0x080 有 tessellation
//   0x100 fragment 讀 Layer   0x200 fragment 讀 ViewIndex    0x400 有看不到內容的 stage       0x800 pipeline 的 viewMask 不是 0

// VIPLE_MIRROR_MVS：沒設＝分眼（MP=1 時；不做逐筆統計）、0＝關、1＝只統計不分眼、2＝分眼＋逐筆統計
void mvs_env() {
  if (g_mvs.on >= 0) return;
  const char *e = vcfg("VIPLE_MIRROR_MVS");
  const char *d = vcfg("VIPLE_MIRROR_MVS_DUMP");
  if (d && d[0]) g_mvs.dump_dir = d;
  int on = 0, split = 1;
  if (e && e[0]) on = (e[0] == '1' || e[0] == '2') ? 1 : 0, split = e[0] == '2' ? 1 : 0;
  if (mp_mode() != 1) split = 0;
  if (const char *x = vcfg("VIPLE_MIRROR_MVS_EYEDUMP")) {
    // 從右邊找兩個冒號：Windows 的目錄帶磁碟代號（D:/…），從左邊切會斷在那裡；不帶磁碟代號的話會落在遊戲所在的磁碟
    const std::string s = x;
    const size_t c2 = s.rfind(':'), c1 = c2 == std::string::npos || c2 == 0 ? std::string::npos : s.rfind(':', c2 - 1);
    unsigned long long a = 0, b = 0;
    if (c1 != std::string::npos && c1 > 0 && sscanf(s.c_str() + c1, ":%llu:%llu", &a, &b) == 2) g_mvs.eyedump_dir = s.substr(0, c1), g_mvs.eyedump_from = a, g_mvs.eyedump_n = b;
    else if (x[0]) logfmt("MVS：VIPLE_MIRROR_MVS_EYEDUMP=%s 看不懂（要 <目錄>:<起始幀>:<幀數>），不傾印", x);
  }
  g_mvs.split = split;
  g_mvs.on = on;
  if (on || split)
    logfmt("MVS：一次繪製畫兩眼——分眼=%d 逐筆統計=%d；SPIR-V 存檔目錄=%s；傾印=%s", split, on, g_mvs.dump_dir.empty() ? "(不存)" : g_mvs.dump_dir.c_str(),
      g_mvs.eyedump_n ? g_mvs.eyedump_dir.c_str() : "(不存)");
}
bool mvs_on() {
  mvs_env();
  return g_mvs.on > 0;
}
bool mvs_need() {
  mvs_env();
  return g_mvs.on > 0 || g_mvs.split > 0;
}

// 回傳旗標；*model 回 execution model（0 vertex、1 tesc、2 tese、3 geometry、4 fragment、5 compute）
uint32_t mvs_scan(const uint32_t *w, size_t n, int *model) {
  *model = -1;
  if (!w || n < 5 || w[0] != 0x07230203) return 0x400;
  bool layer = false, vpi = false, inst = false, vidx = false, clip = false, cull = false;
  for (size_t i = 5; i < n;) {
    const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
    if (!wc || i + wc > n || op == 54) break;  // OpFunction：後面不會再有宣告
    uint32_t b = ~0u;
    if (op == 15 && wc >= 3 && *model < 0) *model = (int) w[i + 1];  // OpEntryPoint
    else if (op == 71 && wc >= 4 && w[i + 2] == 11) b = w[i + 3];    // OpDecorate … BuiltIn
    else if (op == 72 && wc >= 5 && w[i + 3] == 11) b = w[i + 4];    // OpMemberDecorate … BuiltIn
    switch (b) {
      case 9: layer = true; break;
      case 10: vpi = true; break;
      case 43:
      case 6: inst = true; break;
      case 4440: vidx = true; break;
      case 3: clip = true; break;
      case 4: cull = true; break;
      default: break;
    }
    i += wc;
  }
  uint32_t f = 0;
  if (*model == 4) {
    if (layer) f |= 0x100;
    if (vidx) f |= 0x200;
  } else if (*model >= 0 && *model <= 3) {
    if (layer) f |= 0x001;
    if (vpi) f |= 0x002;
    if (inst) f |= 0x004;
    if (vidx) f |= 0x008;
    if (clip) f |= 0x010;
    if (cull) f |= 0x020;
    if (*model == 3) f |= 0x040;
    if (*model == 1 || *model == 2) f |= 0x080;
  }
  return f;
}

void mvs_dump(const uint32_t *w, size_t n, uint32_t f, int model) {
  if (g_mvs.dump_dir.empty() || model < 0 || model > 3) return;
  const bool hot = (f & 0x00b) != 0;
  if (hot ? g_mvs.dumped >= 24 : g_mvs.dumped_plain >= 4) return;
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < n; i++) h = (h ^ w[i]) * 1099511628211ull;
  if (!g_mvs.dump_seen.emplace(h, true).second) return;
  (hot ? g_mvs.dumped : g_mvs.dumped_plain)++;
  char path[600];
  snprintf(path, sizeof path, "%s/mvs_%s_m%d_f%03x_%016llx.spv", g_mvs.dump_dir.c_str(), hot ? "eye" : "plain", model, f, (unsigned long long) h);
  log_push(2, path, std::string((const char *) w, n * 4));
}

uint32_t mvs_code(const uint32_t *w, size_t n) {  // 要拿著 g_mvs.mu
  int model = -1;
  const uint32_t f = mvs_scan(w, n, &model);
  g_mvs.n_mod++;
  if (f & 0x001) g_mvs.n_mod_layer++;
  if (f & 0x008) g_mvs.n_mod_view++;
  mvs_dump(w, n, f, model);
  return f;
}

void mvs_mod_new(uint64_t key, const uint32_t *w, size_t n) {
  std::lock_guard lk(g_mvs.mu);
  const uint32_t f = mvs_code(w, n);
  g_mvs.mod[key] = f;
  // 寫 gl_Layer 的頂點側 shader：留一份內容，建單眼版 pipeline 時改寫（handle 會被重用，不符合的要清掉）
  if (g_mvs.split > 0 && (f & 0x001) && !(f & 0x0c0)) g_mvs.mod_code[key].assign(w, w + n);
  else g_mvs.mod_code.erase(key);
}

uint32_t mvs_pipe_new_f(uint64_t key, const VkGraphicsPipelineCreateInfo &ci) {
  std::lock_guard lk(g_mvs.mu);
  uint32_t f = 0, vm = 0;
  const bool has_stages = !(ci.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) || ci.pStages;
  for (uint32_t i = 0; has_stages && ci.pStages && i < ci.stageCount; i++) {
    const auto &s = ci.pStages[i];
    bool got = false;
    if (s.module) {
      if (auto it = g_mvs.mod.find(K(s.module)); it != g_mvs.mod.end()) f |= it->second, got = true;
    }
    for (auto *n = (const VkBaseInStructure *) s.pNext; n && !got; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
        auto *m = (const VkShaderModuleCreateInfo *) n;
        f |= mvs_code(m->pCode, m->codeSize / 4);
        got = true;
      }
    if (!got) f |= 0x400;
  }
  bool lib = false;
  for (auto *n = (const VkBaseInStructure *) ci.pNext; n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) vm = ((const VkPipelineRenderingCreateInfo *) n)->viewMask;
    else if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
      auto *l = (const VkPipelineLibraryCreateInfoKHR *) n;
      for (uint32_t i = 0; i < l->libraryCount; i++)
        if (auto it = g_mvs.pipe.find(K(l->pLibraries[i])); it != g_mvs.pipe.end()) f |= it->second, lib = true;
    }
  }
  if (vm) f |= 0x800;
  g_mvs.pipe[key] = f;
  g_mvs.n_pipe++;
  if (f & 0x001) g_mvs.n_pipe_layer++;
  if (f & 0x800) g_mvs.n_pipe_view++;
  if (lib) g_mvs.n_pipe_lib++;
  if ((f & 0xa0b) && g_mvs.pipe_logs++ < 60)
    logfmt("MVS pipeline %llx pf=%03x viewMask=%x stages=%u flags=%x%s", (unsigned long long) key, f, vm, ci.stageCount, (unsigned) ci.flags, lib ? " (由 library 組成)" : "");
  return f;
}

uint32_t mvs_pipe_flags(VkPipeline p) {
  std::lock_guard lk(g_mvs.mu);
  auto it = g_mvs.pipe.find(K(p));
  return it == g_mvs.pipe.end() ? 0x400u : it->second;
}

void mvs_stat_tick() {
  const uint64_t now = now_ns();
  uint64_t last = g_mvs.stat_ns.load(std::memory_order_relaxed);
  if (!last) {
    g_mvs.stat_ns.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 5000000000ull || !g_mvs.stat_ns.compare_exchange_strong(last, now)) return;
  const uint64_t f = g_mp.frame.load(), df = f - g_mvs.stat_frame;
  g_mvs.stat_frame = f;
  const uint64_t pc = g.present_calls, dpc = pc - g_mvs.stat_present;
  g_mvs.stat_present = pc;
  uint64_t v[MvsGlobal::kN];
  for (int i = 0; i < MvsGlobal::kN; i++) v[i] = g_mvs.c[i].exchange(0, std::memory_order_relaxed);
  const double d = df ? (double) df : (dpc ? (double) dpc : 1.0);
  uint64_t nm, nml, nmv, np, npl, npv, nplib;
  {
    std::lock_guard lk(g_mvs.mu);
    nm = g_mvs.n_mod, nml = g_mvs.n_mod_layer, nmv = g_mvs.n_mod_view, np = g_mvs.n_pipe, npl = g_mvs.n_pipe_layer, npv = g_mvs.n_pipe_view, nplib = g_mvs.n_pipe_lib;
  }
  logfmt("MVS-STAT %.1fs xr幀=%llu present=%llu | 每幀：RP=%.1f（2層以上=%.1f viewMask=%.1f）draw 直接=%.1f（instance 1=%.1f 偶數=%.1f 其他奇數=%.1f）間接=%.1f | "
         "pipeline 會寫Layer 的 draw=%.1f（其中 instance 偶數=%.1f、間接=%.1f）讀ViewIndex=%.1f ClipDistance=%.1f geometry=%.1f 看不到=%.1f | "
         "2層以上的 RP 裡：draw=%.1f 寫Layer=%.1f 沒寫Layer=%.1f | 累計 shader=%llu（寫Layer %llu、ViewIndex %llu）pipeline=%llu（寫Layer %llu、viewMask %llu、library %llu）",
    (now - last) / 1e9, (unsigned long long) df, (unsigned long long) dpc, v[0] / d, v[1] / d, v[2] / d, v[3] / d, v[4] / d, v[5] / d, v[6] / d, v[7] / d, v[8] / d, v[9] / d, v[10] / d, v[11] / d, v[12] / d,
    v[13] / d, v[14] / d, v[15] / d, v[16] / d, v[17] / d, (unsigned long long) nm, (unsigned long long) nml, (unsigned long long) nmv, (unsigned long long) np, (unsigned long long) npl,
    (unsigned long long) npv, (unsigned long long) nplib);
}

// kind：0 vkCmdDraw、1 vkCmdDrawIndexed、2 間接（或其他產生器包的 draw）
void mvs_draw(Cb *c, uint32_t inst, uint32_t first_inst, int kind) {
  if (!c) return;
  const uint32_t pf = c->mvs_pf;
  auto add = [](int i) { g_mvs.c[i].fetch_add(1, std::memory_order_relaxed); };
  const bool even = kind != 2 && inst >= 2 && (inst & 1) == 0;
  if (kind == 2) add(7);
  else {
    add(3);
    add(inst == 1 ? 4 : (even ? 5 : 6));
  }
  if (pf & 0x001) {
    add(8);
    if (even) add(9);
    if (kind == 2) add(10);
  }
  if (pf & 0x008) add(11);
  if (pf & 0x010) add(12);
  if (pf & 0x040) add(13);
  if (pf & 0x400) add(14);
  if (c->rp_layers >= 2) {
    add(15);
    add((pf & 0x001) ? 16 : 17);
  }
  if (mp_logging())
    logfmt("MVS f=%llu %s cb=%llx pipe=%llx pf=%03x inst=%u first=%u rpLayers=%u viewMask=%x", (unsigned long long) g_mp.frame.load(), kind == 0 ? "D" : kind == 1 ? "DI" : "IND", (unsigned long long) K(c),
      (unsigned long long) K(c->cur_pipe), pf, inst, first_inst, c->rp_layers, c->rp_view_mask);
}

void mvs_rp(Cb *c, const VkRenderingInfo *info) {
  if (!info) return;
  g_mvs.c[0].fetch_add(1, std::memory_order_relaxed);
  if (info->layerCount >= 2) g_mvs.c[1].fetch_add(1, std::memory_order_relaxed);
  if (info->viewMask) g_mvs.c[2].fetch_add(1, std::memory_order_relaxed);
  mvs_stat_tick();
}
