// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-NVK（2026-12-16）原生 Vulkan 引擎（不經 DXVK，例：Unity 的 Vulkan 版）的分眼。
//
// 和 DXVK 的差別：
//   - 用傳統的 render pass／framebuffer，不是 dynamic rendering。多 pass 立體（viple_layer_mp.inc）的眼別判斷與擷取觸發都接在
//     BeginRendering，所以這類遊戲一幀都擷取不到。這裡在 render pass 開始時，用建立時記下的 render pass 內容與 framebuffer 的 view
//     合成一份等價的 VkRenderingInfo，走同一個 mp_begin_rp。
//   - 直接照 vkGet*MemoryRequirements 配一般記憶體（不一定專屬配置）。兩張卡的需求不同（深度／模板影像在舊卡上可以大六成），
//     照第一張卡的大小配，第二張卡會綁定失敗或重疊，一用到就 MMU fault。所以回報兩張卡合併後的需求，綁定前再核對一次。
//   - 沒有驗過的路一旦發現第二張卡接不上就要退出（nvk_give_up）：還沒擷取成功過＝交回 runtime，擷取成功過＝第一張卡送兩眼。
//
// 隔離：State::nvk＝這個裝置要這樣分眼（VIPLE_MIRROR_MP_ENGINE 等於 instance 的 engine 名稱，而且不是 DXVK）；
// State::nvk_log＝只印診斷、不改行為（不是 DXVK、engine 有名字）。DXVK 裝置兩個都是 false，這個檔的東西一個都不會執行。
// 已知限制：render pass 自己帶 viewMask（gl_ViewIndex multiview）的不分眼，兩張卡都畫兩眼。
//
// 次級 command buffer（Unity 的繪圖全部在裡面）：draw 用哪種 pipeline 在錄的當下就定了，而它可能比主 command buffer 開始這一層
// 更早錄、在別的執行緒錄、或錄一次執行很多次。規則：
//   1. 錄製開始時（nvk_sec_begin）用繼承的 render pass 與 framebuffer 做和 nvk_rp_begin 相同的判斷；沒給 framebuffer、render pass
//      是 multiview、或第二張卡沒在錄，就兩張卡都畫兩眼。擷取觸發、眼別證據與「立體RP」統計只由主 command buffer 記一次。
//   2. 錄製時沒分、執行時主 command buffer 判成可分：內容比需要的多，一定正確，不處理。
//   3. 錄製時分了：執行時（nvk_exec_sec）核對第二張卡真的會執行它、framebuffer 相同、目標此刻仍可分眼（逐層的則是眼別相同）。
//      不符＝兩張卡都缺一眼、補不回來，那一幀兩眼都不送（taint）；下一次錄製會照新的狀態判斷。600 幀裡有 8 幀不符，次級就不再分眼。
//   4. 重複執行的錄製修不回來（停分眼之後第一張卡那一份仍只有左眼）。標了 ONE_TIME_SUBMIT 的不會重複，直接分；
//      沒標的要先看到 300 次都是錄一次執行一次才分，看過一次重複執行就不再分。
//   5. 主 command buffer 的 query 期間執行的次級看不到那個 query，分了眼第一張卡的樣本數會少一眼。宣告可能在 query 裡執行
//      （occlusionQueryEnable／pipelineStatistics）的，等真的看過才不分：引擎可能每一條都這樣宣告。
//   6. 和 dynamic rendering 混用的（次級自己 vkCmdBeginRendering，或繼承的是 dynamic rendering）一律不分眼：上面的核對只認
//      render pass 與 framebuffer。傳統 render pass 只能在主 command buffer 裡開。

bool nvk_b_dead() { return g.nvk && (g.split_off || g.nvk_give || g_nvk_stop.load(std::memory_order_relaxed)); }

// 第二張卡接不上：記下原因，在下一次送出時處理（這裡常在拿著鎖、錄到一半的地方，不適合當場等第二張卡做完）
void nvk_give_up(const char *why, uint32_t reason) {
  if (!g.nvk || g.split_off || g.nvk_give) return;
  char fw[96];
  if (b_fault_info(fw, &reason)) why = fw;  // §DUAL-BFAIL：只有第一次的原因算數，第二張卡先壞了就要是它
  g.nvk_give = true;
  g.nvk_give_why = why;
  g.nvk_give_reason = reason;
  const uint64_t caps = g_nvk_caps.load();
  logfmt("[VIPLE-DUAL-NVK] give-up：%s（已擷取 %llu 幀）→ %s", why, (unsigned long long) caps, caps ? "第一張卡送兩眼" : "交回 runtime 單卡擷取");
  if (!caps) {
    nvk_request_stop(why, reason);
    // §DUAL-RING-EARLY：交回 runtime 之後這個裝置不會建擷取環，先建好的不用留到關裝置
    pre_ring_drop(0, "handed back to the runtime");
    pre_ring_drop(1, "handed back to the runtime");
  }
}

// ---------------------------------------------------------------- 診斷

void nvk_stat(int i, uint64_t n) { g.nvk_n[i].fetch_add(n, std::memory_order_relaxed); }

// 逐筆記錄的視窗：VIPLE_MIRROR_MPLOG=<起>:<幀數>（這裡的「幀」是 eye_state 的 frame_tick：單卡直通時 g_mp.frame 不會前進）；
// 沒設時記第 300 與第 3000 幀起各 3 幀（選單與進場景之後各一段）
bool nvk_window(uint64_t t) {
  if (!t) return false;
  if (g_mp.log_n) return t >= g_mp.log_from && t < g_mp.log_from + g_mp.log_n;
  return (t >= 300 && t < 303) || (t >= 3000 && t < 3003);
}
bool nvk_line() {
  static std::atomic<int> n {0};
  return n.load(std::memory_order_relaxed) < 600 && n.fetch_add(1) < 600;
}
template <class... A>
void nvk_app(std::string &o, const char *fmt, A... a) {
  char b[256];
  snprintf(b, sizeof b, fmt, a...);
  o += b;
}

// CreateDevice 的最後：第二張卡缺哪些擴充與功能。缺的話第二張卡的裝置建不起來
void nvk_log_exts() {
  static std::atomic<int> once {0};
  if (!g.phys_b || !g.next_gipa || once++) return;
  std::string miss_ext, miss_feat;
  bool xmem = false;
  auto en = (PFN_vkEnumerateDeviceExtensionProperties) g.next_gipa(g.instance, "vkEnumerateDeviceExtensionProperties");
  uint32_t n = 0;
  std::vector<VkExtensionProperties> pr;
  if (en && en(g.phys_b, nullptr, &n, nullptr) == VK_SUCCESS) {
    pr.resize(n);
    if (en(g.phys_b, nullptr, &n, pr.data()) < VK_SUCCESS) n = 0;
  }
  for (auto &e : g.exts) {
    if (e == vos::kExternalMemoryExt) xmem = true;
    bool has = n == 0;  // 列舉失敗：不判斷
    for (uint32_t i = 0; i < n && !has; i++) has = e == pr[i].extensionName;
    if (!has) miss_ext += e + " ";
  }
  // 功能結構都是「sType、pNext、之後全是 VkBool32」：照位置比對，印「sType#第幾個」
  auto diff = [&](int st, const void *want, const void *have, size_t cnt) {
    for (size_t i = 0; i < cnt; i++) {
      VkBool32 w, h;
      std::memcpy(&w, (const uint8_t *) want + i * 4, 4);
      std::memcpy(&h, (const uint8_t *) have + i * 4, 4);
      if (w == VK_TRUE && h == VK_FALSE) nvk_app(miss_feat, "%d#%u ", st, (unsigned) i);
    }
  };
  auto f2 = (PFN_vkGetPhysicalDeviceFeatures2) g.next_gipa(g.instance, "vkGetPhysicalDeviceFeatures2");
  if (!f2) f2 = (PFN_vkGetPhysicalDeviceFeatures2) g.next_gipa(g.instance, "vkGetPhysicalDeviceFeatures2KHR");
  if (f2) {
    VkPhysicalDeviceFeatures2 head {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    std::vector<std::vector<uint8_t>> q;
    for (auto &nd : g.feat_nodes) {
      const VkStructureType st = ((const VkBaseInStructure *) nd.data())->sType;
      q.emplace_back(nd.size());
      ((VkBaseOutStructure *) q.back().data())->sType = st;
    }
    auto **link = (VkBaseOutStructure **) &head.pNext;
    for (auto &x : q) {
      auto *b = (VkBaseOutStructure *) x.data();
      if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) continue;
      *link = b, link = &b->pNext;
    }
    f2(g.phys_b, &head);
    const size_t nf = sizeof(VkPhysicalDeviceFeatures) / 4;
    if (g.has_features) diff(0, &g.features, &head.features, nf);
    for (size_t i = 0; i < q.size(); i++) {
      const int st = (int) ((const VkBaseInStructure *) g.feat_nodes[i].data())->sType;
      const bool is2 = st == (int) VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
      diff(st, g.feat_nodes[i].data() + 16, is2 ? (const void *) &head.features : (const void *) (q[i].data() + 16), is2 ? nf : (g.feat_nodes[i].size() - 16) / 4);
    }
  }
  std::string o;
  nvk_app(o, "[VIPLE-DUAL-NVK] exts engine='%.40s' nvk=%d enabled=%zu external_memory=%d", g.engine.c_str(), g.nvk ? 1 : 0, g.exts.size(), xmem ? 1 : 0);
  o += " B缺擴充=[" + miss_ext + "] B缺功能=[" + miss_feat + "]";
  logf(o.c_str());
}

void nvk_log_pipe(const void *pnext) {
  if (!pnext) return;
  std::string ch;
  for (auto *n = (const VkBaseInStructure *) pnext; n; n = n->pNext) nvk_app(ch, "%d,", (int) n->sType);
  static std::mutex mu;
  static std::unordered_set<std::string> seen;
  std::lock_guard lk(mu);
  if (seen.size() < 20 && seen.insert(ch).second) logfmt("[VIPLE-DUAL-NVK] pipe-pnext sType=%s", ch.c_str());
}

void nvk_log_alloc(const VkMemoryAllocateInfo *ci) {
  bool host = false, imp = false, ded = false;
  std::string ch;
  for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext) {
    nvk_app(ch, "%d,", (int) n->sType);
    if (n->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) host = true;
    if (n->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR || (int) n->sType == vos::kImportMemoryStype) imp = true;
    if (n->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) ded = true;
  }
  // host 指標匯入：內容由程式直接寫進那個指標、不經 vkMapMemory，layer 看不到，第二張卡那一份不會同步。出現就是缺口
  if (host) nvk_stat(kNvkHostImport, 1);
  static std::atomic<int> n_all {0}, n_host {0};
  if (n_all.fetch_add(1) >= 60 && !(host && n_host.fetch_add(1) < 20)) return;
  logfmt("[VIPLE-DUAL-NVK] alloc size=%llu type=%u dedicated=%d%s%s pNext=%s", (unsigned long long) ci->allocationSize, ci->memoryTypeIndex, ded ? 1 : 0,
    host ? " HOST-IMPORT（第二張卡不同步）" : "", imp ? " IMPORT" : "", ch.empty() ? "-" : ch.c_str());
}

// ensure_b：第二張卡只收 vkQueueSubmit2，規格要求開 synchronization2 功能；原生引擎走 1 版的送出，不一定開。
// 先問支不支援：要了不支援的功能，第二張卡會整張建不起來。f 要活到 vkCreateDevice 之後
void nvk_enable_sync2(VkDeviceCreateInfo &ci, VkPhysicalDeviceSynchronization2Features &f) {
  const char *how = "driver does not report it";
  auto f2 = (PFN_vkGetPhysicalDeviceFeatures2) g.next_gipa(g.instance, "vkGetPhysicalDeviceFeatures2");
  if (!f2) f2 = (PFN_vkGetPhysicalDeviceFeatures2) g.next_gipa(g.instance, "vkGetPhysicalDeviceFeatures2KHR");
  VkPhysicalDeviceSynchronization2Features q {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
  VkPhysicalDeviceFeatures2 head {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  head.pNext = &q;
  if (f2) f2(g.phys_b, &head);
  if (q.synchronization2) {
    VkBool32 *on = nullptr;
    for (auto &n : g.feat_nodes) {  // 應用程式的功能鏈已經有這個欄位就改那一份：同一個功能不可以在鏈裡出現兩次
      auto *b = (VkBaseOutStructure *) n.data();
      if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) on = &((VkPhysicalDeviceVulkan13Features *) b)->synchronization2;
      else if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES) on = &((VkPhysicalDeviceSynchronization2Features *) b)->synchronization2;
    }
    how = on && *on ? "already on" : "added";
    if (on) *on = VK_TRUE;
    else {
      f.synchronization2 = VK_TRUE;
      f.pNext = (void *) ci.pNext;
      ci.pNext = &f;
    }
  }
  logfmt("[VIPLE-DUAL-NVK] second GPU synchronization2 feature: %s", how);
}

// ---------------------------------------------------------------- 記憶體

// AllocMem 對一般配置（不知道裡面放什麼）替 B 選型別的同一套規則
uint32_t nvk_type_b(uint32_t ty_a) {
  const VkMemoryPropertyFlags fl = type_flags(g.mem_a, ty_a);
  uint32_t ty = pick_type(g.mem_b, 0xFFFFFFFFu, fl);
  if (ty == UINT32_MAX) ty = pick_type(g.mem_b, 0xFFFFFFFFu, fl & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
  return ty;
}

// §DUAL-REBAR：一般配置若落到 B 的小 BAR，AllocMem 可能改放系統記憶體；換算後的系統記憶體型別也要讓物件能用
uint32_t nvk_type_b_sysmem(uint32_t ty_a, uint32_t tb) {
  if (!viple_dual_memtype::small_bar_type(g.mem_b, tb)) return UINT32_MAX;
  return viple_dual_memtype::sysmem_type(g.mem_b, 0xFFFFFFFFu, type_flags(g.mem_a, ty_a));
}

// 把第二張卡的需求併進回報給應用程式的值。rb＝第二張卡的需求（nullptr＝沒有第二張卡，只記 log）
void nvk_merge_req(bool image, uint64_t key, VkMemoryRequirements *req, const VkMemoryRequirements *rb) {
  const VkMemoryRequirements ra = *req;
  uint32_t keep = 0;
  if (rb) {
    req->size = std::max(ra.size, rb->size);
    req->alignment = std::max(ra.alignment, rb->alignment);  // 都是 2 的次方：較大的那個就是公倍數
    // 一般配置時 B 的型別由 A 的型別換算，配的當下不知道會綁什麼；換算過去這張影像不能用的型別先拿掉
    for (uint32_t t = 0; t < g.mem_a.memoryTypeCount && t < 32; t++)
      if (ra.memoryTypeBits & (1u << t)) {
        const uint32_t tb = nvk_type_b(t);
        if (tb == UINT32_MAX || !(rb->memoryTypeBits & (1u << tb))) continue;
        // §DUAL-REBAR：若 B 可能改放系統記憶體，物件在 B 上也必須能用該系統記憶體型別，否則綁定核對 nvk_bind_ok 會失敗
        const uint32_t ts = nvk_type_b_sysmem(t, tb);
        if (ts != UINT32_MAX && !(rb->memoryTypeBits & (1u << ts))) continue;
        keep |= 1u << t;
      }
    if (keep) req->memoryTypeBits = keep;
    else nvk_give_up("no memory type usable on both GPUs");
  }
  uint32_t w = 0, h = 0, l = 0;
  int fmt = 0;
  if (image)
    if (auto it = g.images.find(key); it != g.images.end()) w = it->second.w, h = it->second.h, l = it->second.layers, fmt = (int) it->second.format;
  const bool bigger = rb && (rb->size > ra.size || rb->alignment > ra.alignment || (keep && keep != ra.memoryTypeBits));
  if (!bigger && w < 1024) return;
  static std::atomic<int> n_img {0}, n_buf {0};  // 分開算：buffer 數量多，不可以把影像的額度用完
  if (image ? n_img.fetch_add(1) >= 40 : n_buf.fetch_add(1) >= 10) return;
  logfmt("[VIPLE-DUAL-NVK] memreq %s %llx %ux%u L%u fmt=%d A=%llu/%llu/0x%x B=%llu/%llu/0x%x → 回報 %llu/%llu/0x%x", image ? "image" : "buffer", (unsigned long long) key, w, h, l, fmt,
    (unsigned long long) ra.size, (unsigned long long) ra.alignment, ra.memoryTypeBits, (unsigned long long) (rb ? rb->size : 0), (unsigned long long) (rb ? rb->alignment : 0), rb ? rb->memoryTypeBits : 0u,
    (unsigned long long) req->size, (unsigned long long) req->alignment, req->memoryTypeBits);
}

// 第二張卡上這個影像／buffer 的需求；沒有第二張卡或沒有鏡像回 false。
// 已經放棄分眼也回 false：第二張卡不再配記憶體，不必合併；runtime 接手後在這個裝置建的匯出擷取環，會把查到的大小當成配置大小
// 告訴 server，再放大的話和 AllocMem 實際配的不同，server 匯入會失敗、退路變成沒有畫面
bool nvk_req_b(bool image, uint64_t key, VkMemoryRequirements *rb) {
  *rb = {};
  if (!g.nvk || !g.dev_b || nvk_b_dead()) return false;
  if (image) {
    auto it = g.images.find(key);
    if (it == g.images.end() || !it->second.b || !g.B.img_req) return false;
    g.B.img_req(g.dev_b, it->second.b, rb);
  } else {
    auto it = g.buffers.find(key);
    if (it == g.buffers.end() || !it->second || !g.B.buf_req) return false;
    g.B.buf_req(g.dev_b, as_h<VkBuffer>(it->second), rb);
  }
  return true;
}
void nvk_req(bool image, uint64_t key, VkMemoryRequirements *req) {
  VkMemoryRequirements rb;
  nvk_merge_req(image, key, req, nvk_req_b(image, key, &rb) ? &rb : nullptr);
}

// 專屬配置的大小必須等於驅動回報的值，nvk_merge_req 把它放大過：送第一張卡時改回它自己的需求。
// 主機看得到的記憶體不改：應用程式可能照它自己傳的大小映射
VkDeviceSize nvk_ded_size_a(VkDevice dev, const VkMemoryAllocateInfo *ci) {
  if (type_flags(g.mem_a, ci->memoryTypeIndex) & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) return ci->allocationSize;
  for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext) {
    if (n->sType != VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) continue;
    auto *d = (const VkMemoryDedicatedAllocateInfo *) n;
    VkMemoryRequirements r {};
    if (d->image && g.A.img_req) g.A.img_req(dev, d->image, &r);
    else if (d->buffer && g.A.buf_req) g.A.buf_req(dev, d->buffer, &r);
    if (r.size && r.size < ci->allocationSize) return r.size;
  }
  return ci->allocationSize;
}

// 綁到第二張卡之前核對。不合就放棄分眼、不綁：沒有記憶體或綁錯的影像，第二張卡一用到就是 MMU fault
bool nvk_bind_ok(bool image, uint64_t key, const Mem *m, VkDeviceSize off) {
  if (b_unused()) return false;  // §DUAL-BFAIL：配置失敗過的也不綁，由下一次送出停分眼
  VkMemoryRequirements r;
  if (!nvk_req_b(image, key, &r)) return true;  // 第二張卡沒有這個物件：呼叫端本來就不會綁
  const bool has = m && m->b;
  if (has && off % std::max<VkDeviceSize>(r.alignment, 1) == 0 && off + r.size <= m->size && (m->type_b >= 32 || (r.memoryTypeBits & (1u << m->type_b)))) return true;
  logfmt("[VIPLE-DUAL-NVK] bind-fail %s %llx B 需求 size=%llu align=%llu types=0x%x；offset=%llu，B 那塊 %s size=%llu type=%u", image ? "image" : "buffer", (unsigned long long) key,
    (unsigned long long) r.size, (unsigned long long) r.alignment, r.memoryTypeBits, (unsigned long long) off, has ? "有" : "沒有", (unsigned long long) (m ? m->size : 0), m ? m->type_b : 0u);
  nvk_give_up(has ? "second GPU memory does not fit the object" : "second GPU has no memory for the object");
  return false;
}

// 2 版的查詢：這些函式原本不攔，DXVK 每次都會多進來一次，所以不是 nvk 就什麼都不做、直接往下（不拿鎖、不計數）
VKAPI_ATTR void VKAPI_CALL ImgReq2(VkDevice dev, const VkImageMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *req) {
  auto f = fn2<PFN_vkGetImageMemoryRequirements2>(14, "vkGetImageMemoryRequirements2", "vkGetImageMemoryRequirements2KHR");
  if (f.a) f.a(dev, info, req);
  if (!g.nvk_log || !info || !req) return;
  std::lock_guard lk(g.mu);
  hit("vkGetImageMemoryRequirements2");
  VkMemoryRequirements2 rb {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
  bool has = false;
  if (auto it = g.images.find(K(info->image)); g.nvk && g.dev_b && !nvk_b_dead() && f.b && it != g.images.end() && it->second.b) {
    VkImageMemoryRequirementsInfo2 bi = *info;  // pNext 只可能是平面（plane）的指定，沒有 handle
    bi.image = it->second.b;
    f.b(g.dev_b, &bi, &rb);
    has = true;
  }
  nvk_merge_req(true, K(info->image), &req->memoryRequirements, has ? &rb.memoryRequirements : nullptr);
}
VKAPI_ATTR void VKAPI_CALL BufReq2(VkDevice dev, const VkBufferMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *req) {
  auto f = fn2<PFN_vkGetBufferMemoryRequirements2>(15, "vkGetBufferMemoryRequirements2", "vkGetBufferMemoryRequirements2KHR");
  if (f.a) f.a(dev, info, req);
  if (!g.nvk_log || !info || !req) return;
  std::lock_guard lk(g.mu);
  hit("vkGetBufferMemoryRequirements2");
  nvk_req(false, K(info->buffer), &req->memoryRequirements);
}

// ---------------------------------------------------------------- render pass

void nvk_store_rp(uint64_t key, State::NvkRp &&r) {
  static std::atomic<int> n {0};
  if (n.fetch_add(1) < 40) {
    std::string o;
    nvk_app(o, "[VIPLE-DUAL-NVK] rp %llx subpass=%zu viewMask=", (unsigned long long) key, r.sub.size());
    for (auto &s : r.sub) nvk_app(o, "%x,", s.view_mask);
    for (size_t i = 0; i < r.fmt.size() && i < 12; i++)
      nvk_app(o, " a%zu=f%d load=%u store=%u layout %d→%d", i, (int) r.fmt[i], (unsigned) r.load[i], (unsigned) r.store[i], (int) r.init[i], (int) r.fin[i]);
    for (size_t k = 0; k < r.sub.size() && k < 4; k++) {
      nvk_app(o, " | s%zu color=", k);
      for (uint32_t c : r.sub[k].col) nvk_app(o, "%d,", (int) c);
      o += " resolve=";
      for (uint32_t c : r.sub[k].res) nvk_app(o, "%d,", (int) c);
      nvk_app(o, " depth=%d", (int) r.sub[k].dep);
      if (r.sub[k].dres != VK_ATTACHMENT_UNUSED) nvk_app(o, " depth-resolve=%d", (int) r.sub[k].dres);
    }
    logf(o.c_str());
  }
  g.nvk_rp[key] = std::move(r);
}
template <class A>
void nvk_rp_atts(State::NvkRp &r, const A *a, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    r.init.push_back(a[i].initialLayout), r.fin.push_back(a[i].finalLayout);
    r.load.push_back((uint8_t) a[i].loadOp), r.store.push_back((uint8_t) a[i].storeOp);
    r.fmt.push_back(a[i].format);
  }
}
template <class S>
State::NvkSub nvk_sub(const S &s) {
  State::NvkSub o;
  for (uint32_t i = 0; i < s.colorAttachmentCount; i++) {
    o.col.push_back(s.pColorAttachments[i].attachment);
    o.res.push_back(s.pResolveAttachments ? s.pResolveAttachments[i].attachment : VK_ATTACHMENT_UNUSED);
  }
  if (s.pDepthStencilAttachment) {
    const VkImageLayout l = s.pDepthStencilAttachment->layout;
    o.dep = s.pDepthStencilAttachment->attachment;
    o.dep_ro = l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
  }
  return o;
}
void nvk_note_rp(uint64_t key, const VkRenderPassCreateInfo *ci) {
  State::NvkRp r;
  nvk_rp_atts(r, ci->pAttachments, ci->attachmentCount);
  const VkRenderPassMultiviewCreateInfo *mv = nullptr;
  for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext)
    if (n->sType == VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO) mv = (const VkRenderPassMultiviewCreateInfo *) n;
  for (uint32_t i = 0; i < ci->subpassCount; i++) {
    r.sub.push_back(nvk_sub(ci->pSubpasses[i]));
    if (mv && i < mv->subpassCount) r.any_vm |= r.sub.back().view_mask = mv->pViewMasks[i];
  }
  nvk_store_rp(key, std::move(r));
}
void nvk_note_rp2(uint64_t key, const VkRenderPassCreateInfo2 *ci) {
  State::NvkRp r;
  nvk_rp_atts(r, ci->pAttachments, ci->attachmentCount);
  for (uint32_t i = 0; i < ci->subpassCount; i++) {
    r.sub.push_back(nvk_sub(ci->pSubpasses[i]));
    r.any_vm |= r.sub.back().view_mask = ci->pSubpasses[i].viewMask;
    for (auto *n = (const VkBaseInStructure *) ci->pSubpasses[i].pNext; n; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE)
        if (auto *a = ((const VkSubpassDescriptionDepthStencilResolve *) n)->pDepthStencilResolveAttachment) r.sub.back().dres = a->attachment;
  }
  nvk_store_rp(key, std::move(r));
}

// CreateGP（拿著 g.mu）：pipeline 所屬 subpass 的 viewMask；不是 nvk、不是傳統 render pass 或查不到回 -1（照舊不建單眼版）
int64_t nvk_pipe_vm(const VkGraphicsPipelineCreateInfo &ci) {
  if (!g.nvk || !ci.renderPass) return -1;
  auto r = g.nvk_rp.find(K(ci.renderPass));
  if (r == g.nvk_rp.end() || ci.subpass >= r->second.sub.size()) return -1;
  return r->second.sub[ci.subpass].view_mask;
}

// 深度 resolve 的目標（mp_begin_rp 看不到它）：分眼時每張卡只有自己那一層是對的。它被非分眼的用途讀過（不可分），來源的 MSAA 深度
// 就兩眼都要畫：把來源標成不可分，mvs_rp_decide 看到它就不分眼，其他畫進同一張深度的 render pass 也一起退回兩張卡都畫。
// 不直接把目標交給 mp_begin_rp：和眼睛陣列同一層的附件會被直接認定成眼睛陣列，之後的非分眼用途就不再檢查
void nvk_depth_resolve(const State::NvkRp &R, const std::vector<uint64_t> &fv) {
  if (g_mvs.split <= 0) return;
  auto img = [&](uint32_t i) -> Img * {
    if (i >= fv.size()) return nullptr;
    auto vt = g.views.find(fv[i]);
    auto im = vt == g.views.end() ? g.images.end() : g.images.find(K(vt->second.image));
    return im == g.images.end() || im->second.layers != 2 ? nullptr : &im->second;
  };
  for (auto &s : R.sub) {
    const Img *to = img(s.dres);
    Img *from = to ? img(s.dep) : nullptr;
    if (from && (to->mvs_eye == 2 || to->mvs_dbad)) mvs_unmark(K(g.views.find(fv[s.dep])->second.image), *from, "深度 resolve 到不可分眼的影像");
  }
}

// 決定眼別時看哪幾張附件（編號都小於 na）：各 subpass 的 color 取聯集，同一張只放一次，resolve 掛在它的 color 上；深度取第一個有用到的
struct NvkAtts {
  std::vector<std::pair<uint32_t, uint32_t>> col;  // color、它的 resolve（沒有＝VK_ATTACHMENT_UNUSED）
  uint32_t dep = VK_ATTACHMENT_UNUSED;
};
NvkAtts nvk_atts(const State::NvkRp &R, size_t na) {
  NvkAtts o;
  for (auto &s : R.sub) {
    for (size_t k = 0; k < s.col.size(); k++) {
      if (s.col[k] >= na) continue;
      size_t at = 0;
      while (at < o.col.size() && o.col[at].first != s.col[k]) at++;
      if (at == o.col.size()) o.col.push_back({s.col[k], VK_ATTACHMENT_UNUSED});
      if (s.res[k] < na && o.col[at].second == VK_ATTACHMENT_UNUSED) o.col[at].second = s.res[k];
    }
    if (o.dep == VK_ATTACHMENT_UNUSED && s.dep < na) o.dep = s.dep;
  }
  return o;
}

// 這一層兩張卡都畫兩眼。mvs_tgt 等要留著：眼睛陣列的認定靠這一層的 draw 往回傳
void nvk_unsplit(Cb *c) {
  c->mvs_split = false, c->mvs_vma = c->mvs_vmb = 0;
  c->mp_side = 2, c->mp_eye_side = false, c->mp_tag = 0, c->rp_eye = false;
}

// 這一層寫到的附件在第二張卡上跟不跟得上（Img::b_old，transform feedback 的頂點側取樣要看）。
// 不用 nvk_decide 合成的那一份：它不分唯讀深度，也沒有深度 resolve 的目標
void nvk_note_old(Cb *c, const VkRect2D &area, bool on_b) {
  auto r = g.nvk_rp.find(c->nvk_rp);
  auto f = g.fbs.find(c->nvk_fb);
  if (r == g.nvk_rp.end() || f == g.fbs.end()) return;
  const State::NvkRp &R = r->second;
  const std::vector<uint64_t> &fv = f->second.views;
  const size_t na = std::min(fv.size(), R.fmt.size());
  std::vector<VkRenderingAttachmentInfo> w;
  auto put = [&](uint32_t i, bool resolve) {
    if (i >= na) return;
    VkRenderingAttachmentInfo a {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView = as_h<VkImageView>(fv[i]);
    a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    a.loadOp = resolve ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : (VkAttachmentLoadOp) R.load[i];
    a.storeOp = (VkAttachmentStoreOp) R.store[i];
    w.push_back(a);
  };
  for (auto &s : R.sub) {
    for (uint32_t i : s.col) put(i, false);
    if (!s.dep_ro) put(s.dep, false);
    for (uint32_t i : s.res) put(i, true);
    put(s.dres, true);
  }
  VkRenderingInfo info {VK_STRUCTURE_TYPE_RENDERING_INFO};
  info.renderArea = area;
  info.colorAttachmentCount = (uint32_t) w.size();
  info.pColorAttachments = w.data();
  xfb_note_rp(&info, on_b);
  if (on_b && shr_any()) shr_note_rp(c, &info);  // §DUAL-SHARED
}

// 用 render pass 的紀錄與 framebuffer 的 view 合成等價的 VkRenderingInfo，決定這一層的眼別
void nvk_decide(Cb *c, const State::NvkRp &R, const Fb &F, const VkRect2D &area) {
  const std::vector<uint64_t> &fv = F.views;
  const size_t na = std::min(fv.size(), R.fmt.size());
  auto att = [&](uint32_t i) {
    VkRenderingAttachmentInfo a {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView = i < na ? as_h<VkImageView>(fv[i]) : VK_NULL_HANDLE;
    a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;  // mp_begin_rp 不看
    a.loadOp = i < na ? (VkAttachmentLoadOp) R.load[i] : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.storeOp = i < na ? (VkAttachmentStoreOp) R.store[i] : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    return a;
  };
  const NvkAtts use = nvk_atts(R, na);
  std::vector<VkRenderingAttachmentInfo> cols;
  for (auto &[ci, ri] : use.col) {
    cols.push_back(att(ci));
    if (ri != VK_ATTACHMENT_UNUSED) cols.back().resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT, cols.back().resolveImageView = as_h<VkImageView>(fv[ri]), cols.back().resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
  }
  VkRenderingAttachmentInfo d {};
  // 超過 mp_begin_rp 的附件上限，或 render pass 自己是 multiview：只用來觸發擷取，不分眼
  const bool trig_only = R.any_vm || fv.size() > 12;
  VkRenderingInfo info {VK_STRUCTURE_TYPE_RENDERING_INFO};
  info.renderArea = area;
  info.layerCount = trig_only ? 1 : F.layers;
  // viewMask 一律 0：傳統 render pass 的 viewMask 定死在物件裡，不能像 dynamic rendering 那樣只在 begin 換成單眼
  info.colorAttachmentCount = (uint32_t) cols.size();
  info.pColorAttachments = cols.data();
  if (use.dep != VK_ATTACHMENT_UNUSED) d = att(use.dep), info.pDepthAttachment = &d;
  c->render_w = F.w, c->render_h = F.h;
  c->rp_layers = info.layerCount, c->rp_view_mask = 0;
  nvk_depth_resolve(R, fv);
  // 不設 inside_rp：occlusion query 期間兩張卡都畫整張、只用第一張卡的結果（s1_draw_flags），不在第二張卡開 query 段
  mp_begin_rp(c, &info);
  // 第二張卡這時沒在錄（影子槽用完等）：只屬於右眼的 draw 也要留在第一張卡，不然兩張卡都沒有
  if (trig_only || !c->b_recording) nvk_unsplit(c);
}

// vkCmdBeginRenderPass（拿著 g.mu，B 的 begin 之前）。nvk_log：記這一層碰到哪些附件；nvk：決定眼別、分眼與擷取觸發
void nvk_rp_begin(Cb *c, const VkRenderPassBeginInfo *bi, VkSubpassContents contents) {
  c->nvk_rp = K(bi->renderPass), c->nvk_fb = K(bi->framebuffer);
  c->nvk_rp_sc = 0;
  nvk_stat(kNvkRp, 1);
  auto r = g.nvk_rp.find(c->nvk_rp);
  auto f = g.fbs.find(c->nvk_fb);
  const bool known = r != g.nvk_rp.end() && f != g.fbs.end() && !f->second.views.empty();
  uint8_t sc = 0;
  if (known) {
    const State::NvkRp &R = r->second;
    if (R.sub.size() > 1) nvk_stat(kNvkMultiSub, 1);
    if (R.any_vm) nvk_stat(kNvkViewMask, 1);
    for (uint64_t v : f->second.views)
      if (auto vt = g.views.find(v); vt != g.views.end() && mp_is_sc(K(vt->second.image)))
        sc |= vt->second.n >= 2 ? 3 : (uint8_t) (1u << std::min(vt->second.base, 1u));
    if (sc) nvk_stat(kNvkScRp, 1);
  }
  c->nvk_rp_sc = sc;
  c->nvk_sc |= sc;
  if (g.nvk && known) nvk_decide(c, r->second, f->second, bi->renderArea);
  const uint64_t t = read_tick();
  if (nvk_window(t) && nvk_line()) {
    std::string o;
    nvk_app(o, "[VIPLE-DUAL-NVK] begin tick=%llu cb=%llx%s rp=%llx fb=%llx contents=%d", (unsigned long long) t, (unsigned long long) K(c->app), c->is_secondary ? "(次級)" : "", (unsigned long long) c->nvk_rp,
      (unsigned long long) c->nvk_fb, (int) contents);
    if (f == g.fbs.end()) o += " framebuffer 沒登記";
    else {
      nvk_app(o, " %ux%u L%u%s side=%d split=%d", f->second.w, f->second.h, f->second.layers, (f->second.flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) ? " IMAGELESS" : "", (int) c->mp_side, c->mvs_split ? 1 : 0);
      for (size_t i = 0; i < f->second.views.size() && i < 12; i++) {
        auto vt = g.views.find(f->second.views[i]);
        auto im = vt == g.views.end() ? g.images.end() : g.images.find(K(vt->second.image));
        if (im == g.images.end()) {
          nvk_app(o, " a%zu=?", i);
          continue;
        }
        nvk_app(o, " a%zu=%llx(%ux%u f%d s%u L%u@%u+%d%s%s)", i, (unsigned long long) im->first, im->second.w, im->second.h, (int) im->second.format, (unsigned) im->second.samples, im->second.layers,
          vt->second.base, (int) vt->second.n, mp_is_sc(im->first) ? " XR" : "", im->second.mvs_eye == 1 ? " 眼陣列" : "");
      }
    }
    logf(o.c_str());
  }
}

// 這一層在第二張卡沒有 begin（失敗，或根本沒在錄）：draw 全部回到第一張卡。
// dead：render pass 或 framebuffer 沒有鏡像，之後每一幀都會這樣；目標是 XR swapchain 時右眼永遠是舊畫面，
// 而 taint 連續最多只擋 2 幀、擋太多還會整場改成照送，所以直接放棄分眼
void nvk_rp_no_b(Cb *c, bool dead) {
  nvk_stat(kNvkNoB, 1);
  if (g.split_off || g.b_failed) return;
  nvk_unsplit(c);
  if (dead && c->nvk_rp_sc) nvk_give_up("second GPU cannot begin the render pass that draws the XR swapchain");
  else if (c->nvk_rp_sc || c->mvs_tgt) vs_taint(c, kTaintMatFail);
}

void nvk_rp_end(Cb *c) {
  if (g.nvk) {
    mp_end_rp(c);
    // 附件在 render pass 結束時變成 finalLayout，沒有另外的 barrier。擷取要拿它當 oldLayout
    auto r = g.nvk_rp.find(c->nvk_rp);
    auto f = g.fbs.find(c->nvk_fb);
    if (r != g.nvk_rp.end() && f != g.fbs.end())
      for (size_t i = 0; i < f->second.views.size() && i < r->second.fin.size(); i++)
        if (auto vt = g.views.find(f->second.views[i]); vt != g.views.end()) {
          note_img_layout(vt->second.image, r->second.fin[i]);
          c->lays.push_back({K(vt->second.image), r->second.fin[i]});
        }
  }
  c->nvk_rp = c->nvk_fb = 0;
}

// ---------------------------------------------------------------- 次級 command buffer（規則見檔頭）

constexpr uint32_t kNvkSecProof = 300;    // 沒標 ONE_TIME_SUBMIT 的，要看過幾次「錄一次、執行一次」才分眼
constexpr uint32_t kNvkSecBadMax = 8;     // 視窗裡幾幀不符就不再分眼
constexpr uint64_t kNvkSecBadWin = 600;   // 視窗（tick）

// vkBeginCommandBuffer（拿著 g.mu，B 的影子 begin 之後）
void nvk_sec_begin(Cb *c, const VkCommandBufferBeginInfo *bi) {
  const VkCommandBufferInheritanceInfo *inh = bi->pInheritanceInfo;
  if (!(bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) || !inh || !inh->renderPass) return;  // 不在傳統 render pass 裡的不分眼（規則 6）
  c->nvk_rp = K(inh->renderPass), c->nvk_fb = K(inh->framebuffer);  // 這裡面沒有 BeginRenderPass；query 的統計要知道在 render pass 裡
  if (!inh->framebuffer) nvk_stat(kNvkSecNullFb, 1);
  const bool once = (bi->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0, query = inh->occlusionQueryEnable || inh->pipelineStatistics;
  const char *no = nullptr;
  if (g.nvk) {
    auto r = g.nvk_rp.find(c->nvk_rp);
    auto f = g.fbs.find(c->nvk_fb);
    if (r == g.nvk_rp.end() || f == g.fbs.end() || f->second.views.empty()) no = "不知道畫到哪裡";
    else if (r->second.any_vm || f->second.views.size() > 12) no = "這種 render pass 不分眼";
    else {
      c->nvk_sec = true;
      nvk_decide(c, r->second, f->second, VkRect2D {{0, 0}, {f->second.w, f->second.h}});
      if (g.nvk_sec_off) no = "一再不符";
      else if (query && g.nvk_sec_q) no = "會在 query 期間執行";
      else if (!once && g.nvk_sec_reuse) no = "會重複執行";
      else if (!once && g.nvk_sec_once < kNvkSecProof) no = "還不確定會不會重複執行";
      if (no) nvk_unsplit(c);
    }
  }
  const uint64_t t = read_tick();
  if (nvk_window(t) && nvk_line())
    logfmt("[VIPLE-DUAL-NVK] sec-begin tick=%llu cb=%llx rp=%llx fb=%llx flags=0x%x query=%d B錄=%d side=%d split=%d%s%s", (unsigned long long) t, (unsigned long long) K(c->app), (unsigned long long) c->nvk_rp,
      (unsigned long long) c->nvk_fb, (unsigned) bi->flags, query ? 1 : 0, c->b_recording ? 1 : 0, (int) c->mp_side, c->mvs_split ? 1 : 0, no ? " 不分：" : "", no ? no : "");
}

// 沒標 SIMULTANEOUS_USE 的次級，第一張卡做完就可以再執行；第二張卡可能還在跑上一次，同一條影子不可以再錄進去（VUID-vkCmdExecuteCommands-pCommandBuffers-00091）。
// 比照 s1b_resend 等那一筆做完。回 false＝等不到。找不到送出紀錄＝只是被錄進還沒送的主 command buffer，不必等
bool nvk_sec_idle(const Cb *s, int slot) {
  if (s->ring_st[slot] != 4 || (s->begin_flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)) return true;
  s1b_poll();
  for (int k = 0; k < 64 && s->ring_st[slot] == 4; k++) {
    VkFence f = VK_NULL_HANDLE;
    for (auto &b : g.s1b_subs) {
      if (f || b.b_done || !b.fb) continue;
      for (auto &sl : b.slots)
        if (sl.first == K(s->app) && sl.second == slot) f = b.fb;
    }
    if (!f) break;
    if (!k) nvk_stat(kNvkSecWait, 1);
    if (!s1b_wait_fb(f, "次級 command buffer 再執行一次")) return false;
    s1b_poll();
  }
  return true;
}

// 主 command buffer 目前這一層的目標此刻還可不可以分眼（形狀在錄次級時看過，framebuffer 相同就不會變）。
// 只看決定眼別時看過的那幾張，而且只有「不可分」才算：深度 resolve 的目標、input 附件本來就不認定，值可以一直是 0
//（深度 resolve 的目標變成不可分時，nvk_depth_resolve 會把來源也標掉）。錄次級時看過的都已經是 1，之後只會變成 2。
// 不看主的 mvs_split／mvs_shape：那是開始這一層時定的，之後才認定成眼睛陣列、再錄的次級分了眼也是對的；第二張卡的狀態由 b_run 判斷
bool nvk_tgt_ok(const Cb *c) {
  auto r = g.nvk_rp.find(c->nvk_rp);
  auto f = g.fbs.find(c->nvk_fb);
  if (r == g.nvk_rp.end() || f == g.fbs.end()) return false;
  const std::vector<uint64_t> &fv = f->second.views;
  auto bad = [&](uint32_t i) {
    auto vt = i < fv.size() ? g.views.find(fv[i]) : g.views.end();
    auto im = vt == g.views.end() ? g.images.end() : g.images.find(K(vt->second.image));
    return im != g.images.end() && im->second.layers == 2 && im->second.mvs_eye == 2;
  };
  const NvkAtts use = nvk_atts(r->second, std::min(fv.size(), r->second.fmt.size()));
  for (auto &[ci, ri] : use.col)
    if (bad(ci) || bad(ri)) return false;
  return !bad(use.dep);
}

// vkCmdExecuteCommands 的每一條次級（拿著 g.mu）。b_run：第二張卡也會執行它
void nvk_exec_sec(Cb *c, Cb *s, bool b_run) {
  c->nvk_sc |= s->nvk_sc;
  if (!g.nvk) return;
  const bool cont = (s->begin_flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0;
  // 併回主 command buffer：送出時只看主的。次級那一份不清，它可能再被執行一次
  c->lays.insert(c->lays.end(), s->lays.begin(), s->lays.end());
  if (s->mp_sc_mask) {  // 只有自己開 dynamic rendering 或做複製的次級會有
    c->mp_sc = s->mp_sc;
    for (int e = 0; e < 2; e++)
      if (s->mp_sc_mask & (1u << e)) c->mp_sc_e[e] = s->mp_sc_e[e];
    c->mp_sc_mask |= s->mp_sc_mask;
  }
  if (s->vs_taint) vs_taint(c, s->vs_taint);
  // draw 數的分母。分子（g_mvs.s、n_side）在錄的時候就算了，所以每次錄製只併一次；自己開 dynamic rendering 的由 mp_end_rp 算過
  if (cont && !s->nvk_nexec && s->mp_draws) g_mp.n_eye[s->mp_tag == 1 ? 0 : s->mp_tag == 2 ? 1 : 2] += s->mp_draws;
  s->nvk_nexec++;
  if (!s->has_draw) return;
  if (cont && (!b_run || s->mp_side == 0)) nvk_note_old(c, {}, false);  // 主的 begin 時不知道次級送哪張卡
  if (cont && !(s->begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) && !g.nvk_sec_reuse) {
    if (s->nvk_nexec > 1) {
      g.nvk_sec_reuse = true;
      logfmt("[VIPLE-DUAL-NVK] 次級 command buffer 會重複執行（cb=%llx，之前 %u 次都只執行一次）：沒標 ONE_TIME_SUBMIT 的次級從此不分眼", (unsigned long long) K(s->app), g.nvk_sec_once);
    } else if (g.nvk_sec_once < kNvkSecProof && ++g.nvk_sec_once == kNvkSecProof) {
      logfmt("[VIPLE-DUAL-NVK] 次級 command buffer 連續 %u 次都是錄一次執行一次：開始分眼", kNvkSecProof);
    }
  }
  if (cont && !g.nvk_sec_q && (c->q_active > 0 || !c->aq.empty())) {
    g.nvk_sec_q = true;
    logf("[VIPLE-DUAL-NVK] 次級 command buffer 在 query 期間執行：宣告會在 query 裡執行的次級從此不分眼");
  }
  if (s->nvk_one) nvk_stat(kNvkSecOne, 1);
  const char *why = nullptr;
  bool bad = false;
  if (g.split_off || g.b_failed) {
    if (s->nvk_one) why = "停分眼之前錄的";
  } else if (!b_run) {
    // 整層 B 都沒 begin 時，和眼睛無關的繪圖層不管（桌面視窗每一幀都會這樣，見 nvk_rp_no_b）；只有這一條沒錄到才一律算缺
    const bool only_this = c->b_recording && c->skip_rp == 0;
    if (s->nvk_one || only_this || c->nvk_rp_sc || c->mvs_tgt) why = "第二張卡沒有執行它";
  } else if (s->nvk_sec && s->nvk_one) {
    if (s->nvk_fb != c->nvk_fb) why = "framebuffer 和繼承的不同", bad = true;
    else if ((s->nvk_one & 3) && !nvk_tgt_ok(c)) why = "目標已經不可分眼", bad = true;
    else if ((s->nvk_one & 4) && s->mp_side != c->mp_side) why = "眼別和主 command buffer 不同", bad = true;
  }
  if (!why) return;
  vs_taint(c, kTaintMatFail);
  nvk_stat(kNvkSecBad, 1);
  static std::atomic<int> nl {0};
  if (nl.fetch_add(1) < 20)
    logfmt("[VIPLE-DUAL-NVK] 次級不符 tick=%llu cb=%llx one=%u side=%d／主 side=%d split=%d 執行第 %u 次：%s；這一幀不送", (unsigned long long) read_tick(), (unsigned long long) K(s->app), (unsigned) s->nvk_one, (int) s->mp_side,
      (int) c->mp_side, c->mvs_split ? 1 : 0, s->nvk_nexec, why);
  if (!bad || g.nvk_sec_off) return;
  const uint64_t t = read_tick();
  if (!g.nvk_sec_bad || t - g.nvk_sec_bad_from > kNvkSecBadWin) g.nvk_sec_bad = 0, g.nvk_sec_bad_from = t, g.nvk_sec_bad_tick = t + 1;
  if (t == g.nvk_sec_bad_tick) return;  // 同一幀只算一次
  g.nvk_sec_bad_tick = t;
  if (++g.nvk_sec_bad >= kNvkSecBadMax) {
    g.nvk_sec_off = true;
    logfmt("[VIPLE-DUAL-NVK] 次級 command buffer %llu 幀裡有 %u 幀錄製時與執行時的決定不符：次級從此不分眼（兩張卡都畫兩眼）", (unsigned long long) (t - g.nvk_sec_bad_from + 1), g.nvk_sec_bad);
  }
}

// ---------------------------------------------------------------- 送出

// vkQueueSubmit2（拿著 g.mu，深度 1；vkQueueSubmit 也會轉到這裡）：統計，並執行等著的放棄分眼
void nvk_on_submit(std::unique_lock<DevMu> &lk, uint32_t n, const VkSubmitInfo2 *si) {
  uint32_t ncb = 0;
  uint8_t sc = 0;
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t k = 0; si[i].pCommandBufferInfos && k < si[i].commandBufferInfoCount; k++, ncb++)
      if (Cb *c = cb_of(si[i].pCommandBufferInfos[k].commandBuffer)) sc |= c->nvk_sc;
  nvk_stat(kNvkSubmit, 1);
  if (sc) nvk_stat(kNvkScSubmit, 1);
  const uint64_t t = read_tick();
  if (nvk_window(t) && nvk_line()) logfmt("[VIPLE-DUAL-NVK] submit tick=%llu cb=%u XR 層遮罩=%u", (unsigned long long) t, ncb, (unsigned) sc);
  const uint64_t now = now_ns();
  if (!g.nvk_ns) g.nvk_ns = now, g.nvk_tick = t;
  if (now - g.nvk_ns >= 5000000000ull) {
    const uint64_t df = t > g.nvk_tick ? t - g.nvk_tick : 0;
    const double d = df ? (double) df : 1.0;
    double v[kNvkStats];
    for (int i = 0; i < kNvkStats; i++) v[i] = (double) g.nvk_n[i].exchange(0, std::memory_order_relaxed) / d;
    char b[1200];  // logfmt 的緩衝只有 512，中文一個字 3 位元組，放不下
    snprintf(b, sizeof b, "[VIPLE-DUAL-NVK] stat %.1fs 幀=%llu nvk=%d 每幀：傳統RP=%.1f 畫XR的RP=%.2f 提交=%.1f 碰XR的提交=%.2f 同幀擷取後又畫XR=%.2f 次級CB=%.1f 次級FB為NULL=%.1f RP內query=%.1f B沒begin=%.2f 多subpass=%.1f viewMask非0=%.1f host匯入=%.2f 次級單眼=%.1f 次級不符=%.2f 次級等B=%.2f | 擷取 觸發=%llu 送出=%llu",
      (now - g.nvk_ns) / 1e9, (unsigned long long) df, g.nvk ? 1 : 0, v[kNvkRp], v[kNvkScRp], v[kNvkSubmit], v[kNvkScSubmit], v[kNvkDup], v[kNvkSecondary], v[kNvkSecNullFb], v[kNvkQuery], v[kNvkNoB],
      v[kNvkMultiSub], v[kNvkViewMask], v[kNvkHostImport], v[kNvkSecOne], v[kNvkSecBad], v[kNvkSecWait], (unsigned long long) g_nvk_trig.load(), (unsigned long long) g_nvk_caps.load());
    logf(b);
    g.nvk_ns = now, g.nvk_tick = t;
  }
  if (!g.nvk || !g.out_local) return;
  const bool stop = g_nvk_stop.load(std::memory_order_acquire);
  // runtime 要接手擷取：先關掉已經開的連線（同一眼不可以有兩條）。之前已經停分眼的也要關
  if (stop && (g.cap_sock >= 0 || g.cap_sock2 >= 0)) mp_cap_reset(lk);
  if (g.split_off || !(g.nvk_give || stop)) return;
  if (stop) {
    // 不回報「中途停分眼」，狀態由 nvk_state_for_runtime 改
    std::string why;
    uint32_t reason;
    {
      std::lock_guard ak(g_dual_abandon_mu);
      why = g_nvk_why, reason = g_nvk_reason;
    }
    split_disable(why.c_str(), reason, false);
  } else {
    split_disable(g.nvk_give_why.c_str(), g.nvk_give_reason);
  }
}

// 影像目前的 layout；不知道時 runtime 對 Vulkan binding 的約定是 COLOR_ATTACHMENT_OPTIMAL
VkImageLayout nvk_src_layout(const Img &im) {
  const VkImageLayout l = im.sub_layout != VK_IMAGE_LAYOUT_UNDEFINED ? im.sub_layout : im.layout;
  return g.nvk && l == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : l;
}
