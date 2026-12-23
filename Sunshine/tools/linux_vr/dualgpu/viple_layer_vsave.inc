// SPDX-License-Identifier: GPL-3.0-only
// 第二張卡（GPU B）的顯示記憶體節省（§VRAM-SAVE）。只在多 pass 立體分眼（VIPLE_MIRROR_MP=1、OUT=local）時作用。
// 以前 B 照搬 A 的每一筆配置；B 實際上只畫右眼、陰影等共用的繪圖，用不到的 render target 白佔顯存。
// 三件事各自可以用環境變數關掉（設成 0；預設開）：
//
// 1. 旁觀鏡頭不在 B 畫（VIPLE_MIRROR_VRAM_SPECTATOR）
//    不屬於任何一眼、所有 attachment 都不是眼睛尺寸、而且都是「B 上還沒配置、B 還沒讀過結果」的繪圖層，只送第一張卡；
//    這些 render target 在 B 上不配置。桌面視窗的旁觀鏡頭（遊戲畫給螢幕看的那一份）就是這一類：B 永遠用不到。
//    不用「桌面視窗的尺寸」認：遊戲的視窗 swapchain 要到開始 present 才建（桌球是第 79 幀），那之前旁觀鏡頭早就畫過了。
//    眼睛尺寸在遊戲重開 XR session 的空檔（舊 swapchain 已拿掉、新的還沒建）沿用最近一次的值（見 vs_eye_ext），
//    否則那幾幀旁觀鏡頭會被 B 照畫、整條旁觀鏡頭從此改回兩張卡都畫。
//    安全網（需求驅動）：之後 B 上有東西要讀這些影像（descriptor 取樣、當 attachment 載入、copy 的來源而目的在 B 上有用），
//    就在 B 配置、記 log、這張影像的繪圖層之後改回兩張卡都畫（陰影這類兩眼都要的會走這條，B 只在那一次讀到空內容）。
//    代價：只畫一次、之後一直被 B 讀的內容（例如啟動時烘一次的查找表）B 永遠拿不到，所以 log 會記每一次改回。
//
// 2. render target 延後配置（VIPLE_MIRROR_VRAM_LAZY）
//    專屬配置（dedicated allocation）的 color／depth attachment：B 上先只建影像，不配記憶體、不綁定、不建 view；
//    B 第一次要用（當成 attachment、被取樣、當 copy 的目的）才配置、綁定、建 view，並補一個 UNDEFINED → 當下 layout
//    的 barrier。DXVK 的這類配置每張影像一塊，延後不需要搬內容。延後期間應用程式對它做的 clear（DXVK 建好影像會先清成 0）
//    記下來，配置時在 B 補做；B 從沒畫過的影像本來就沒有內容（和以前一樣），第一次就要 LOAD 的只記數字。
//    同時：只屬於左眼的繪圖層 B 不再 begin（以前 B 會 begin、clear、MSAA resolve，只是不畫 draw），所以只屬於左眼的 RT
//    在 B 不會配。第一幀（還沒看到遊戲把貼圖複製進 XR swapchain，不知道哪張是哪一眼，甚至還不知道眼睛尺寸）B 上還沒配置的
//    繪圖層只在第一張卡畫：B 那一幀的右眼是空的，換來左眼的 RT 不會在第一幀就被配出來。
//    B 上還沒配置的影像：barrier 裡那一筆跳過；copy 的來源還沒配置（B 沒畫過，內容是空的）整筆跳過；
//    copy 的目的只有第一張卡需要（旁觀鏡頭、左眼）整筆跳過；其他情況先配置再照做。
//    B 的配置順序因此和 A 不同步：B 不再照 A 的位址要記憶體（見 vs_no_replay），需要 VIPLE_MIRROR_BDA_DIFF=ignore。
//
// 3. 回報兩張卡中較小的顯示記憶體（VIPLE_MIRROR_VRAM_MINHEAP）
//    vkGetPhysicalDeviceMemoryProperties(2) 與 VK_EXT_memory_budget 回報給應用程式的 device-local heap 大小與 budget，
//    取這張卡與另一張卡（最大的 device-local heap）的較小值。DXVK 依它回報 DXGI 的專用顯存，遊戲不會依大卡選貼圖品質、
//    讓小卡配不出來。只在 VIPLE_MIRROR_SPLIT=viewport 時作用。

bool vs_env_on(const char *name) {
  const char *e = vcfg(name);
  return !(e && e[0] == '0');
}
bool vs_spec_on() {
  static const bool on = [] {
    bool v = vs_env_on("VIPLE_MIRROR_VRAM_SPECTATOR");
    logfmt("[VIPLE-VRAM] 旁觀鏡頭不在第二張卡畫：%s（VIPLE_MIRROR_VRAM_SPECTATOR）", v ? "開" : "關");
    return v;
  }();
  return on;
}
bool vs_lazy_on() {
  static const bool on = [] {
    bool v = vs_env_on("VIPLE_MIRROR_VRAM_LAZY");
    logfmt("[VIPLE-VRAM] 第二張卡的 render target 延後配置、左眼繪圖層不在第二張卡 begin：%s（VIPLE_MIRROR_VRAM_LAZY）", v ? "開" : "關");
    return v;
  }();
  return on;
}
bool vs_minheap_on() {
  static const bool on = vs_env_on("VIPLE_MIRROR_VRAM_MINHEAP");
  return on;
}

// B 上延後配置會讓 B 的位址配置和 A 不同步：之後 B 若照 A 的位址要記憶體（buffer device address 的擷取重播），
// 那個位址在 B 上可能正被延後配置的影像佔著，NVIDIA 驅動遇到這種情況會在 vkAllocateMemory 裡當掉（2026-12-07 實測，
// 實測同一個位置）。所以延後配置只在「兩張卡位址不同也可以」（VIPLE_MIRROR_BDA_DIFF=ignore）時開，
// 而且開的時候 B 的記憶體與 buffer 一律不要求同一個位址。
bool vs_bda_ignore() {
  static const bool v = [] {
    const char *e = vcfg("VIPLE_MIRROR_BDA_DIFF");
    return e && e[0] == 'i';
  }();
  return v;
}
bool vs_no_replay() {
  static int v = -1;
  if (v < 0) {
    const bool want = vs_env_on("VIPLE_MIRROR_VRAM_LAZY") || vs_env_on("VIPLE_MIRROR_VRAM_SPECTATOR");
    v = want && mp_mode() == 1 && vs_bda_ignore();
    if (want && mp_mode() == 1 && !vs_bda_ignore())
      logf("[VIPLE-VRAM] 沒有 VIPLE_MIRROR_BDA_DIFF=ignore：第二張卡要照第一張卡的位址配置記憶體，render target 延後配置與旁觀鏡頭不在 B 畫都不開");
  }
  return v == 1;
}

struct VsGlobal {
  std::atomic<uint64_t> n_pend {0}, kb_pend {0};  // B 上延後、還沒配置的影像
  std::atomic<uint64_t> n_mat {0}, kb_mat {0};    // 延後之後在 B 配置了的影像
  std::atomic<uint64_t> spec_rp {0}, left_rp {0}, warm_rp {0}, revoke {0}, xfer_skip {0}, bar_drop {0}, gen_skip {0}, load_first {0}, mat_fail {0};
  std::atomic<uint64_t> clr_defer {0}, clr_replay {0}, clr_lost {0};
  std::atomic<uint64_t> once_rp {0};  // §DUAL-ONCE：看起來只畫一次、所以兩張卡都照畫的繪圖層
  std::atomic<uint64_t> ph_n {0}, ph_over {0};  // 留下來的綁定放空 descriptor 的次數；一個 set 超過 4 張的次數  // 延後的 clear：記下、配置時補做、配置時沒辦法補（在 render pass 裡配置）
  std::atomic<uint32_t> logs {0}, mat_logs {0}, spec_logs {0}, dbg_logs {0};
  uint32_t stat_n = 0;
};
VsGlobal g_vs;

thread_local Cb *t_vs_c = nullptr;  // 這條執行緒最近在錄的 command buffer（記 log 用：誰讀到旁觀鏡頭的影像）

// §DUAL-TAINT（2026-12-14）：B 這一幀會讀到沒有內容（或不完整）的影像。開場時這類事件集中出現（旁觀鏡頭判斷的影像其實是
// 陰影圖、延後配置的 RT 第一次被讀、clear 補不到），那一幀右眼畫成別的樣子，兩眼對不上。記在正在錄的 command buffer 上，
// 送出時收集、擷取時決定這一幀要不要送（VIPLE_MIRROR_TAINT_DROP，預設開：兩眼都不送，server 沿用上一對）。
enum : uint32_t { kTaintRevoke = 1, kTaintReadEmpty = 2, kTaintLoadFirst = 4, kTaintClrLost = 8, kTaintMatFail = 16, kTaintXferSkip = 32, kTaintWarm = 64, kTaintXfb = 128, kTaintInter = 256 };
thread_local bool t_vs_write = false;  // vs_need 這次是要整張寫（copy 的目的）：不算讀到空內容
void vs_taint(Cb *c, uint32_t why) {
  Cb *w = c ? c : t_vs_c;
  if (w && w->b_recording) w->vs_taint |= why;
  else g_vs_taint_glob.fetch_or(why, std::memory_order_relaxed);
}
void vs_taint_xfb(Cb *c) { vs_taint(c, kTaintXfb); }
std::string vs_taint_names(uint32_t t) {
  static const char *n[] = {"旁觀鏡頭影像改回兩張卡（這次讀到空的）", "延後配置的影像第一次被讀", "第一次當 attachment 就 LOAD", "clear 沒補到", "B 配置失敗", "copy 來源在 B 上沒內容",
    "第一幀 B 不畫", "transform feedback 沒在 B 做", "中間貼圖的眼別猜錯"};
  std::string o;
  for (int i = 0; i < 9; i++)
    if (t & (1u << i)) o += o.empty() ? n[i] : std::string("、") + n[i];
  return o;
}
bool vs_taint_drop_on() {
  static const bool on = [] {
    const char *e = vcfg("VIPLE_MIRROR_TAINT_DROP");
    const bool v = !(e && e[0] == '0');
    logfmt("[VIPLE-DUAL-TAINT] B 用到沒同步內容的那一幀不送：%s（VIPLE_MIRROR_TAINT_DROP）", v ? "開" : "關（只記 log）");
    return v;
  }();
  return on;
}

VkImageAspectFlags vs_aspect(VkFormat f) {
  switch (f) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
  }
}

// 眼睛尺寸＝XR swapchain 的尺寸（runtime 寫在 eye_state 的影像清單）。
// 找不到時用最近一次找到的尺寸：遊戲重開 XR session（桌球在載入完第 98 幀左右 xrDestroySession 再 xrCreateSession）時，
// runtime 先把舊 swapchain 的影像從清單拿掉（eye_remove_images），新的 swapchain 要過幾幀才建。這段空檔以前回「不知道」，
// 旁觀鏡頭的繪圖層就落到「B 照畫」，B begin 時把旁觀鏡頭的 attachment 全部配置並改回兩張卡都畫，之後整條旁觀鏡頭
// （含後處理）一直兩張卡都畫（2026-12-09 host 實測：兩張卡都畫的 draw 每幀 36→125 筆，B 每幀多 1.7 ms）。眼睛尺寸在同一個行程裡不會因為重開 session 而變；
// 真的變了的話，新的 swapchain 一建好這裡就換成新尺寸，空檔裡被當成旁觀鏡頭的眼睛 RT 之後由需求驅動的安全網改回。
std::atomic<uint64_t> g_vs_eye_last {0};  // 最近一次找到的眼睛尺寸（w<<32|h，0＝從沒找到過）
std::atomic<uint32_t> g_vs_eye_stale {0};  // 用到舊尺寸的次數（log 用）
bool vs_eye_ext(uint32_t *w, uint32_t *h) {
  map_eye();
  if (g.eye && (g.eye->flags & kVipleEyeFlagImages) && g.eye->pid == (uint32_t) getpid()) {
    const uint32_t n = std::min(g.eye->sc_count, kVipleEyeMaxImages);
    for (uint32_t i = 0; i < n; i++) {
      auto it = g.images.find(g.eye->sc_image[i]);
      if (it != g.images.end() && it->second.w) {
        *w = it->second.w, *h = it->second.h;
        g_vs_eye_last.store(((uint64_t) *w << 32) | *h, std::memory_order_relaxed);
        return true;
      }
    }
  }
  const uint64_t last = g_vs_eye_last.load(std::memory_order_relaxed);
  if (!last) return false;
  *w = (uint32_t) (last >> 32), *h = (uint32_t) last;
  if (g_vs_eye_stale.fetch_add(1, std::memory_order_relaxed) == 0)
    logfmt("[VIPLE-VRAM] eye_state 暫時沒有 XR swapchain 的影像（重開 XR session？），眼睛尺寸先用最近一次的 %ux%u（第 %llu 幀）", *w, *h, (unsigned long long) g_mp.frame.load());
  return true;
}
bool vs_eye_sized(const Img &im) {
  uint32_t w = 0, h = 0;
  return vs_eye_ext(&w, &h) && im.w == w && im.h == h;
}

// 桌面視窗 swapchain 的代理影像：多 pass 立體分眼時 B 不 present、也不從它擷取（擷取來自 XR swapchain），B 上的內容沒有人用
bool vs_b_dead(const Img &im) { return im.proxy && g_mp.mode == 1; }

// 這張影像現在是不是「只有第一張卡需要」（B 上的 copy／clear 目的可以整筆跳過）
bool vs_aonly(const Img &im) {
  if (im.vs_spec && !im.vs_need) return true;
  return g_mp.mode == 1 && g_mp.verify != 2 && im.mp_tag == 1 && im.layers == 1;
}

// AllocMem：影像專屬的記憶體要不要在 B 先不配。回 true＝已登記延後（B 上這張影像沒有記憶體，Img::b 先藏起來）
bool vs_defer_alloc(uint64_t img_key, VkDeviceSize sz, uint32_t ty) {
  if (g.nvk) return false;  // 延後配置補做 layout／clear 只接在 dynamic rendering 上
  if (mp_mode() != 1 || !g.out_local || g.split_off || !g.dev_b || !vs_no_replay()) return false;
  const bool lazy = vs_lazy_on(), spec = vs_spec_on();
  if (!lazy && !spec) return false;
  auto it = g.images.find(img_key);
  if (it == g.images.end() || !it->second.b || it->second.vs) return false;
  Img &im = it->second;
  if (!(im.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) return false;
  if (im.layers != 1 || im.depth != 1 || im.proxy || mp_is_sc(img_key)) return false;
  // 只開旁觀鏡頭那一項：眼睛尺寸的不延後
  if (!lazy && vs_eye_sized(im)) return false;
  VsLazy &e = g.vs_lazy[img_key];
  e = VsLazy {};
  e.b = im.b;
  e.size = sz;
  e.type = ty;
  im.b = VK_NULL_HANDLE;
  im.vs = 1;
  im.vs_kb = (uint32_t) (sz >> 10);
  g_vs.n_pend++, g_vs.kb_pend += im.vs_kb;
  if (g_vs.logs++ < 60)
    logfmt("[VIPLE-VRAM] B 延後配置 影像 %llx %ux%u fmt=%d s%u usage=0x%x %.1f MB（目前延後 %llu 張 %.1f MB）", (unsigned long long) img_key, im.w, im.h, (int) im.format, (unsigned) im.samples,
      (unsigned) im.usage, (double) sz / 1048576.0, (unsigned long long) g_vs.n_pend.load(), (double) g_vs.kb_pend.load() / 1024.0);
  return true;
}

void vs_note_bind(uint64_t img_key, uint64_t mem_key, VkDeviceSize off) {
  auto it = g.images.find(img_key);
  if (it == g.images.end() || it->second.vs != 1) return;
  auto le = g.vs_lazy.find(img_key);
  if (le == g.vs_lazy.end()) return;
  le->second.mem = mem_key;
  le->second.off = off;
  le->second.bound = true;
}

bool vs_materialize(uint64_t key, const char *why);

// CreateImageView：影像在 B 上還沒配置，view 先記著。回 false＝不延後（呼叫端照原本的方式在 B 建）
bool vs_view_defer(uint64_t view_key, const VkImageViewCreateInfo *ci) {
  auto it = g.images.find(K(ci->image));
  if (it == g.images.end() || it->second.vs != 1) return false;
  auto le = g.vs_lazy.find(K(ci->image));
  if (le == g.vs_lazy.end()) return false;
  VsView v {};
  v.key = view_key;
  v.ci = *ci;
  v.ci.pNext = nullptr;
  for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO) {
      v.usage = *(const VkImageViewUsageCreateInfo *) n;
      v.usage.pNext = nullptr;
      v.has_usage = true;
    } else {
      // 不認得的 pNext：不冒險延後，現在就在 B 配置，view 照原本的方式建
      if (g_vs.logs++ < 60) logfmt("[VIPLE-VRAM] view 帶不認得的 pNext sType=%d：影像 %llx 現在就在 B 配置", (int) n->sType, (unsigned long long) K(ci->image));
      vs_materialize(K(ci->image), "view pNext");
      return false;
    }
  }
  le->second.views.push_back(v);
  return true;
}
void vs_view_gone(uint64_t view_key, uint64_t img_key) {
  auto le = g.vs_lazy.find(img_key);
  if (le == g.vs_lazy.end()) return;
  auto &v = le->second.views;
  std::erase_if(v, [&](const VsView &x) { return x.key == view_key; });
}
void vs_image_gone(uint64_t img_key, Img &im) {
  if (im.vs == 1) {
    auto le = g.vs_lazy.find(img_key);
    if (le != g.vs_lazy.end()) {
      if (le->second.b && g.B.destroy_image) s1b_defer([b = le->second.b] { g.B.destroy_image(g.dev_b, b, nullptr); });
      g.vs_lazy.erase(le);
    }
    g_vs.n_pend--, g_vs.kb_pend -= im.vs_kb;
  } else if (im.vs == 2) {
    g_vs.n_mat--, g_vs.kb_mat -= im.vs_kb;
  }
  im.vs = 0;
}

// 在 B 上配置、綁定、建好延後的 view。呼叫端拿著內層鎖。clr：延後期間記下的 clear（呼叫端負責補做）
bool vs_materialize(uint64_t key, const char *why, VsLazy *clr) {
  auto it = g.images.find(key);
  if (it == g.images.end()) return false;
  Img &im = it->second;
  if (im.vs != 1) return im.b != VK_NULL_HANDLE;
  auto le = g.vs_lazy.find(key);
  if (le == g.vs_lazy.end()) {
    im.vs = 0;
    return false;
  }
  VsLazy &e = le->second;
  auto mm = e.bound ? g.mems.find(e.mem) : g.mems.end();
  if (b_unused()) return false;  // §DUAL-BFAIL：第二張卡不再用了
  if (!e.bound || mm == g.mems.end() || !g.B.alloc_mem || !g.B.bind_img) {
    if (g_vs.mat_fail++ < 8) logfmt("[VIPLE-VRAM] 影像 %llx 要在 B 配置（%s）但還沒綁記憶體或找不到那塊記憶體，B 上這次不用它", (unsigned long long) key, why);
    return false;
  }
  VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  ded.image = e.b;
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.pNext = &ded;
  ai.allocationSize = e.size;
  uint32_t ty = e.type;  // B 上實際用的記憶體型別（放不下改放系統記憶體時會換）
  ai.memoryTypeIndex = ty;
  VkDeviceMemory mb = VK_NULL_HANDLE;
  const uint64_t t0 = now_ns();
  bool spilled = false;
  VkResult br = b_inject_alloc() ? VK_ERROR_OUT_OF_DEVICE_MEMORY : g.B.alloc_mem(g.dev_b, &ai, nullptr, &mb);
  if (br == VK_ERROR_OUT_OF_DEVICE_MEMORY || br == VK_ERROR_OUT_OF_HOST_MEMORY) {
    slow_free_flush(2000);
    if (!b_inject_alloc()) br = g.B.alloc_mem(g.dev_b, &ai, nullptr, &mb);
  }
  if ((br == VK_ERROR_OUT_OF_DEVICE_MEMORY || br == VK_ERROR_OUT_OF_HOST_MEMORY) &&
      !g.nvk && type_flags(g.mem_b, ty) == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && g.B.img_req) {
    // §DUAL-VRAM-RESERVE：B 顯存真的滿時，純 DEVICE_LOCAL 的延後影像改放系統記憶體再配一次，不要馬上停分眼
    VkMemoryRequirements req {};
    g.B.img_req(g.dev_b, e.b, &req);
    const uint32_t spy = viple_dual_memtype::spill_type(g.mem_b, req.memoryTypeBits);
    if (spy != UINT32_MAX) {
      ty = spy;
      ai.memoryTypeIndex = ty;
      spilled = true;
      br = b_inject_alloc() ? VK_ERROR_OUT_OF_DEVICE_MEMORY : g.B.alloc_mem(g.dev_b, &ai, nullptr, &mb);
    }
  }
  if (br == VK_SUCCESS && g.B.bind_img(g.dev_b, e.b, mb, e.off) != VK_SUCCESS) {
    if (g.B.free_mem) g.B.free_mem(g.dev_b, mb, nullptr);
    br = VK_ERROR_UNKNOWN;
  }
  if (br != VK_SUCCESS) {
    vs_taint(nullptr, kTaintMatFail);  // §DUAL-TAINT
    // §DUAL-BFAIL：這張影像右眼要用卻配不出來，之後每一幀都會缺。這裡只拿著內層鎖：立旗標，下一次送出停分眼
    b_fault_raise(br == VK_ERROR_DEVICE_LOST ? BFault::Lost : BFault::NoMemory, "vkAllocateMemory (deferred image)", (int) br);
    if (g_vs.mat_fail++ < 8) logfmt("[VIPLE-VRAM] 影像 %llx 在 B 配置失敗 %d（%.1f MB，%s），B 上這次不用它", (unsigned long long) key, (int) br, (double) e.size / 1048576.0, why);
    return false;
  }
  mm->second.b = mb;
  mm->second.size = e.size;
  mm->second.type_b = ty;
  if (spilled) b_note_spill(e.size);
  im.b = e.b;
  im.vs = 2;
  int nv = 0;
  for (auto &v : e.views) {
    View *vw = g.views.get(v.key);
    if (!vw || !g.B.create_view) continue;
    VkImageViewCreateInfo ci = v.ci;
    ci.image = e.b;
    ci.pNext = v.has_usage ? &v.usage : nullptr;
    if (g.B.create_view(g.dev_b, &ci, nullptr, &vw->b) != VK_SUCCESS) {
      vw->b = VK_NULL_HANDLE;
      miss("vkCreateImageView");
    } else nv++;
  }
  g_vs.n_pend--, g_vs.kb_pend -= im.vs_kb;
  g_vs.n_mat++, g_vs.kb_mat += im.vs_kb;
  if (g_vs.mat_logs++ < 60)
    logfmt("[VIPLE-VRAM] B 配置延後的影像 %llx %ux%u fmt=%d s%u %.1f MB view=%d（%s，第 %llu 幀，%.2f ms；B 上已配 %llu 張 %.1f MB、仍延後 %llu 張 %.1f MB）", (unsigned long long) key, im.w, im.h, (int) im.format,
      (unsigned) im.samples, (double) e.size / 1048576.0, nv, why, (unsigned long long) g_mp.frame.load(), (double) (now_ns() - t0) / 1e6, (unsigned long long) g_vs.n_mat.load(),
      (double) g_vs.kb_mat.load() / 1024.0, (unsigned long long) g_vs.n_pend.load(), (double) g_vs.kb_pend.load() / 1024.0);
  if (clr) clr->clr = e.clr, clr->cc = e.cc, clr->cds = e.cds;
  else if (e.clr) g_vs.clr_lost++, vs_taint(nullptr, kTaintClrLost);
  g.vs_lazy.erase(le);
  return true;
}
bool vs_materialize(uint64_t key, const char *why) { return vs_materialize(key, why, nullptr); }

// B 上要用這張影像（要它的內容或要寫它）：配置；原本當成「只有第一張卡需要」的，記 log、改回兩張卡都畫。
// c／lay：在 B 那條 command buffer 補一個 UNDEFINED → lay 的 barrier（呼叫端保證在 render pass 外）
bool vs_need(uint64_t key, Img &im, const char *why, Cb *c, VkImageLayout lay) {
  if (im.vs != 1) return im.b != VK_NULL_HANDLE;
  // §DUAL-TAINT：B 要讀（不是整張寫、也不是當 attachment）一張 B 上從沒畫過的影像：這一幀 B 讀到空內容
  if (!t_vs_write && strcmp(why, "attachment") != 0) {
    vs_taint(c, im.vs_spec && !im.vs_need ? kTaintRevoke : kTaintReadEmpty);
    im.b_old = true;  // 這裡配出來的是空的，等 B 自己畫過才算有內容
  }
  if (im.vs_spec && !im.vs_need) {
    im.vs_need = true;
    g_vs.revoke++;
    const Cb *w = c ? c : t_vs_c;
    uint32_t tw = 0, th = 0;
    if (w && w->color)
      if (auto ct = g.images.find(K(w->color)); ct != g.images.end()) tw = ct->second.w, th = ct->second.h;
    logfmt("[VIPLE-VRAM] 旁觀鏡頭的影像 %llx %ux%u fmt=%d 被第二張卡用到（%s；讀的那一層 %s 目標 %ux%u side=%d tag=%d，第 %llu 幀）：改回兩張卡都畫（這一次 B 讀到的是空內容）", (unsigned long long) key, im.w,
      im.h, (int) im.format, why, w && w->inside_rp ? "繪圖層" : "render pass 外（compute／copy）", tw, th, w ? (int) w->mp_side : -1, w ? (int) w->mp_tag : -1, (unsigned long long) g_mp.frame.load());
  } else if (vs_aonly(im) && g_vs.spec_logs++ < 20) {
    logfmt("[VIPLE-VRAM] 左眼的影像 %llx %ux%u 被第二張卡用到（%s），在 B 配置", (unsigned long long) key, im.w, im.h, why);
  }
  const bool can_rec = c && c->b_recording && c->b && !c->b_rp && g.B.cmd_barrier;  // 能在 B 那條 command buffer 補命令（render pass 外）
  VsLazy clr;
  if (!vs_materialize(key, why, can_rec ? &clr : nullptr)) return false;
  if (!can_rec) return true;
  const VkImageSubresourceRange all {vs_aspect(im.format), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
  auto barrier = [&](VkImageLayout o, VkImageLayout n) {
    VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = o == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = o;
    b.newLayout = n;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im.b;
    b.subresourceRange = all;
    g.B.cmd_barrier(c->b, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  };
  const bool lay_ok = lay != VK_IMAGE_LAYOUT_UNDEFINED && lay != VK_IMAGE_LAYOUT_PREINITIALIZED;
  static const int dbg = [] { const char *e = vcfg("VIPLE_MIRROR_VRAM_DBG"); return e ? atoi(e) : 0; }();  // 偵錯：1 不補 clear、2 也不補 barrier
  if (dbg >= 2) return true;
  if (dbg == 1) clr.clr = 0;
  if (clr.clr) {
    // 延後期間應用程式 clear 過這張影像（DXVK 建好影像會先清成 0）：在 B 補做，內容才和第一張卡一致
    auto fds = fn2<PFN_vkCmdClearDepthStencilImage>(13, "vkCmdClearDepthStencilImage");
    barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (clr.clr == 1 && g.B.cmd_clear_color) g.B.cmd_clear_color(c->b, im.b, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clr.cc, 1, &all);
    else if (clr.clr == 2 && fds.b)
      bq_put([f = fds.b, cb = c->b, img = im.b, v = clr.cds, r = all] { f(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r); });
    barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, lay_ok ? lay : VK_IMAGE_LAYOUT_GENERAL);
    g_vs.clr_replay++;
  } else if (lay_ok) {
    barrier(VK_IMAGE_LAYOUT_UNDEFINED, lay);
  }
  return true;
}

// clear（outside render pass）：B 上還沒配置的影像先記著、不在 B 做（配置時補做）。回 true＝B 照做
bool vs_clear(VkImage img, const VkClearColorValue *cc, const VkClearDepthStencilValue *cds) {
  if (g.vs_lazy.empty()) return true;
  auto it = g.images.find(K(img));
  if (it == g.images.end() || it->second.vs != 1) return true;
  auto le = g.vs_lazy.find(K(img));
  if (le == g.vs_lazy.end()) return true;
  if (cc) le->second.clr = 1, le->second.cc = *cc;
  else if (cds) le->second.clr = 2, le->second.cds = *cds;
  g_vs.clr_defer++;
  return false;
}

VKAPI_ATTR void VKAPI_CALL CmdClearDS(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue *v, uint32_t n, const VkImageSubresourceRange *ranges) {
  std::lock_guard lk(g.mu);
  hit("vkCmdClearDepthStencilImage");
  auto f = fn2<PFN_vkCmdClearDepthStencilImage>(13, "vkCmdClearDepthStencilImage");
  Cb *c = cb_of(cb);
  ei_clear(image, n, ranges);  // §EYE-INTER
  if (rptime_cfg() && c) rptime_flush_disp(c, 0), rptime_flush_disp(c, 1);
  if (c && c->b_recording && vs_clear(image, nullptr, v)) {
    ep_clear(c, image, n, ranges);
    xfb_note_clear(image, n, ranges);
    auto it = g.images.find(K(image));
    if (it == g.images.end() || !it->second.b || !f.b || !v) b_state_bad(c, "vkCmdClearDepthStencilImage");
    else if (n <= 4) {  // 編進第二張卡的錄製佇列（參數照值複製）
      struct {
        VkImageSubresourceRange r[4];
      } d {};
      for (uint32_t i = 0; i < n; i++) d.r[i] = ranges[i];
      bq_put([f = f.b, cb = c->b, img = it->second.b, layout, v = *v, n, d] { f(cb, img, layout, &v, n, d.r); });
    } else bq_drain(), f.b(c->b, it->second.b, layout, v, n, ranges);
  }
  if (f.a) f.a(cb, image, layout, v, n, ranges);
  img_cleared(image, n, ranges);
  note_img_layout(image, layout);
}
bool vs_need_view(const View &v, const char *why) {
  auto it = g.images.find(K(v.image));
  if (it == g.images.end() || it->second.vs != 1) return false;
  return vs_need(K(v.image), it->second, why, nullptr, VK_IMAGE_LAYOUT_UNDEFINED);
}

// ---------------------------------------------------------------- 命令

// copy 類（src 或 dst 可以是 0）：回 true＝B 照做，false＝B 上這筆跳過
bool vs_xfer0(Cb *c, VkImage src, VkImage dst, VkImageLayout dst_layout, const char *why);
bool vs_xfer(Cb *c, VkImage src, VkImage dst, VkImageLayout dst_layout, const char *why) {
  const bool r = vs_xfer0(c, src, dst, dst_layout, why);
  xfb_note_xfer(src, dst, r);
  if (r && shr_any()) shr_note_xfer(c, src, dst);  // §DUAL-SHARED（viple_layer_shared.inc）
  if (src && !dst) ei_other(c, src, viple_dual_inter::kByCpu);  // §EYE-INTER：image→image 的在 mp_note_xfer
  if (r) ep_xfer(c, src, dst);  // B 照做的 copy：讀了 §EP-SKIP 追蹤中的輸出（viple_layer_ep.inc）
  return r;
}
bool vs_xfer0(Cb *c, VkImage src, VkImage dst, VkImageLayout dst_layout, const char *why) {
  auto is = src ? g.images.find(K(src)) : g.images.end();
  auto id = dst ? g.images.find(K(dst)) : g.images.end();
  if (is != g.images.end() && is->second.vs == 1) {
    // 來源在 B 上從沒畫過（內容是空的）：拷過去沒有意義。目的在 B 上有用而來源是旁觀鏡頭的話，旁觀鏡頭改回兩張卡都畫
    const bool dst_live = dst && (id == g.images.end() || (id->second.vs != 1 && !vs_b_dead(id->second)));
    Img &s = is->second;
    // §DUAL-TAINT：B 上目的那張少了這次 copy 的內容。
    // 12-16：左眼專用貼圖拷進 XR swapchain 不算——第二張卡只擷取右眼，swapchain 的左眼那一層在 B 上有沒有內容不影響輸出。
    // Eleven Table Tennis 有兩組眼睛貼圖輪替，其中一組的左眼在 B 上一直延後沒配，每隔一幀踩到這裡，一半的幀整對不送
    // （遊戲 99 fps、送出 50）。
    const bool left_to_sc = s.mp_tag == 1 && s.layers == 1 && dst && mp_is_sc(K(dst));
    if (dst_live && !left_to_sc) vs_taint(c, kTaintXferSkip);
    // §DUAL-QUAD：目的是 OpenXR 平面層的影像，第二張卡要它的內容（qd_resolve 設的 vs_need），只是還沒配置：來源也要改回兩張卡都畫，
    // 不然它永遠只能從第一張卡複製。B 這時還沒讀它（平面層先用複本），所以不算 taint、不會因此少送一對
    const bool dst_want = id != g.images.end() && id->second.vs == 1 && id->second.vs_need;
    if ((dst_live || dst_want) && s.vs_spec && !s.vs_need) {
      s.vs_need = true;
      g_vs.revoke++;
      logfmt("[VIPLE-VRAM] 旁觀鏡頭的影像 %llx %ux%u 被拷到第二張卡要用的影像（%s）：改回兩張卡都畫", (unsigned long long) K(src), s.w, s.h, why);
    }
    g_vs.xfer_skip++;
    return false;
  }
  if (id != g.images.end() && vs_b_dead(id->second) && vs_spec_on() && vs_no_replay()) {  // 拷進桌面視窗（旁觀鏡頭的最後一步）：B 不必做
    g_vs.xfer_skip++;
    return false;
  }
  if (id != g.images.end() && id->second.vs == 1) {
    if (vs_aonly(id->second)) {
      g_vs.xfer_skip++;
      return false;
    }
    t_vs_write = true;  // §DUAL-TAINT：copy 的目的，B 照做就有內容
    const bool r = vs_need(K(dst), id->second, why, c, dst_layout);
    t_vs_write = false;
    return r;
  }
  return true;
}

// barrier：B 上還沒配置的影像那一筆跳過。回 true＝這一筆要跳過
bool vs_bar_skip(VkImage img) {
  auto it = g.images.find(K(img));
  if (it == g.images.end() || it->second.vs != 1) return false;
  g_vs.bar_drop++;
  return true;
}

// 產生的包裝（GenTx）遇到 B 上還沒配置的影像
VkImage vs_gen_img(GenTx &t, VkImage x) {
  auto it = g.images.find(K(x));
  if (it == g.images.end() || it->second.vs != 1) return VK_NULL_HANDLE;
  if (t.skip) return VK_NULL_HANDLE;  // 這一筆已經決定跳過：其他影像也不必配
  if (vs_aonly(it->second)) {
    t.skip = true;
    t.ok = false;
    return VK_NULL_HANDLE;
  }
  return vs_need(K(x), it->second, "產生的包裝", nullptr, VK_IMAGE_LAYOUT_UNDEFINED) ? it->second.b : VK_NULL_HANDLE;
}
VkImageView vs_gen_view(VkImageView x) {
  View *v = g.views.get(K(x));
  if (!v || v->b) return v ? v->b : VK_NULL_HANDLE;
  vs_need_view(*v, "descriptor（直接寫入／push）");
  return v->b;
}
void vs_gen_skip(const char *name) {
  if (g_vs.gen_skip++ < 8) logfmt("[VIPLE-VRAM] %s 用到只有第一張卡需要、B 上沒配置的影像：B 上這筆跳過", name);
}

thread_local int t_vs_settle = 0;  // 1：應用程式直接改寫 set、B 從沒綁過它；2：直接改寫、B 綁過
void vs_settle_mark(bool on, bool used) { t_vs_settle = on ? (used ? 2 : 1) : 0; }
thread_local bool t_vs_left = false;  // 正在把「前面幾層留下來的綁定」編給 B（不是這一層自己綁的、或 B 沒在畫這一層）

// B 的 device 有沒有開 nullDescriptor（DXVK 會開）：有才可以用空 descriptor 代替還沒配置的影像
bool vs_null_ok() {
  static int v = -1;
  if (v < 0) {
    v = 0;
    for (auto *n = (const VkBaseInStructure *) g.feat_head; n; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR && ((const VkPhysicalDeviceRobustness2FeaturesKHR *) n)->nullDescriptor) v = 1;
    logfmt("[VIPLE-VRAM] 第二張卡 nullDescriptor=%d（%s）", v, v ? "前面幾層留下來的綁定可以先放空 descriptor" : "留下來的綁定也照樣在 B 配置");
  }
  return v == 1;
}
// bind_emit 編給 B 之前：這一筆綁定是不是「留下來的」。
// B 不畫的繪圖層（左眼、旁觀鏡頭）裡綁的 set 不會被 B 的 draw 送出，會一直留到下一個 B 要畫的 draw 才一起送；
// 那時它們多半已經被那一層自己的綁定蓋掉，沒蓋掉的也不一定用得到。這種 set 裡 B 上還沒配置的影像放空 descriptor，
// 不當成 B 要讀（不配置、不改回兩張卡都畫），並記在 set 上；之後 B 要畫的繪圖層又綁到同一個 set 時才當成 B 要讀。
// transform feedback 的代用繪圖層（xfb_rp）也算：那一層 B 沒有附件，畫面用的取樣結果沒有人看，不可以因此配置影像、把旁觀鏡頭改回兩張卡都畫。
void vs_bind_ctx(Cb *c, const BindRec *r) {
  t_vs_left = c && r && !g.vs_lazy.empty() && (c->skip_rp > 0 || c->xfb_rp || (r->bp == VK_PIPELINE_BIND_POINT_GRAPHICS && r->vs_seq != c->vs_seq));
}
bool vs_ph_ctx() { return (t_vs_left || t_vs_settle) && vs_null_ok(); }
// 真的要畫的綁定用到放過空 descriptor 的 set：那些影像 B 要讀，改回兩張卡都畫（這一次 B 讀到空 descriptor）
void vs_ph_hit(SetRec &r) {
  if (!r.vs_phn) return;
  const int n = std::min<int>(r.vs_phn, 4);
  for (int i = 0; i < n; i++) {
    auto it = g.images.find(r.vs_ph[i]);
    if (it != g.images.end() && it->second.vs == 1) vs_need(r.vs_ph[i], it->second, "綁進要畫的繪圖層的 set（之前放了空 descriptor）", nullptr, VK_IMAGE_LAYOUT_UNDEFINED);
  }
  if (r.vs_phn > 4) g_vs.ph_over++;
  r.vs_phn = 0;
}
// 延後寫入的 descriptor 段落要編給 B 之前：取樣到的影像在 B 上配置好；留下來的綁定則放空 descriptor（記在 set 上）
void vs_desc_seg(SetRec &r, const uint64_t *A, uint32_t sg) {
  if (g.vs_lazy.empty() && !(r.vs_php && !r.vs_php->empty())) return;
  const bool ph = vs_ph_ctx();
  seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
    if (!desc_is_img(x.type)) return;
    for (uint32_t i = 0; i < x.count; i++) {
      const uint64_t v = q[i * 3 + 1];
      const uint32_t key = x.binding * 4096u + x.elem + i;
      if (r.vs_php && !r.vs_php->empty()) std::erase(*r.vs_php, key);  // 這一格改寫了：是不是空的重新看
      if (!v) continue;
      View *vw = g.views.get(v);
      if (!vw || vw->b) continue;
      auto it = g.images.find(K(vw->image));
      if (it == g.images.end() || it->second.vs != 1) continue;
      if (ph) {
        if (r.vs_phn < 4) r.vs_ph[r.vs_phn] = it->first;
        if (r.vs_phn < 255) r.vs_phn++;
        if (r.dsl && std::find(r.dsl->pre_img.begin(), r.dsl->pre_img.end(), x.binding) != r.dsl->pre_img.end()) {
          if (!r.vs_php) r.vs_php = new std::vector<uint32_t>;
          r.vs_php->push_back(key);
        }
        g_vs.ph_n++;
      } else vs_need(it->first, it->second, "descriptor 取樣", nullptr, VK_IMAGE_LAYOUT_UNDEFINED);
    }
  });
}

// ---------------------------------------------------------------- 繪圖層

struct VsAtt {
  uint64_t key;
  Img *im;
  VkImageLayout lay;
  bool load;
};
int vs_rp_atts(const VkRenderingInfo *info, VsAtt *out, int cap) {
  int n = 0;
  auto add = [&](VkImageView v, VkImageLayout lay, bool load) {
    if (!v || n >= cap) return;
    View *vw = g.views.get(K(v));
    if (!vw) return;
    auto it = g.images.find(K(vw->image));
    if (it == g.images.end()) return;
    for (int i = 0; i < n; i++)
      if (out[i].key == it->first) return;
    out[n++] = {it->first, &it->second, lay, load};
  };
  for (uint32_t i = 0; info->pColorAttachments && i < info->colorAttachmentCount; i++) {
    const auto &a = info->pColorAttachments[i];
    add(a.imageView, a.imageLayout, a.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
    if (a.resolveMode != VK_RESOLVE_MODE_NONE) add(a.resolveImageView, a.resolveImageLayout, false);
  }
  for (auto *a : {info->pDepthAttachment, info->pStencilAttachment})
    if (a) {
      add(a->imageView, a->imageLayout, a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
      if (a->resolveMode != VK_RESOLVE_MODE_NONE) add(a->resolveImageView, a->resolveImageLayout, false);
    }
  return n;
}

// BeginRendering（mp_begin_rp 之後）：這一層 B 要不要 begin。回 true＝B 不 begin（只畫第一張卡，c->mp_side 會是 0）
bool vs_rp(Cb *c, const VkRenderingInfo *info) {
  t_vs_c = c;
  if (c) c->vs_seq++;
  if (!c || !info || g_mp.mode != 1 || !g.out_local || g.split_off || g.b_failed || !g.dev_b) return false;
  if (c->mvs_split || c->mvs_tgt || c->mvs_vma || c->mvs_vmb || c->q_active > 0 || !c->aq.empty() || (info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT))) {
    if (g_vs.dbg_logs++ < 12)
      logfmt("[VIPLE-VRAM] 繪圖層 %ux%u 不判斷（mvs=%d%d%d%d query=%d/%zu flags=0x%x）", info->renderArea.extent.width, info->renderArea.extent.height, (int) c->mvs_split, (int) c->mvs_tgt, (int) c->mvs_vma,
        (int) c->mvs_vmb, c->q_active, c->aq.size(), (unsigned) info->flags);
    return false;
  }
  // 只屬於左眼的繪圖層：draw 本來就只送第一張卡，B 不必 begin／clear／resolve
  if (c->mp_side == 0) {
    if (!vs_lazy_on()) return false;
    g_vs.left_rp++;
    return true;
  }
  if (c->mp_side != 2 || c->mp_tag != 0) return false;
  VsAtt at[12];
  const int n = vs_rp_atts(info, at, 12);
  if (!n) return false;
  uint32_t ew = 0, eh = 0;
  const bool eye_known = vs_eye_ext(&ew, &eh);
  // 候選：所有 attachment 都是 B 上還沒配置的單層影像、不屬於任何一眼、不是 XR swapchain、B 沒讀過它的結果
  bool all_pend = true, cand = true, eyeish = false, had_spec = false, any_color = false;
  uint32_t max_w = 0, max_h = 0;
  for (int i = 0; i < n; i++) {
    const Img &im = *at[i].im;
    if (!vk_format_is_depth_stencil((uint32_t) im.format)) any_color = true;
    max_w = std::max(max_w, im.w), max_h = std::max(max_h, im.h);
    if (im.vs != 1 && !vs_b_dead(im)) all_pend = false;
    if (im.layers != 1 || im.mvs_eye || im.mp_tag || im.vs_need || mp_is_sc(at[i].key)) cand = false;
    if (eye_known && im.w == ew && im.h == eh) eyeish = true;
    if (im.vs == 1 && im.vs_spec && !im.vs_need) had_spec = true;
  }
  // 這一層有旁觀鏡頭的影像、卻要讓 B begin（B begin 會把它們配置並改回兩張卡都畫）：記下原因，查「旁觀鏡頭被拉回 B」用
  auto spec_lost = [&](const char *why) {
    static std::atomic<uint32_t> nl {0};
    if (!had_spec || nl.fetch_add(1, std::memory_order_relaxed) >= 12) return;
    char b[700];
    int o = snprintf(b, sizeof b, "[VIPLE-VRAM] 有旁觀鏡頭影像的繪圖層 %ux%u 要讓 B 畫（%s）：第 %llu 幀 眼睛尺寸=%s%ux%u", info->renderArea.extent.width, info->renderArea.extent.height, why,
      (unsigned long long) g_mp.frame.load(), eye_known ? "" : "（不知道）", ew, eh);
    for (int i = 0; i < n && o < (int) sizeof b - 90; i++)
      o += snprintf(b + o, sizeof b - o, " [%ux%u s%u vs=%u spec=%d need=%d tag=%u eye=%u sc=%d dead=%d]", at[i].im->w, at[i].im->h, (unsigned) at[i].im->samples, (unsigned) at[i].im->vs,
        at[i].im->vs_spec ? 1 : 0, at[i].im->vs_need ? 1 : 0, (unsigned) at[i].im->mp_tag, (unsigned) at[i].im->mvs_eye, mp_is_sc(at[i].key) ? 1 : 0, vs_b_dead(*at[i].im) ? 1 : 0);
    logf(b);
  };
  if (!all_pend || !cand) {
    spec_lost(!all_pend ? "有 attachment 已經在 B 配置" : "有 attachment 不是候選");
    if (all_pend && g_vs.dbg_logs++ < 12) {
      char b[600];
      int o = snprintf(b, sizeof b, "[VIPLE-VRAM] 繪圖層 %ux%u B 照畫：第 %llu 幀 眼睛尺寸=%s%ux%u", info->renderArea.extent.width, info->renderArea.extent.height, (unsigned long long) g_mp.frame.load(),
        eye_known ? "" : "（不知道）", ew, eh);
      for (int i = 0; i < n && o < (int) sizeof b - 80; i++)
        o += snprintf(b + o, sizeof b - o, " [%ux%u s%u L%u tag=%u eye=%u sc=%d need=%d]", at[i].im->w, at[i].im->h, (unsigned) at[i].im->samples, at[i].im->layers, (unsigned) at[i].im->mp_tag,
          (unsigned) at[i].im->mvs_eye, mp_is_sc(at[i].key) ? 1 : 0, at[i].im->vs_need ? 1 : 0);
      logf(b);
    }
    return false;
  }
  // §DUAL-ONCE：看起來只畫一次的（只寫深度的陰影圖、小張的查表貼圖）兩張卡都照畫——只在第一張卡畫的話，
  // 第二張卡之後讀到的永遠是空的（下面兩條規則都靠「下一幀會重畫」）
  if (once_only_pass_like(any_color, max_w, max_h) && !(eye_known && eyeish)) {
    static std::atomic<uint32_t> nl {0};
    if (nl.fetch_add(1, std::memory_order_relaxed) < 8)
      logfmt("[VIPLE-VRAM] 繪圖層 %ux%u（%d 個 attachment，%s，第 %llu 幀）兩張卡都畫：可能只畫一次，不延後", info->renderArea.extent.width, info->renderArea.extent.height, n,
        any_color ? "小張" : "只寫深度", (unsigned long long) g_mp.frame.load());
    g_vs.once_rp++;
    return false;
  }
  // 旁觀鏡頭（以及其他眼睛尺寸以外、B 還沒用過結果的繪圖層）：只在第一張卡畫，等 B 真的讀到才改回兩張卡都畫
  if (eye_known && !eyeish && vs_spec_on()) {
    for (int i = 0; i < n; i++) at[i].im->vs_spec = true;
    c->mp_side = 0;
    c->mp_eye_side = false;
    c->rp_eye = false;
    if (g_vs.spec_rp++ < 6) logfmt("[VIPLE-VRAM] 不屬於任何一眼的繪圖層 %ux%u（%d 個 attachment，第 %llu 幀）先只在第一張卡畫（旁觀鏡頭；B 要用到時改回兩張卡都畫）", info->renderArea.extent.width,
      info->renderArea.extent.height, n, (unsigned long long) g_mp.frame.load());
    return true;
  }
  // 第一幀（還沒看到遊戲把畫面複製進 XR swapchain）：還不知道眼別，眼睛尺寸的、或連眼睛尺寸都還不知道時的繪圖層只在第一張卡畫
  if (g_mp.frame.load() == 0 && ((eye_known && eyeish && vs_lazy_on()) || (!eye_known && (vs_lazy_on() || vs_spec_on())))) {
    c->mp_side = 0;
    c->mp_eye_side = false;
    c->rp_eye = false;
    vs_taint(c, kTaintWarm);  // §DUAL-TAINT：這一幀 B 沒畫眼睛
    if (g_vs.warm_rp++ < 6) logfmt("[VIPLE-VRAM] 第一幀：繪圖層 %ux%u 只在第一張卡畫（還不知道眼別%s）", info->renderArea.extent.width, info->renderArea.extent.height, eye_known ? "" : "、也還不知道眼睛尺寸");
    return true;
  }
  spec_lost(!eye_known ? "不知道眼睛尺寸" : eyeish ? "有眼睛尺寸的 attachment" : "旁觀鏡頭這一項關著");
  return false;
}

// B 要 begin 這一層：還沒配置的 attachment 先配置（並補 layout barrier）
void vs_rp_need(Cb *c, const VkRenderingInfo *info) {
  if (g.vs_lazy.empty() || !info) return;
  VsAtt at[12];
  const int n = vs_rp_atts(info, at, 12);
  for (int i = 0; i < n; i++) {
    if (at[i].im->vs != 1) continue;
    if (at[i].load) vs_taint(c, kTaintLoadFirst), at[i].im->b_old = true;  // §DUAL-TAINT
    if (at[i].load && g_vs.load_first++ < 8)
      logfmt("[VIPLE-VRAM] 影像 %llx %ux%u 在 B 第一次用就要 LOAD（B 上沒有之前的內容，和以前 B 沒畫過時一樣）", (unsigned long long) at[i].key, at[i].im->w, at[i].im->h);
    vs_need(at[i].key, *at[i].im, "attachment", c, at[i].lay);
  }
}

// ---------------------------------------------------------------- 統計（每 30 秒，跟著 MP-STAT）

void vs_budget(VkPhysicalDevice phys, double *use, double *bud) {
  *use = *bud = 0;
  if (!phys || !g.next_gipa) return;
  auto f = (PFN_vkGetPhysicalDeviceMemoryProperties2) g.next_gipa(g.instance, "vkGetPhysicalDeviceMemoryProperties2");
  if (!f) return;
  VkPhysicalDeviceMemoryBudgetPropertiesEXT mb {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 p {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &mb};
  f(phys, &p);
  for (uint32_t i = 0; i < p.memoryProperties.memoryHeapCount; i++)
    if (p.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
      *use = (double) mb.heapUsage[i] / 1048576.0, *bud = (double) mb.heapBudget[i] / 1048576.0;
      return;
    }
}
// §DUAL-RING-EARLY：擷取影像配不到時附在 log 上，看得出是哪張卡滿了
std::string vs_budget_text() {
  double ua = -1, ba = -1, ub = -1, bb = -1;
  vs_budget(g.phys_a, &ua, &ba);
  if (g.phys_b && !g.b_gone && !b_dead()) vs_budget(g.phys_b, &ub, &bb);
  char buf[160];
  snprintf(buf, sizeof(buf), "VRAM in use / budget MB: first GPU %.0f/%.0f, second GPU %.0f/%.0f", ua, ba, ub, bb);
  return buf;
}
void vs_stats() {
  if (g_mp.mode != 1 || (g_vs.stat_n++ % 6) != 0) return;
  if (g_mp.taint_n) logfmt("[VIPLE-DUAL-TAINT] 累計：B 用到沒同步內容的擷取幀 %llu 幀、其中不送 %llu 幀", (unsigned long long) g_mp.taint_n, (unsigned long long) g_mp.taint_drop);
  double ua, ba, ub, bb;
  vs_budget(g.phys_a, &ua, &ba);
  vs_budget(g.phys_b, &ub, &bb);
  logfmt("[VIPLE-VRAM] B 延後還沒配 %llu 張 %.1f MB、延後後已配 %llu 張 %.1f MB｜B 不 begin 的繪圖層 旁觀=%llu 左眼=%llu 第一幀=%llu｜改回兩張卡=%llu｜B 跳過 copy=%llu barrier 筆=%llu 包裝=%llu｜只畫一次的照畫=%llu｜clear 延後=%llu 補做=%llu 沒補到=%llu｜空 descriptor=%llu｜第一次就 LOAD=%llu 配置失敗=%llu｜heap0 A use=%.1f/%.1f MB B use=%.1f/%.1f MB｜B 放系統記憶體 %llu 塊 %.1f MB、小 heap 用 %.1f MB｜B 顯存滿改放系統記憶體 %llu 塊 %.1f MB",
    (unsigned long long) g_vs.n_pend.load(), (double) g_vs.kb_pend.load() / 1024.0, (unsigned long long) g_vs.n_mat.load(), (double) g_vs.kb_mat.load() / 1024.0, (unsigned long long) g_vs.spec_rp.load(),
    (unsigned long long) g_vs.left_rp.load(), (unsigned long long) g_vs.warm_rp.load(), (unsigned long long) g_vs.revoke.load(), (unsigned long long) g_vs.xfer_skip.load(), (unsigned long long) g_vs.bar_drop.load(),
    (unsigned long long) g_vs.gen_skip.load(), (unsigned long long) g_vs.once_rp.load(), (unsigned long long) g_vs.clr_defer.load(), (unsigned long long) g_vs.clr_replay.load(), (unsigned long long) g_vs.clr_lost.load(), (unsigned long long) g_vs.ph_n.load(),
    (unsigned long long) g_vs.load_first.load(), (unsigned long long) g_vs.mat_fail.load(), ua, ba, ub, bb,
    (unsigned long long) g.b_sysmem_n.load(std::memory_order_relaxed),
    (double) g.b_sysmem_bytes.load(std::memory_order_relaxed) / 1048576.0,
    (double) g.b_bar_used.load(std::memory_order_relaxed) / 1048576.0,
    (unsigned long long) g.b_spill_n.load(std::memory_order_relaxed),
    (double) g.b_spill_bytes.load(std::memory_order_relaxed) / 1048576.0);
}

// ---------------------------------------------------------------- 3. 回報較小的顯示記憶體（instance 層級，不屬於任何裝置）

struct VsOther {
  bool ok = false;
  VkDeviceSize heap = 0;  // 另一張卡最大的 device-local heap
  uint32_t idx = 0;
  VkPhysicalDevice d = VK_NULL_HANDLE;
};
VsOther vs_other_gpu(const InstInfo &in, VkPhysicalDevice phys) {
  VsOther o;
  if (!in.gipa || !in.inst) return o;
  auto enum_pd = (PFN_vkEnumeratePhysicalDevices) in.gipa(in.inst, "vkEnumeratePhysicalDevices");
  auto props2 = (PFN_vkGetPhysicalDeviceProperties2) in.gipa(in.inst, "vkGetPhysicalDeviceProperties2");
  auto memp = (PFN_vkGetPhysicalDeviceMemoryProperties) in.gipa(in.inst, "vkGetPhysicalDeviceMemoryProperties");
  if (!enum_pd || !memp) return o;
  uint32_t n = 0;
  if (enum_pd(in.inst, &n, nullptr) != VK_SUCCESS || n < 2) return o;
  std::vector<VkPhysicalDevice> devs(n);
  if (enum_pd(in.inst, &n, devs.data()) < VK_SUCCESS) return o;
  devs.resize(n);
  auto uuid = [&](VkPhysicalDevice d, uint8_t *u) {
    std::memset(u, 0, 16);
    if (!props2) return;
    VkPhysicalDeviceIDProperties id {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    props2(d, &p2);
    std::memcpy(u, id.deviceUUID, 16);
  };
  uint8_t self[16], u[16];
  uuid(phys, self);
  const bool self_zero = std::all_of(self, self + 16, [](uint8_t x) { return x == 0; });
  for (auto d : devs) {
    if (d == phys) continue;
    uuid(d, u);
    if (!self_zero && std::memcmp(u, self, 16) == 0) continue;
    VkPhysicalDeviceMemoryProperties mp {};
    memp(d, &mp);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
      if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > o.heap) o.heap = mp.memoryHeaps[i].size, o.idx = i;
    if (o.heap) {
      o.ok = true;
      o.d = d;
    }
    return o;  // 跟 CreateDevice 選第二張卡一樣：第一張「不是這張」的卡
  }
  return o;
}
struct VsOtherCache {
  std::mutex mu;
  // 依 VkInstance 分層：VkPhysicalDevice handle 只在所屬 instance 存活期間有效，
  // instance 銷毀後 loader 可能把同一個位址重發給新 instance，不能跨 instance 共用。
  std::unordered_map<VkInstance, std::unordered_map<VkPhysicalDevice, VsOther>> by_inst;
};
VsOtherCache &vs_other_cache() {
  static VsOtherCache *p = new VsOtherCache;  // 故意不釋放：行程結束時別的執行緒可能還在用
  return *p;
}
void vs_forget_instance(VkInstance inst) {
  if (!inst) return;
  VsOtherCache &c = vs_other_cache();
  std::lock_guard lk(c.mu);
  c.by_inst.erase(inst);
}
// §DUAL-VRAM-RESERVE：開發用覆寫 VIPLE_MIRROR_VRAM_RESERVE_MB（0＝不預留；未設或負數回 -1 用自動計算）
int64_t vs_reserve_override() {
  static const int64_t ov = []() -> int64_t {
    const char *e = vcfg("VIPLE_MIRROR_VRAM_RESERVE_MB");
    if (!e || !e[0]) return -1;
    char *end = nullptr;
    const long long mb = std::strtoll(e, &end, 10);
    if (end == e || mb < 0) return -1;
    logfmt("[VIPLE-VRAM] override VIPLE_MIRROR_VRAM_RESERVE_MB=%lld MB", mb);
    return (int64_t) ((uint64_t) mb * 1024ull * 1024ull);
  }();
  return ov;
}
void vs_clamp_heaps(const InstInfo &in, VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties *p, VkPhysicalDeviceMemoryBudgetPropertiesEXT *bud) {
  if (!p || !in.inst || !want_split_env() || !vs_minheap_on()) return;
  VsOther o;
  {
    VsOtherCache &c = vs_other_cache();
    std::lock_guard lk(c.mu);
    auto &m = c.by_inst[in.inst];
    auto it = m.find(phys);
    if (it == m.end()) it = m.emplace(phys, vs_other_gpu(in, phys)).first;
    o = it->second;
  }
  if (!o.ok) return;
  VkDeviceSize ob = o.heap;  // 另一張卡的 budget（沒要 budget 時不用）
  if (bud) {
    auto f = (PFN_vkGetPhysicalDeviceMemoryProperties2) in.gipa(in.inst, "vkGetPhysicalDeviceMemoryProperties2");
    if (!f) f = (PFN_vkGetPhysicalDeviceMemoryProperties2) in.gipa(in.inst, "vkGetPhysicalDeviceMemoryProperties2KHR");
    if (f) {
      VkPhysicalDeviceMemoryBudgetPropertiesEXT mb {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
      VkPhysicalDeviceMemoryProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &mb};
      f(o.d, &p2);
      if (mb.heapBudget[o.idx]) ob = std::min<VkDeviceSize>(ob, mb.heapBudget[o.idx]);
    }
  }
  const uint32_t nh = p->memoryHeapCount < VK_MAX_MEMORY_HEAPS ? p->memoryHeapCount : VK_MAX_MEMORY_HEAPS;
  VkDeviceSize s0[VK_MAX_MEMORY_HEAPS] {};
  VkDeviceSize b0[VK_MAX_MEMORY_HEAPS] {};
  for (uint32_t i = 0; i < nh; i++) {
    s0[i] = p->memoryHeaps[i].size;
    if (bud) b0[i] = bud->heapBudget[i];
  }
  const auto lim = viple_dual_memtype::apply_dual_heap_limits(*p, bud, o.heap, ob, vs_reserve_override());
  if (lim.heap == 0) return;
  static std::mutex mu;
  static std::unordered_map<void *, int> logged;
  std::lock_guard lk(mu);
  int &nl = logged[(void *) phys];
  for (uint32_t i = 0; i < nh; i++) {
    if (!(p->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
    const VkDeviceSize s1 = p->memoryHeaps[i].size;
    const VkDeviceSize b1 = bud ? bud->heapBudget[i] : 0;
    if (nl < 6 && bud)
      logfmt("[VIPLE-VRAM] 回報給應用程式的 heap%u 大小 %.0f → %.0f MB、budget %.0f → %.0f MB（另一張卡最大的 device-local heap %.0f MB、budget %.0f MB，預留 %.0f MB 給 layer 自己用）", i, (double) s0[i] / 1048576.0, (double) s1 / 1048576.0,
        (double) b0[i] / 1048576.0, (double) b1 / 1048576.0, (double) o.heap / 1048576.0, (double) ob / 1048576.0, (double) lim.reserve / 1048576.0);
    else if (nl < 2)
      logfmt("[VIPLE-VRAM] 回報給應用程式的 heap%u 大小 %.0f → %.0f MB（另一張卡最大的 device-local heap %.0f MB，預留 %.0f MB 給 layer 自己用）", i, (double) s0[i] / 1048576.0, (double) s1 / 1048576.0, (double) o.heap / 1048576.0, (double) lim.reserve / 1048576.0);
  }
  nl++;
}
VKAPI_ATTR void VKAPI_CALL GetPhysMemProps(VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties *p) {
  InstInfo in = inst_of(phys);
  auto next = in.gipa ? (PFN_vkGetPhysicalDeviceMemoryProperties) in.gipa(in.inst, "vkGetPhysicalDeviceMemoryProperties") : nullptr;
  if (!next) return;
  next(phys, p);
  vs_clamp_heaps(in, phys, p, nullptr);
}
VKAPI_ATTR void VKAPI_CALL GetPhysMemProps2(VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties2 *p) {
  InstInfo in = inst_of(phys);
  auto next = in.gipa ? (PFN_vkGetPhysicalDeviceMemoryProperties2) in.gipa(in.inst, "vkGetPhysicalDeviceMemoryProperties2") : nullptr;
  if (!next && in.gipa) next = (PFN_vkGetPhysicalDeviceMemoryProperties2) in.gipa(in.inst, "vkGetPhysicalDeviceMemoryProperties2KHR");
  if (!next) return;
  next(phys, p);
  if (!p) return;
  VkPhysicalDeviceMemoryBudgetPropertiesEXT *bud = nullptr;
  for (auto *n = (VkBaseOutStructure *) p->pNext; n; n = n->pNext)
    if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) bud = (VkPhysicalDeviceMemoryBudgetPropertiesEXT *) n;
  vs_clamp_heaps(in, phys, &p->memoryProperties, bud);
}
