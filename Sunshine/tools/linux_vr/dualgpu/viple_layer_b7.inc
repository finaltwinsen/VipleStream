// SPDX-License-Identifier: GPL-3.0-only
// 第四輪：DXVK（dynamic rendering、synchronization2、vkQueueSubmit2）與
// VIPLE_MIRROR_SPLIT=viewport。這個檔在 viple_layer.cpp 的匿名命名空間裡被引入。

size_t feat_struct_size(VkStructureType t) {
  switch (t) {
#include "viple_feat_size.inc"
    default: return 0;
  }
}

// loader 1.4.363 的 VkLayerDispatchTable：magic 後面依序是函式指標。
// 索引對過 QueueSubmit(3) 與 CmdDraw(110)，才讀 1.3 之後的欄位。
static constexpr uint64_t kDispMagic = 0x10ADED040410ADEDULL;

template <class T>
PFN_vkVoidFunction as_pfn(T fn) {
  PFN_vkVoidFunction out = nullptr;
  static_assert(sizeof(T) == sizeof(out));
  std::memcpy(&out, &fn, sizeof out);
  return out;
}

template <class T>
T from_pfn(PFN_vkVoidFunction fn) {
  T out = nullptr;
  static_assert(sizeof(T) == sizeof(fn));
  std::memcpy(&out, &fn, sizeof out);
  return out;
}

void *pfn_addr(PFN_vkVoidFunction fn) {
  void *p = nullptr;
  std::memcpy(&p, &fn, sizeof p);
  return p;
}

bool ptr_in_lib(PFN_vkVoidFunction fn, const char *frag) {
  if (!fn || !frag) return false;
  vos::ModInfo info {};
  if (!vos::module_of(pfn_addr(fn), &info) || !info.file) return false;
  return std::strstr(info.file, frag) != nullptr;
}

// 驅動本體的進入點。loader trampoline 會再查這張表，表是空的就會崩，不能拿來借。
bool driver_leaf(PFN_vkVoidFunction fn) {
  if (!fn) return false;
  if (ptr_in_lib(fn, vos::kLayerLibFrag)) return false;
  if (ptr_in_lib(fn, vos::kLoaderLibFrag)) return false;
  return true;
}

PFN_vkVoidFunction disp_leaf(VkDevice dev, int idx, PFN_vkVoidFunction qsubmit, PFN_vkVoidFunction draw) {
  if (!dev || idx < 0 || idx > 220) return nullptr;
  auto *base = *(unsigned char **) dev;
  if (!base) return nullptr;
  uint64_t magic = 0;
  std::memcpy(&magic, base, sizeof magic);
  if (magic != kDispMagic) return nullptr;
  auto *fns = (PFN_vkVoidFunction *) (base + sizeof magic);
  if (qsubmit && fns[3] != qsubmit) return nullptr;
  if (draw && fns[110] != draw) return nullptr;
  PFN_vkVoidFunction fn = fns[idx];
  return driver_leaf(fn) ? fn : nullptr;
}

template <class T>
void take_leaf(T &dst, T src, int &n) {
  if (dst || !driver_leaf(as_pfn(src))) return;
  dst = src;
  n++;
}

void boost_b_extensions() {
  if (!g.next_gipa || !g.instance || !g.phys_b) return;
  auto en = (PFN_vkEnumerateDeviceExtensionProperties) g.next_gipa(g.instance, "vkEnumerateDeviceExtensionProperties");
  if (!en) return;
  uint32_t n = 0;
  if (en(g.phys_b, nullptr, &n, nullptr) != VK_SUCCESS || !n) return;
  std::vector<VkExtensionProperties> props(n);
  if (en(g.phys_b, nullptr, &n, props.data()) != VK_SUCCESS) return;
  std::vector<const char *> want {
    "VK_KHR_synchronization2",
    "VK_KHR_dynamic_rendering",
    "VK_KHR_copy_commands2",
    "VK_EXT_extended_dynamic_state",
    "VK_EXT_extended_dynamic_state2",
    "VK_EXT_extended_dynamic_state3",
  };
  if (g.nvk) want.push_back(vos::kExternalMemoryExt);  // 匯出擷取環用；DXVK 自己會開，原生的引擎不一定
  int added = 0;
  for (const char *w : want) {
    bool has = false;
    for (auto &s : g.exts)
      if (s == w) has = true;
    if (has) continue;
    bool sup = false;
    for (uint32_t i = 0; i < n; i++)
      if (std::strcmp(props[i].extensionName, w) == 0) sup = true;
    if (!sup) continue;
    g.exts.emplace_back(w);
    added++;
  }
  if (!added) {
    logf("GPU B 沒有可再補的同步／動態繪製擴充（驅動已把它們當成核心，或不廣告）");
    return;
  }
  g.ext_ptrs.clear();
  g.ext_ptrs.reserve(g.exts.size());
  for (auto &s : g.exts) g.ext_ptrs.push_back(s.c_str());
  logfmt("GPU B 額外啟用 %d 個已升級成核心的擴充，讓驅動交出 vkQueueSubmit2 這類進入點", added);
}

// 第一筆 vkQueueSubmit2 在帕魯上直接 0xc0000005。階段號讓訊號處理器寫得出死在哪。
volatile sig_atomic_t g_sub_phase = 0;

void note_phase(int p) { g_sub_phase = p; g_b8e_phase = p; }

void arm_segv() {
  static int armed = 0;
  if (armed) return;
  armed = 1;
  // Wine 自己靠 SIGSEGV 做例外處理，預設不可以搶；要看 layer 死在哪一步才開
  const char *e = vcfg("VIPLE_MIRROR_SEGV");
  if (!e || e[0] != '1') return;
  vos::install_segv_report(&g_sub_phase);  // 處理程式在 vos::segv_handler（Linux）／vos::segv_filter（Windows）
}

void log_proc(const char *tag, const void *fn) {
  vos::ModInfo info {};
  const char *name = "?";
  const char *file = "?";
  if (fn && vos::module_of(fn, &info)) {
    if (info.sym) name = info.sym;
    if (info.file) file = info.file;
  }
  logfmt("%s %p %s %s", tag, fn, file, name);
}

// 只記前幾筆，把 pNext、semaphore、command buffer 有沒有影子寫出來。帕魯當掉前沒有這段。
void log_submit_shape(uint32_t n, const VkSubmitInfo2 *si) {
  static int logged = 0;
  if (logged >= 6 || !si) return;
  logged++;
  uint32_t ncb = 0, nwait = 0, nsig = 0;
  for (uint32_t i = 0; i < n; i++) {
    ncb += si[i].commandBufferInfoCount;
    nwait += si[i].waitSemaphoreInfoCount;
    nsig += si[i].signalSemaphoreInfoCount;
  }
  logfmt("submit2 形狀 #%d n=%u cb=%u wait=%u sig=%u dev_b=%d", logged, n, ncb, nwait, nsig, g.dev_b ? 1 : 0);
  for (uint32_t i = 0; i < n && i < 3; i++) {
    int st0 = 0, st1 = 0;
    auto *p = (const VkBaseInStructure *) si[i].pNext;
    if (p) {
      st0 = (int) p->sType;
      if (p->pNext) st1 = (int) ((const VkBaseInStructure *) p->pNext)->sType;
    }
    uint64_t val = 0;
    int sem_pn = 0;
    if (si[i].signalSemaphoreInfoCount && si[i].pSignalSemaphoreInfos) {
      val = si[i].pSignalSemaphoreInfos[0].value;
      if (si[i].pSignalSemaphoreInfos[0].pNext)
        sem_pn = (int) ((const VkBaseInStructure *) si[i].pSignalSemaphoreInfos[0].pNext)->sType;
    }
    uint64_t wval = 0;
    if (si[i].waitSemaphoreInfoCount && si[i].pWaitSemaphoreInfos) wval = si[i].pWaitSemaphoreInfos[0].value;
    logfmt("  批 %u flags=%u cb=%u wait=%u sig=%u pNext=%d,%d sig0=%llu wait0=%llu sig_pNext=%d", i, (unsigned) si[i].flags,
      si[i].commandBufferInfoCount, si[i].waitSemaphoreInfoCount, si[i].signalSemaphoreInfoCount, st0, st1, (unsigned long long) val,
      (unsigned long long) wval, sem_pn);
    if (!si[i].pCommandBufferInfos && si[i].commandBufferInfoCount) {
      logfmt("  批 %u 的 pCommandBufferInfos 是空的", i);
      continue;
    }
    uint32_t known = 0, shadow = 0, rec = 0;
    for (uint32_t k = 0; si[i].pCommandBufferInfos && k < si[i].commandBufferInfoCount; k++) {
      Cb *c = cb_of(si[i].pCommandBufferInfos[k].commandBuffer);
      if (c) known++;
      if (c && c->b) shadow++;
      if (c && c->b_recording) rec++;
      if (k < 4) {
        int cpn = 0;
        if (si[i].pCommandBufferInfos[k].pNext)
          cpn = (int) ((const VkBaseInStructure *) si[i].pCommandBufferInfos[k].pNext)->sType;
        logfmt("    cb[%u] known=%d shadow=%d recording=%d mask=%u pNext=%d", k, c ? 1 : 0, (c && c->b) ? 1 : 0, (c && c->b_recording) ? 1 : 0,
          si[i].pCommandBufferInfos[k].deviceMask, cpn);
      }
    }
    logfmt("  批 %u known=%u shadow=%u recording=%u", i, known, shadow, rec);
  }
}

void resolve_b_entrypoints() {
  if (g.bq_on) return;  // 已經換成編進佇列的版本
  note_phase(30);
  if (g.B.queue_submit2 && g.B.cmd_begin_rendering && g.B.cmd_end_rendering && g.B.cmd_barrier2 && g.B.cmd_vp_count && g.B.cmd_sc_count &&
      g.B.cmd_bind_sets2 && g.B.cmd_cull && g.B.cmd_i2b2)
    return;
  auto grab_a = [&](auto &slot, const char *a, const char *b) {
    if (slot || !g.next_gdpa || !devA()) return;
    using Fn = std::decay_t<decltype(slot)>;
    slot = from_pfn<Fn>(g.next_gdpa(devA(), a));
    if (!slot && b) slot = from_pfn<Fn>(g.next_gdpa(devA(), b));
  };
  grab_a(g.A.queue_submit2, "vkQueueSubmit2", "vkQueueSubmit2KHR");
  grab_a(g.A.cmd_barrier2, "vkCmdPipelineBarrier2", "vkCmdPipelineBarrier2KHR");
  grab_a(g.A.cmd_begin_rendering, "vkCmdBeginRendering", "vkCmdBeginRenderingKHR");
  grab_a(g.A.cmd_end_rendering, "vkCmdEndRendering", "vkCmdEndRenderingKHR");
  grab_a(g.A.cmd_copy_buf2, "vkCmdCopyBuffer2", "vkCmdCopyBuffer2KHR");
  grab_a(g.A.cmd_copy_img2, "vkCmdCopyImage2", "vkCmdCopyImage2KHR");
  grab_a(g.A.cmd_b2i2, "vkCmdCopyBufferToImage2", "vkCmdCopyBufferToImage2KHR");
  grab_a(g.A.cmd_i2b2, "vkCmdCopyImageToBuffer2", "vkCmdCopyImageToBuffer2KHR");
  grab_a(g.A.cmd_blit2, "vkCmdBlitImage2", "vkCmdBlitImage2KHR");
  grab_a(g.A.cmd_vp_count, "vkCmdSetViewportWithCount", "vkCmdSetViewportWithCountEXT");
  grab_a(g.A.cmd_sc_count, "vkCmdSetScissorWithCount", "vkCmdSetScissorWithCountEXT");
  grab_a(g.A.cmd_bind_sets2, "vkCmdBindDescriptorSets2", "vkCmdBindDescriptorSets2KHR");
  grab_a(g.A.cmd_cull, "vkCmdSetCullMode", "vkCmdSetCullModeEXT");
  grab_a(g.A.cmd_front, "vkCmdSetFrontFace", "vkCmdSetFrontFaceEXT");
  grab_a(g.A.cmd_topo, "vkCmdSetPrimitiveTopology", "vkCmdSetPrimitiveTopologyEXT");
  grab_a(g.A.cmd_depth_test, "vkCmdSetDepthTestEnable", "vkCmdSetDepthTestEnableEXT");
  grab_a(g.A.cmd_depth_write, "vkCmdSetDepthWriteEnable", "vkCmdSetDepthWriteEnableEXT");
  grab_a(g.A.cmd_depth_cmp, "vkCmdSetDepthCompareOp", "vkCmdSetDepthCompareOpEXT");
  grab_a(g.A.cmd_rast_discard, "vkCmdSetRasterizerDiscardEnable", "vkCmdSetRasterizerDiscardEnableEXT");
  grab_a(g.A.cmd_restart, "vkCmdSetPrimitiveRestartEnable", "vkCmdSetPrimitiveRestartEnableEXT");
  grab_a(g.A.cmd_dbias_en, "vkCmdSetDepthBiasEnable", "vkCmdSetDepthBiasEnableEXT");
  grab_a(g.A.cmd_stencil_test, "vkCmdSetStencilTestEnable", "vkCmdSetStencilTestEnableEXT");
  int from_table = 0, from_a = 0;
  auto fill = [&](auto &dst, auto a_slot, int idx) {
    if (dst) return;
    using Fn = std::decay_t<decltype(dst)>;
    note_phase(31);
    take_leaf(dst, from_pfn<Fn>(disp_leaf(g.dev_b, idx, as_pfn(g.B.queue_submit), as_pfn(g.B.cmd_draw))), from_table);
    take_leaf(dst, (Fn) a_slot, from_a);
    note_phase(32);
    take_leaf(dst, from_pfn<Fn>(disp_leaf(devA(), idx, as_pfn(g.A.queue_submit), as_pfn(g.A.cmd_draw))), from_a);
  };
  fill(g.B.queue_submit2, g.A.queue_submit2, 156);
  fill(g.B.cmd_barrier2, g.A.cmd_barrier2, 154);
  fill(g.B.cmd_begin_rendering, g.A.cmd_begin_rendering, 169);
  fill(g.B.cmd_end_rendering, g.A.cmd_end_rendering, 170);
  fill(g.B.cmd_copy_buf2, g.A.cmd_copy_buf2, 157);
  fill(g.B.cmd_copy_img2, g.A.cmd_copy_img2, 158);
  fill(g.B.cmd_b2i2, g.A.cmd_b2i2, 159);
  fill(g.B.cmd_i2b2, g.A.cmd_i2b2, 160);
  fill(g.B.cmd_blit2, g.A.cmd_blit2, 167);
  fill(g.B.cmd_vp_count, g.A.cmd_vp_count, 174);
  fill(g.B.cmd_sc_count, g.A.cmd_sc_count, 175);
  fill(g.B.cmd_bind_sets2, g.A.cmd_bind_sets2, 196);
  fill(g.B.cmd_cull, g.A.cmd_cull, 171);
  fill(g.B.cmd_front, g.A.cmd_front, 172);
  fill(g.B.cmd_topo, g.A.cmd_topo, 173);
  fill(g.B.cmd_depth_test, g.A.cmd_depth_test, 177);
  fill(g.B.cmd_depth_write, g.A.cmd_depth_write, 178);
  fill(g.B.cmd_depth_cmp, g.A.cmd_depth_cmp, 179);
  fill(g.B.cmd_rast_discard, g.A.cmd_rast_discard, 183);
  fill(g.B.cmd_restart, g.A.cmd_restart, 185);
  fill(g.B.cmd_dbias_en, g.A.cmd_dbias_en, 184);
  fill(g.B.cmd_stencil_test, g.A.cmd_stencil_test, 181);
  if (!g.dxvk_ep_logged) {
    g.dxvk_ep_logged = true;
    const char *where = "none";
    if (g.B.queue_submit2) where = ptr_in_lib(as_pfn(g.B.queue_submit2), vos::kLoaderLibFrag) ? "loader" : "driver";
    logfmt("GPU B 進入點 submit2=%s begin=%d barrier2=%d vp=%d bind2=%d（dispatch 表 %d、向 A 借 %d）", where,
      g.B.cmd_begin_rendering ? 1 : 0, g.B.cmd_barrier2 ? 1 : 0, g.B.cmd_vp_count ? 1 : 0, g.B.cmd_bind_sets2 ? 1 : 0, from_table, from_a);
  }
}

void init_split() {
  if (g.split_inited) return;
  g.split_inited = true;
  mp_mode();
  const char *e = vcfg("VIPLE_MIRROR_SPLIT");
  if (e && std::strcmp(e, "viewport") == 0) {
    g.split_viewport = true;
    logf("分眼模式 viewport：同一張 render target，左半的 draw 只在 GPU A，右半只在 GPU B");
    logf("全畫面（viewport 跨過中線或蓋滿）兩邊都畫");
    logf("swapchain 影像改回代理，Present 前 blit 回真的");
    const char *oe = vcfg("VIPLE_MIRROR_OUT");
    if (oe && std::strcmp(oe, "local") == 0) {
      g.out_local = true;
      const char *pe = vcfg("VIPLE_MIRROR_PROTO");
      g.proto_x2 = pe && std::strcmp(pe, "vxr1x2") == 0;
      logfmt("擷取協定：%s", g.proto_x2 ? "vxr1x2（兩條 VXR1：capture.sock，各帶 uuid 與眼別）" : "VXR2（capture-dual.sock，一條帶兩眼）");
      const char *ve = vcfg("VIPLE_MIRROR_VERIFY");
      g.verify = ve && ve[0] == 'A' ? 1 : (ve && ve[0] == 'B' ? 2 : 0);
      logfmt("輸出 local：不貼回，A 擷取並排 RT 左半進 A 的環、B 擷取右半進 B 的環；主機記憶體用 CPU 影子各寫一份；verify=%d", g.verify);
    }
  } else if (e && std::strcmp(e, "eye") == 0) {
    // 第 1 階段：B8 把預設改成直通之後，eye_state 分眼（OpenXR 合成程式）就沒有路可走了。
    // eye 模式照 B7 之前的行為：建 GPU B，依 eye_state 分眼，兩眼各進自己那張卡的擷取環。
    g.split_eye = true;
    logf("分眼模式 eye：依 eye_state 的眼別分眼（B7 之前的路徑），建立 GPU B");
  } else {
    logf("直通：未設 VIPLE_MIRROR_SPLIT=viewport|eye，不建立 GPU B、不鏡像");
  }
}

uint64_t split_wait_ns() {
  static uint64_t cached = 0;
  if (cached) return cached;
  unsigned ms = 30000;
  const char *e = vcfg("VIPLE_MIRROR_WAIT_MS");
  if (e && e[0]) {
    int v = std::atoi(e);
    if (v >= 1000 && v <= 120000) ms = (unsigned) v;
  }
  cached = (uint64_t) ms * 1000000ull;
  logfmt("分眼等待 fence 上限 %u ms（可用 VIPLE_MIRROR_WAIT_MS 改）", ms);
  return cached;
}

bool s1_is_eye_rt(const Img &im);
void capture_device_features(const void *pnext) {
  g.feat_nodes.clear();
  g.feat_head = nullptr;
  g.feat_has_features2 = false;
  g.feat_skipped = 0;
  const auto *n = (const VkBaseInStructure *) pnext;
  while (n) {
    VkStructureType st = n->sType;
    const auto *nxt = n->pNext;
    if (st == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO || st == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO ||
        st == VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO || st == VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT) {
      logfmt("裝置功能鏈略過 sType=%d", (int) st);
      n = nxt;
      continue;
    }
    size_t sz = feat_struct_size(st);
    if (!sz) {
      g.feat_skipped++;
      logfmt("裝置功能鏈不認得 sType=%d，GPU B 不帶這個節點", (int) st);
      n = nxt;
      continue;
    }
    if (st == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) g.feat_has_features2 = true;
    g.feat_nodes.emplace_back(sz);
    std::memcpy(g.feat_nodes.back().data(), n, sz);
    n = nxt;
  }
  for (size_t i = 0; i < g.feat_nodes.size(); i++) {
    auto *b = (VkBaseOutStructure *) g.feat_nodes[i].data();
    b->pNext = (i + 1 < g.feat_nodes.size()) ? (VkBaseOutStructure *) g.feat_nodes[i + 1].data() : nullptr;
  }
  if (!g.feat_nodes.empty()) g.feat_head = g.feat_nodes[0].data();
  logfmt("GPU B 功能鏈節點 %zu，略過不認得 %d，features2=%d", g.feat_nodes.size(), g.feat_skipped, g.feat_has_features2 ? 1 : 0);
}

void *filter_pipe_pnext(const void *pnext, std::vector<std::vector<uint8_t>> &store) {
  store.clear();
  const auto *n = (const VkBaseInStructure *) pnext;
  while (n) {
    size_t sz = 0;
    switch (n->sType) {
      case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: sz = sizeof(VkPipelineRenderingCreateInfo); break;
      case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO: sz = sizeof(VkPipelineCreateFlags2CreateInfo); break;
      case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO: sz = sizeof(VkPipelineRobustnessCreateInfo); break;
      case VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO: sz = sizeof(VkRenderingAttachmentLocationInfo); break;
      case VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO: sz = sizeof(VkRenderingInputAttachmentIndexInfo); break;
      case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD: sz = sizeof(VkAttachmentSampleCountInfoAMD); break;
      case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO: break;  // 只是回報編譯時間，第二張卡不需要
      case VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR:
        if (g.nvk) {  // 照值複製：少了它第二張卡的著色密度會不同
          sz = sizeof(VkPipelineFragmentShadingRateStateCreateInfoKHR);
          break;
        }
        [[fallthrough]];
      default:
        miss("vkCreateGraphicsPipelines.pNext");
        if (g.missed["vkCreateGraphicsPipelines.pNext"] <= 4) logfmt("pipeline pNext 略過 sType=%d", (int) n->sType);
        break;
    }
    if (sz) {
      store.emplace_back(sz);
      std::memcpy(store.back().data(), n, sz);
    }
    n = n->pNext;
  }
  for (size_t i = 0; i < store.size(); i++) {
    auto *b = (VkBaseOutStructure *) store[i].data();
    b->pNext = (i + 1 < store.size()) ? (VkBaseOutStructure *) store[i + 1].data() : nullptr;
  }
  return store.empty() ? nullptr : store[0].data();
}

// ---------------------------------------------------------------- viewport 分眼的貼回

int bpp_of_format(VkFormat fmt) {
  switch (fmt) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_B8G8R8A8_UINT:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
      return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R32G32B32A32_UINT:
      return 16;
    default: return 0;
  }
}

bool split_ensure_pool(bool on_b) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkCommandPool &pool = on_b ? g.split_pool_b : g.split_pool_a;
  VkCommandBuffer &cb = on_b ? g.split_cb_b : g.split_cb_a;
  VkFence &fen = on_b ? g.split_fence_b : g.split_fence_a;
  if (pool && cb && fen) {
    if (on_b || g.split_dev_a == dev) return true;
    // A 的 pool／CB／fence 屬於上一個裝置，丟掉重建（B 的裝置不換，直接沿用）。
    pool = VK_NULL_HANDLE;
    cb = VK_NULL_HANDLE;
    fen = VK_NULL_HANDLE;
  }
  if (!d.create_cpool || !d.alloc_cb || !d.create_fence || !dev) return false;
  VkCommandPoolCreateInfo pi {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pi.queueFamilyIndex = on_b ? map_fam_b(g.qfam_a) : g.qfam_a;
  if (d.create_cpool(dev, &pi, nullptr, &pool) != VK_SUCCESS) return false;
  VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  if (d.alloc_cb(dev, &ai, &cb) != VK_SUCCESS) return false;
  VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (d.create_fence(dev, &fi, nullptr, &fen) != VK_SUCCESS) return false;
  if (!on_b) g.split_dev_a = dev;
  return true;
}

bool split_ensure_buf(bool on_b, VkDeviceSize bytes) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkBuffer &buf = on_b ? g.split_buf_b : g.split_buf_a;
  VkDeviceMemory &mem = on_b ? g.split_mem_b : g.split_mem_a;
  void *&ptr = on_b ? g.split_ptr_b : g.split_ptr_a;
  auto &mp = on_b ? g.mem_b : g.mem_a;
  if (buf && (on_b ? g.split_cap : g.split_cap) >= bytes && ptr) return true;
  if (ptr && d.unmap_mem) d.unmap_mem(dev, mem);
  ptr = nullptr;
  if (buf && d.destroy_buffer) d.destroy_buffer(dev, buf, nullptr);
  if (mem && d.free_mem) d.free_mem(dev, mem, nullptr);
  buf = VK_NULL_HANDLE;
  mem = VK_NULL_HANDLE;
  if (!d.create_buffer || !d.buf_req || !d.alloc_mem || !d.bind_buf || !d.map_mem) return false;
  VkBufferCreateInfo ci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = bytes;
  ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (d.create_buffer(dev, &ci, nullptr, &buf) != VK_SUCCESS) return false;
  VkMemoryRequirements req {};
  d.buf_req(dev, buf, &req);
  uint32_t ty = pick_type(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (ty == UINT32_MAX) return false;
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ty;
  if (d.alloc_mem(dev, &ai, nullptr, &mem) != VK_SUCCESS) return false;
  if (d.bind_buf(dev, buf, mem, 0) != VK_SUCCESS) return false;
  if (d.map_mem(dev, mem, 0, req.size, 0, &ptr) != VK_SUCCESS) return false;
  return true;
}

// 右半的像素留在主機上。DXVK 之後用自己以為的 layout 來讀時，先照那份重寫，避免色附件壓縮標記把剛貼上的右半解回清除色。
HalfSnap *find_snap(uint64_t img) {
  for (auto &s : g.snaps)
    if (s.img == img && !s.bytes.empty()) return &s;
  return nullptr;
}

void save_snap(uint64_t img, const void *p, size_t n, uint32_t x, uint32_t w, uint32_t h) {
  if (!img || !p || !n) return;
  int slot = -1, empty = -1;
  for (int i = 0; i < 6; i++) {
    if (g.snaps[i].img == img) {
      slot = i;
      break;
    }
    if (empty < 0 && g.snaps[i].bytes.empty()) empty = i;
  }
  if (slot < 0) slot = empty >= 0 ? empty : (g.snap_rr++ % 6);
  HalfSnap &s = g.snaps[slot];
  s.img = img;
  s.bytes.assign((const uint8_t *) p, (const uint8_t *) p + n);
  s.x = x;
  s.w = w;
  s.h = h;
}

void record_half(bool on_b, VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkBuffer buf, bool to_buf, uint32_t x, uint32_t w, uint32_t h, VkImageLayout final_layout = VK_IMAGE_LAYOUT_UNDEFINED) {
  Disp &d = own_disp(on_b);
  VkImageLayout old = layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED ? VK_IMAGE_LAYOUT_GENERAL : layout;
  if (final_layout == VK_IMAGE_LAYOUT_UNDEFINED || final_layout == VK_IMAGE_LAYOUT_PREINITIALIZED) final_layout = old;
  // 用 GENERAL 搬。右半若寫進 COLOR_ATTACHMENT 再轉去 TRANSFER_SRC，NVIDIA 會沿用清除時的壓縮標記，右半變黑、左半還在。
  VkImageLayout xfer = VK_IMAGE_LAYOUT_GENERAL;
  cmd_barrier_one(on_b, cb, img, old, xfer,
    VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    to_buf ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkBufferImageCopy reg {};
  reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  reg.imageOffset = {(int32_t) x, 0, 0};
  reg.imageExtent = {w, h, 1};
  if (to_buf) {
    if (d.cmd_i2b) d.cmd_i2b(cb, img, xfer, buf, 1, &reg);
  } else if (d.cmd_b2i) d.cmd_b2i(cb, buf, img, xfer, 1, &reg);
  if (final_layout != xfer) {
    cmd_barrier_one(on_b, cb, img, xfer, final_layout,
      to_buf ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  }
}

bool composite_right(std::unique_lock<DevMu> &lk, VkQueue queue, VkImage img, VkImageLayout layout) {
  auto it = g.images.find(K(img));
  if (it == g.images.end() || !it->second.b || !it->second.w || !it->second.h) {
    miss("貼回找不到影像");
    return false;
  }
  Img im = it->second;
  int bpp = bpp_of_format(im.format);
  if (bpp == 0) {
    logfmt("貼回不支援的格式 %d", (int) im.format);
    return false;
  }
  if ((im.usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) != (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
    logfmt("影像沒有 transfer usage 0x%x，右半無法貼回", im.usage);
    return false;
  }
  uint32_t x = im.w / 2;
  uint32_t hw = im.w - x;
  if (hw == 0) return false;
  VkDeviceSize bytes = (VkDeviceSize) hw * (VkDeviceSize) im.h * (VkDeviceSize) bpp;
  if (bytes > 128ull * 1024ull * 1024ull) {
    logfmt("右半 %llu bytes 超過暫存上限，不貼", (unsigned long long) bytes);
    return false;
  }
  if (!split_ensure_pool(false) || !split_ensure_pool(true)) {
    logf("貼回的 command pool 建立失敗");
    return false;
  }
  // 兩張卡的暫存要一樣大。先記需求，兩邊都建完再寫 split_cap。
  VkDeviceSize need = bytes;
  if (g.split_cap < need) {
    g.split_cap = 0;
    if (!split_ensure_buf(true, need) || !split_ensure_buf(false, need)) {
      logf("貼回的暫存 buffer 建立失敗");
      return false;
    }
    g.split_cap = need;
  }
  if (!g.queue_b || !g.B.begin_cb || !g.B.end_cb || !g.A.begin_cb || !g.A.end_cb) return false;
  auto submit_one = [&](bool on_b, VkImage image, VkBuffer buf, bool to_buf, VkFence fen) -> VkResult {
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    VkQueue q = on_b ? g.queue_b : queue;
    VkCommandBuffer cb = on_b ? g.split_cb_b : g.split_cb_a;
    if (d.reset_fences) d.reset_fences(dev, 1, &fen);
    if (d.reset_cb) d.reset_cb(cb, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d.begin_cb(cb, &bi) != VK_SUCCESS) return VK_ERROR_INITIALIZATION_FAILED;
    record_half(on_b, cb, image, layout, buf, to_buf, x, hw, im.h);
    if (d.end_cb(cb) != VK_SUCCESS) return VK_ERROR_INITIALIZATION_FAILED;
    VkCommandBufferSubmitInfo cbi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cb;
    VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    if (on_b) upload_wait_all();  // §UPLOAD-PAR：B 的提交之前等上傳拷貝做完
    if (d.queue_submit2) return d.queue_submit2(q, 1, &si, fen);
    if (!d.queue_submit) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkSubmitInfo si1 {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si1.commandBufferCount = 1;
    si1.pCommandBuffers = &cb;
    return d.queue_submit(q, 1, &si1, fen);
  };
  if (g.b_failed || !g.dev_b) return false;
  VkFence fb = g.split_fence_b;
  VkDevice db = g.dev_b;
  VkResult rb = submit_one(true, im.b, g.split_buf_b, true, fb);
  if (rb != VK_SUCCESS) {
    logfmt("貼回：GPU B 拷貝失敗 %d", (int) rb);
    return false;
  }
  // 等的時候不放鎖。放鎖的話另一條緒會把下一幀的清除送進來，或搶同一條貼回 command buffer。
  VkResult wr = g.B.wait_fences ? g.B.wait_fences(db, 1, &fb, VK_TRUE, split_wait_ns()) : VK_ERROR_INITIALIZATION_FAILED;
  if (wr != VK_SUCCESS) {
    logfmt("貼回：等 GPU B 失敗 %d", (int) wr);
    return false;
  }
  std::memcpy(g.split_ptr_a, g.split_ptr_b, (size_t) bytes);
  g.xgpu_bytes += bytes;  // B 讀出、寫進 A：跨卡
  size_t sample_at = 0;
  if (g.split_ptr_b && bytes >= 16) {
    sample_at = (size_t) (hw / 2) * (size_t) bpp + (size_t) (im.h / 2) * (size_t) hw * (size_t) bpp;
    if (sample_at + 4 > (size_t) bytes) sample_at = 0;
  }
  bool present_black = false;
  if (g.split_ptr_b && bpp == 4 && sample_at + 4 <= (size_t) bytes) {
    const auto *pb = (const uint8_t *) g.split_ptr_b;
    if (g.split_composite < 4)
      logfmt("GPU B 右半中央=%u,%u,%u,%u layout=%d fmt=%d img=%llx", pb[sample_at], pb[sample_at + 1], pb[sample_at + 2], pb[sample_at + 3], (int) layout, (int) im.format, (unsigned long long) K(img));
    // PRESENT 上讀到的全 0 是清除色，不是右眼。寫回 A 會把全畫面 pass 已經畫好的右半蓋黑。
    present_black = layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR && pb[sample_at] == 0 && pb[sample_at + 1] == 0 && pb[sample_at + 2] == 0 && pb[sample_at + 3] == 0;
  }
  if (present_black) {
    static int nskip = 0;
    if (nskip < 4) {
      nskip++;
      logfmt("略過 PRESENT 貼回（讀到清除色）fmt=%d img=%llx", (int) im.format, (unsigned long long) K(img));
    }
    g.split_composite++;
    mark_complete_img(img);
    note_img_layout(img, layout);
    return true;
  }
  save_snap(K(img), g.split_ptr_a, (size_t) bytes, x, hw, im.h);
  if (g.A.flush_mem && g.split_mem_a) {
    VkMappedMemoryRange mr {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = g.split_mem_a;
    mr.size = VK_WHOLE_SIZE;
    g.A.flush_mem(devA(), 1, &mr);
  }
  if (!g.A.cmd_b2i && g.split_composite == 0) logf("GPU A 沒有 vkCmdCopyBufferToImage，右半寫不回去");
  VkFence fa = g.split_fence_a;
  VkDevice da = devA();
  VkResult ra = submit_one(false, img, g.split_buf_a, false, fa);
  if (ra != VK_SUCCESS) {
    logfmt("貼回：GPU A 寫回失敗 %d", (int) ra);
    return false;
  }
  wr = g.A.wait_fences ? g.A.wait_fences(da, 1, &fa, VK_TRUE, split_wait_ns()) : VK_ERROR_INITIALIZATION_FAILED;
  if (wr != VK_SUCCESS) {
    logfmt("貼回：等 GPU A 失敗 %d", (int) wr);
    return false;
  }
  // 再讀一次會多一次 layout 轉換。只在 VIPLE_MIRROR_PROBE=1 時開。先把取樣點塗成 0x5A，讀得回來才算影像裡真的有像素。
  if (vcfg("VIPLE_MIRROR_PROBE") && g.split_composite < 6 && im.format == VK_FORMAT_R8G8B8A8_UNORM && bpp == 4 && g.split_ptr_a && bytes >= 4) {
    auto *scratch = (uint8_t *) g.split_ptr_a;
    scratch[sample_at] = 0x5A;
    scratch[sample_at + 1] = 0x5A;
    scratch[sample_at + 2] = 0x5A;
    scratch[sample_at + 3] = 0x5A;
    if (g.A.flush_mem && g.split_mem_a) {
      VkMappedMemoryRange mr {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
      mr.memory = g.split_mem_a;
      mr.size = VK_WHOLE_SIZE;
      g.A.flush_mem(devA(), 1, &mr);
    }
    VkResult rr = submit_one(false, img, g.split_buf_a, true, fa);
    if (rr != VK_SUCCESS) {
      logfmt("貼回後讀 GPU A 提交失敗 %d", (int) rr);
    } else {
      VkResult wr2 = g.A.wait_fences ? g.A.wait_fences(da, 1, &fa, VK_TRUE, split_wait_ns()) : VK_ERROR_INITIALIZATION_FAILED;
      if (wr2 == VK_SUCCESS) {
        const auto *p = (const uint8_t *) g.split_ptr_a;
        logfmt("貼回後 GPU A 右半中央=%u,%u,%u,%u layout=%d fmt=%d img=%llx", p[sample_at], p[sample_at + 1], p[sample_at + 2], p[sample_at + 3], (int) layout, (int) im.format, (unsigned long long) K(img));
      } else logfmt("貼回後讀 GPU A 失敗 %d", (int) wr2);
    }
  }
  g.split_composite++;
  if (g.split_composite <= 2) logfmt("已貼回右半 %ux%u（x=%u）fmt=%d layout=%d", hw, im.h, x, (int) im.format, (int) layout);
  mark_complete_img(img);
  note_img_layout(img, layout);
  return true;
}

VkResult split_submit2(std::unique_lock<DevMu> &lk, VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, VkFence fence) {
  B8eTrace _t8e(15, "split_submit2");
  note_phase(10);
  resolve_b_entrypoints();
  note_phase(11);
  if (!g.A.queue_submit2) return VK_ERROR_EXTENSION_NOT_PRESENT;
  log_proc("A.queue_submit2", (const void *) g.A.queue_submit2);
  log_proc("B.queue_submit2", (const void *) g.B.queue_submit2);
  log_submit_shape(n, si);
  uint32_t ncb = 0;
  note_phase(12);
  for (uint32_t i = 0; i < n; i++) {
    if (si[i].commandBufferInfoCount && !si[i].pCommandBufferInfos) {
      logfmt("submit2 批 %u commandBufferInfoCount=%u 但指標是空的，改只轉給 A", i, si[i].commandBufferInfoCount);
      lk.unlock();
      note_phase(3);
      return g.A.queue_submit2(queue, n, si, fence);
    }
    ncb += si[i].commandBufferInfoCount;
  }
  if (ncb == 0 || !g.dev_b) {
    lk.unlock();
    note_phase(3);
    logfmt("submit2 直送 A（cb=%u dev_b=%d）", ncb, g.dev_b ? 1 : 0);
    return g.A.queue_submit2(queue, n, si, fence);
  }
  std::vector<VkSemaphoreSubmitInfo> sigs;
  std::vector<VkSubmitInfo2> asub(n);
  note_phase(13);
  for (uint32_t i = 0; i < n; i++) {
    asub[i] = si[i];
    asub[i].signalSemaphoreInfoCount = 0;
    asub[i].pSignalSemaphoreInfos = nullptr;
    if (!si[i].pSignalSemaphoreInfos) continue;
    for (uint32_t k = 0; k < si[i].signalSemaphoreInfoCount; k++) sigs.push_back(si[i].pSignalSemaphoreInfos[k]);
  }
  struct Ref {
    Cb *c;
    int slot;
    VkImage color;
    VkImageLayout layout;
    bool need;
  };
  std::vector<VkCommandBufferSubmitInfo> binfs;
  std::vector<Ref> refs;
  std::vector<std::shared_ptr<RpRec>> rp_a, rp_b;
  note_phase(14);
  for (uint32_t s = 0; s < n; s++) {
    for (uint32_t i = 0; i < si[s].commandBufferInfoCount; i++) {
      VkCommandBuffer app = si[s].pCommandBufferInfos[i].commandBuffer;
      Cb *c = cb_of(app);
      if (rptime_cfg() && c) rptime_collect_cb(c, 0, rp_a);
      if (!c || !c->b) continue;
      int slot = c->cur;
      if (slot < 0 || slot >= c->ring_n || c->ring[slot] != c->b) {
        slot = -1;
        for (int k = 0; k < c->ring_n; k++)
          if (c->ring[k] == c->b) slot = k;
      }
      if (slot < 0) continue;
      // B8e：ring_st 不是 2 代表這條影子還在中途切斷、正在錄、或沒 end 成功。
      // 送一條沒有合法 pushbuffer 的 CB 給 GPU B，驅動會讀到 0 位址（Xid 31 HUBCLIENT_PD @ 0x0），
      // 整張 B 就 lost，而舊版又把 -4 當成應用程式自己的裝置死掉。
      if (c->ring_st[slot] != 2) {
        if (g.b_skip_n++ < 6) logfmt("影子 CB 還沒 end（slot=%d st=%u），這一筆不送 B", slot, (unsigned) c->ring_st[slot]);
        continue;
      }
      if (rptime_cfg()) rptime_collect_cb(c, 1, rp_b);
      VkCommandBufferSubmitInfo inf {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
      inf.commandBuffer = c->b;
      binfs.push_back(inf);
      refs.push_back({c, slot, c->split_color, c->split_layout, c->split_need});
      c->ring_st[slot] = 4;
      c->b = VK_NULL_HANDLE;
      c->cur = -1;
    }
  }
  note_phase(15);
  copy_all_host();
  note_phase(16);
  if (!split_ensure_pool(false)) {
    logf("GPU A 的等待 fence 建立失敗，viewport 分眼退回只送 A");
    lk.unlock();
    return g.A.queue_submit2(queue, n, si, fence);
  }
  VkFence fa = g.split_fence_a;
  VkDevice da = devA();
  if (g.A.reset_fences) g.A.reset_fences(da, 1, &fa);
  note_phase(17);
  logfmt("submit2 送 A queue=%p fence=%p batches=%u shadows=%zu", (void *) queue, (void *) fa, (unsigned) asub.size(), binfs.size());
  VkResult ra = g.A.queue_submit2(queue, (uint32_t) asub.size(), asub.data(), fa);
  note_phase(18);
  if (ra != VK_SUCCESS) {
    logfmt("viewport 分眼 GPU A vkQueueSubmit2 失敗 %d", (int) ra);
    return ra;
  }
  g.submits_a++;
  VkFence fb = VK_NULL_HANDLE;
  bool did_b = false;
  // 應用程式這筆提交在哪個 family 的 queue 上，影子 CB 就必須送回 B 的同一個 family。
  // 一律送到 family 0（g.queue_b）會讓 NVIDIA 在 vkQueueSubmit2 裡讀到空的 family 狀態（+0x124）。
  uint32_t qfam_app = g.qfam_a;
  auto qfit = g.qfam_of.find(K(queue));
  if (qfit != g.qfam_of.end()) qfam_app = qfit->second;
  else if (!refs.empty() && refs[0].c) qfam_app = refs[0].c->pool_fam;
  else if (queue == g.queue_a) qfam_app = g.qfam_a;
  VkQueue qb = VK_NULL_HANDLE;
  auto qit = g.queues.find(K(queue));
  if (qit != g.queues.end()) qb = as_h<VkQueue>(qit->second);
  if (!qb && g.B.get_queue && g.dev_b) {
    uint32_t famb = map_fam_b(qfam_app);
    uint32_t bidx = idx_of_queue(queue);
    if (famb < g.qprops_b.size() && bidx >= g.qprops_b[famb].queueCount) bidx = 0;
    g.B.get_queue(g.dev_b, famb, bidx, &qb);
    if (qb) {
      g.queues[K(queue)] = K(qb);
      logfmt("submit2 補對應 app=%p fam=%u → B=%p fam=%u idx=%u", (void *) queue, qfam_app, (void *) qb, famb, bidx);
    }
  }
  if (!qb) logfmt("GPU B 沒有 family %u 的 queue，這筆 %zu 條影子只送 A", qfam_app, binfs.size());
  static std::atomic<uint32_t> n_fam {0};
  for (auto &r : refs)
    if (r.c && r.c->pool_fam != qfam_app && log_first(n_fam, 6))
      logfmt("警告：這筆提交在 family %u，影子 CB 卻來自 family %u", qfam_app, r.c->pool_fam);
  if (!binfs.empty() && qb && !g.b_failed && (g.B.queue_submit2 || g.B.queue_submit)) {
    if (!split_ensure_pool(true)) {
      logf("GPU B 的提交 fence 建立失敗");
    } else {
      fb = g.split_fence_b;
      VkDevice db = g.dev_b;
      if (g.B.reset_fences) g.B.reset_fences(db, 1, &fb);
      VkSubmitInfo2 bsi {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
      bsi.commandBufferInfoCount = (uint32_t) binfs.size();
      bsi.pCommandBufferInfos = binfs.data();
      std::vector<VkCommandBuffer> plain;
      plain.reserve(binfs.size());
      for (auto &inf : binfs) plain.push_back(inf.commandBuffer);
      VkSubmitInfo bsi1 {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      bsi1.commandBufferCount = (uint32_t) plain.size();
      bsi1.pCommandBuffers = plain.data();
      note_phase(19);
      logfmt("submit2 送 B app_queue=%p fam=%u → B queue=%p fence=%p cbs=%zu", (void *) queue, qfam_app, (void *) qb, (void *) fb, binfs.size());
      upload_wait_all();  // §UPLOAD-PAR：B 的提交之前等上傳拷貝做完
      VkResult rb = g.B.queue_submit2 ? g.B.queue_submit2(qb, 1, &bsi, fb) : g.B.queue_submit(qb, 1, &bsi1, fb);
      note_phase(20);
      if (rb != VK_SUCCESS) {
        logfmt("viewport 分眼 GPU B vkQueueSubmit2 失敗 %d（family %u）", (int) rb, qfam_app);
        fb = VK_NULL_HANDLE;
      } else {
        did_b = true;
        g.submits_b++;
      }
    }
  }
  uint64_t tw0 = now_ns();
  VkResult wa = g.A.wait_fences ? g.A.wait_fences(da, 1, &fa, VK_TRUE, split_wait_ns()) : VK_ERROR_INITIALIZATION_FAILED;
  uint64_t tw1 = now_ns();
  VkResult wb = (wa == VK_SUCCESS && did_b && fb && g.B.wait_fences) ? g.B.wait_fences(g.dev_b, 1, &fb, VK_TRUE, split_wait_ns()) : VK_SUCCESS;
  uint64_t tw2 = now_ns();
  if (tw2 - tw0 > 50000000ull) {
    timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    logfmt("等待過久 real=%ld.%03ld wait_A=%.1f ms wait_B=%.1f ms submits_a=%llu", (long) rt.tv_sec, rt.tv_nsec / 1000000, (tw1 - tw0) / 1e6, (tw2 - tw1) / 1e6, (unsigned long long) g.submits_a);
  }
  for (auto &r : refs) {
    if (r.c && r.slot >= 0 && r.slot < r.c->ring_n) r.c->ring_st[r.slot] = 0;
  }
  if (rptime_cfg()) {
    const uint64_t fnum = g.present_calls + 1;
    if (wa == VK_SUCCESS && !rp_a.empty()) rptime_enqueue_done(0, fnum, rp_a);
    if (did_b && wb == VK_SUCCESS && !rp_b.empty()) rptime_enqueue_done(1, fnum, rp_b);
    rptime_poll(false);
  }
  // B8e：只有應用程式自己的裝置真的 lost 才把 DEVICE_LOST 傳回去。
  // 等 B 逾時或 B lost 時若照樣回 -4，DXVK 會以為應用程式的裝置死掉、整個提交緒卡住，
  // 遊戲就永遠停在黑畫面（第二十三場的 0%、929 MiB）。這裡改成停用 B、照樣信號 fence。
  if (wa == VK_ERROR_DEVICE_LOST) {
    logf("viewport 分眼 GPU A 裝置已 lost，回 DEVICE_LOST");
    return VK_ERROR_DEVICE_LOST;
  }
  if (wa != VK_SUCCESS) logfmt("viewport 分眼等 A 失敗 %d（照樣信號應用程式的 fence）", (int) wa);
  if (wb != VK_SUCCESS) {
    g.b_lost_n++;
    if (g.b_lost_n <= 4) logfmt("viewport 分眼等 B 失敗 %d（停用 GPU B，遊戲照跑）", (int) wb);
    g.b_failed = true;
    cap_status_deactivate();  // §VR-CAP-WAIT：第二張卡失敗，立刻放行
  }
  if (wa != VK_SUCCESS) {
    // 沒等到 A 就不能貼回（B 的右半還沒好），直接信號應用程式的 fence。
    VkSubmitInfo2 empty {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    empty.signalSemaphoreInfoCount = (uint32_t) sigs.size();
    empty.pSignalSemaphoreInfos = sigs.empty() ? nullptr : sigs.data();
    lk.unlock();
    return g.A.queue_submit2(queue, 1, &empty, fence);
  }
  struct Half {
    VkImage img;
    VkImageLayout layout;
  };
  Half halves[8] {};
  int nh = 0;
  for (auto &r : refs) {
    if (!r.need || !r.color) continue;
    auto dit = g.images.find(K(r.color));
    // 中途貼回之後這一張在 A 上已經完整，再用 B 的右半蓋上去會把後處理蓋壞。
    if (dit != g.images.end() && dit->second.a_complete && !dit->second.dirty) continue;
    int found = -1;
    for (int i = 0; i < nh; i++)
      if (halves[i].img == r.color) found = i;
    if (found >= 0) halves[found].layout = r.layout;
    else if (nh < 8) halves[nh++] = {r.color, r.layout};
  }
  if (g.out_local) nh = 0;  // OUT=local 不貼回
  for (int i = 0; i < nh; i++) {
    if (!composite_right(lk, queue, halves[i].img, halves[i].layout)) miss("貼回");
  }
  // 全畫面若接著畫到別張（swapchain 代理），split_color 不再是場景。
  // 只貼最後一張的話，場景右半會留在清除色。這裡把仍缺右半的都補上。
  std::vector<uint64_t> dirty = g.dirty_ids;
  if (g.out_local) dirty.clear();
  for (uint64_t id : dirty) {
    auto dit = g.images.find(id);
    if (dit == g.images.end() || !dit->second.dirty) continue;
    VkImageLayout layout = dit->second.layout;
    if (layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
      layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (!composite_right(lk, queue, as_h<VkImage>(id), layout)) miss("貼回缺的右半");
  }
  VkSubmitInfo2 empty {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
  empty.signalSemaphoreInfoCount = (uint32_t) sigs.size();
  empty.pSignalSemaphoreInfos = sigs.empty() ? nullptr : sigs.data();
  lk.unlock();
  return g.A.queue_submit2(queue, 1, &empty, fence);
}

// ---------------------------------------------------------------- DXVK 會走的命令

VKAPI_ATTR void VKAPI_CALL CmdBarrier2(VkCommandBuffer cb, const VkDependencyInfo *dep) {
  B8eTrace _t8e(36, "CmdBarrier2");  // §DUAL-WD
  Cb *c = cb_hot(cb);
  hit("vkCmdPipelineBarrier2");
  std::unique_lock<DevMu> lk(g.mu, std::defer_lock);
  if (!g.out_local) lk.lock();
  RecLock rk(g.mu, false);
  // oldLayout 是 UNDEFINED 的轉換會丟掉內容。這種不要在它前面貼回。
  // 真的要讀（old 是目前的 layout）才先切斷、貼回，再讓這筆 barrier 錄進新的 command buffer。
  if (dep && dep->pImageMemoryBarriers && g.split_viewport && !g.splitting && !g.out_local) {
    for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 &b = dep->pImageMemoryBarriers[i];
      if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED || b.oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) continue;
      if (!image_is_dirty(b.image)) continue;
      if (static std::atomic<uint32_t> n {0}; log_first(n, 4)) logfmt("髒影像 barrier2 old=%d new=%d", (int) b.oldLayout, (int) b.newLayout);
      split_prepare_read(lk, c, cb, b.image);
    }
  }
  if (c && c->b_recording && g.B.cmd_barrier2 && dep) {
    std::vector<VkBufferMemoryBarrier2> bbs;
    std::vector<VkImageMemoryBarrier2> ibs;
    bbs.reserve(dep->bufferMemoryBarrierCount);
    ibs.reserve(dep->imageMemoryBarrierCount);
    for (uint32_t i = 0; i < dep->bufferMemoryBarrierCount; i++) {
      VkBufferMemoryBarrier2 b = dep->pBufferMemoryBarriers[i];
      if (b.buffer) {
        b.buffer = tr_u(g.buffers, b.buffer, "vkCmdPipelineBarrier2.buffer");
        if (!b.buffer) continue;
      }
      bbs.push_back(b);
    }
    for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
      VkImageMemoryBarrier2 b = dep->pImageMemoryBarriers[i];
      if (vs_bar_skip(b.image)) continue;  // B 上還沒配置的影像：這一筆在 B 上不做
      auto it = g.images.find(K(b.image));
      if (it == g.images.end() || !it->second.b) {
        miss("vkCmdPipelineBarrier2.image");
        continue;
      }
      // DXVK 用 UNDEFINED 當 old 會把剛貼回的右半丟掉。影像裡已經有畫，就從我們記的 layout 轉。
      if ((b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED || b.oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) &&
          it->second.layout != VK_IMAGE_LAYOUT_UNDEFINED && it->second.layout != VK_IMAGE_LAYOUT_PREINITIALIZED &&
          (it->second.dirty || it->second.a_complete))
        b.oldLayout = it->second.layout;
      b.image = it->second.b;
      ibs.push_back(b);
    }
    VkDependencyInfo bd = *dep;
    bd.bufferMemoryBarrierCount = (uint32_t) bbs.size();
    bd.pBufferMemoryBarriers = bbs.empty() ? nullptr : bbs.data();
    bd.imageMemoryBarrierCount = (uint32_t) ibs.size();
    bd.pImageMemoryBarriers = ibs.empty() ? nullptr : ibs.data();
    g.B.cmd_barrier2(c->b, &bd);
  }
  if (g.A.cmd_barrier2 && dep) {
    std::vector<VkImageMemoryBarrier2> fixed;
    VkDependencyInfo ad = *dep;
    if (g.split_viewport && dep->imageMemoryBarrierCount && dep->pImageMemoryBarriers) {
      fixed.assign(dep->pImageMemoryBarriers, dep->pImageMemoryBarriers + dep->imageMemoryBarrierCount);
      for (auto &b : fixed) {
        auto it = g.images.find(K(b.image));
        if (it == g.images.end()) continue;
        if ((b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED || b.oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) &&
            it->second.layout != VK_IMAGE_LAYOUT_UNDEFINED && it->second.layout != VK_IMAGE_LAYOUT_PREINITIALIZED &&
            (it->second.dirty || it->second.a_complete))
          b.oldLayout = it->second.layout;
      }
      ad.pImageMemoryBarriers = fixed.data();
      g.A.cmd_barrier2(cb, &ad);
    } else g.A.cmd_barrier2(cb, dep);
  }
  // 記的是轉換之後的 layout。要排在改 oldLayout 後面，不然會把「現在的 layout」蓋掉。
  if (dep && dep->pImageMemoryBarriers) {
    for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 &b = dep->pImageMemoryBarriers[i];
      note_img_layout(b.image, b.newLayout);
      if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) ei_barrier(b.image, b.subresourceRange);  // §EYE-INTER
      if (c) c->lays.push_back({K(b.image), b.newLayout});
      if (c && c->split_color && b.image == c->split_color) c->split_layout = b.newLayout;
      else if (c && c->color && b.image == c->color) c->split_layout = b.newLayout;
    }
  }
}

VKAPI_ATTR void VKAPI_CALL CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *info) {
  B8eTrace _t8e(19, "CmdBeginRendering");
  Cb *c = cb_hot(cb);
  RecLock lk(g.mu, !g.out_local || (c && !c->aq.empty()));  // 有 occlusion query 在跑時要在第二張卡上開一段，會動到送出那邊的東西
  hit("vkCmdBeginRendering");
  resolve_b_entrypoints();
  if (c && info) {
    c->render_w = info->renderArea.extent.width;
    c->render_h = info->renderArea.extent.height;
    c->rp_eye = c->rp_proxy = false;
    c->rp_stat = nullptr;
    c->side_c = -1;
    c->rp_flags = info->flags;
    c->rp_area = info->renderArea;
    c->rp_layers = info->layerCount ? info->layerCount : 1;
    c->rp_view_mask = info->viewMask;
    c->rp_ncol = 0;
    c->rp_ncol_all = info->pColorAttachments ? info->colorAttachmentCount : 0;
    c->rp_has_depth = false;
    c->rp_has_stencil = false;
    c->rp_draws = 0;
    if (info->colorAttachmentCount && info->pColorAttachments) {
      c->rp_ncol = info->colorAttachmentCount > 4 ? 4 : info->colorAttachmentCount;
      for (uint32_t i = 0; i < c->rp_ncol; i++) {
        c->rp_col[i] = info->pColorAttachments[i];
        c->rp_col[i].pNext = nullptr;
        if (c->rp_col[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && c->rp_col[i].imageView) {
          auto vt = g.views.find(K(c->rp_col[i].imageView));
          if (vt != g.views.end()) note_clear_img(vt->second.image);
        }
      }
    }
    if (info->pDepthAttachment) {
      c->rp_depth = *info->pDepthAttachment;
      c->rp_depth.pNext = nullptr;
      c->rp_has_depth = true;
    }
    if (info->pStencilAttachment) {
      c->rp_stencil = *info->pStencilAttachment;
      c->rp_stencil.pNext = nullptr;
      c->rp_has_stencil = true;
    }
    const VkRenderingAttachmentInfo *tgt = nullptr;  // 判斷分眼用的目標：第一張有綁的 color；只有深度的 pass（陰影、depth prepass）用深度
    if (g.out_local) {
      c->split_color = VK_NULL_HANDLE;
      c->att_pend.clear();
      c->res_pend.clear();
      c->att_last[5] = -1;
      auto clr = [&](const VkRenderingAttachmentInfo &a) { return a.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && !(info->flags & VK_RENDERING_RESUMING_BIT); };
      for (uint32_t i = 0; i < info->colorAttachmentCount; i++) {
        auto &a = info->pColorAttachments[i];
        if (!a.imageView) continue;
        if (!tgt) tgt = &a;
        img_note_att(c, a.imageView, clr(a), info->renderArea);
        if (a.resolveMode != VK_RESOLVE_MODE_NONE) img_note_resolve(c, a, VK_IMAGE_ASPECT_COLOR_BIT);
      }
      for (auto *a : {info->pDepthAttachment, info->pStencilAttachment}) {
        if (!a || !a->imageView) continue;
        if (!tgt) tgt = a;
        img_note_att(c, a->imageView, clr(*a), info->renderArea);
        if (a->resolveMode != VK_RESOLVE_MODE_NONE) img_note_resolve(c, *a, VK_IMAGE_ASPECT_DEPTH_BIT);
      }
      if (!tgt) c->render_w = c->render_h = 0;  // 沒有 attachment：兩張卡都畫
    } else if (info->colorAttachmentCount && info->pColorAttachments && info->pColorAttachments[0].imageView) tgt = info->pColorAttachments;
    if (tgt) {
      auto vt = g.views.find(K(tgt->imageView));
      if (vt != g.views.end()) {
        c->color = vt->second.image;
        c->split_color = vt->second.image;
        c->split_layout = tgt->imageLayout;
        note_img_layout(vt->second.image, tgt->imageLayout);
        c->lays.push_back({K(vt->second.image), tgt->imageLayout});
        auto im = g.images.find(K(vt->second.image));
        if (im != g.images.end() && im->second.w) {
          c->render_w = im->second.w;
          c->render_h = im->second.h;
          c->rp_eye = s1_is_eye_rt(im->second) && vt->second.mip == 0;  // 畫進縮小的 mip（產生 mipmap）時座標不是眼睛的座標：兩張卡都畫
          c->rp_proxy = im->second.proxy;
        }
      }
    }
  }
  if (c && info) mp_begin_rp(c, info);
  // 原生 Vulkan 的次級 command buffer：自己開的繪圖層錄完可能重複執行、繼承 dynamic rendering 的次級不知道這一層分不分眼，都沒有核對的路
  if (g.nvk && c && info && (c->is_secondary || (info->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT))) nvk_unsplit(c);
  if (c && c->rp_eye && g_mp.mode == 1 && g_mp.sbs.load(std::memory_order_relaxed)) cs_split_on_eye_rp();
  if (c && info) ei_rp(c, info);  // §EYE-INTER：還不知道眼別的，從之後誰讀它往回推（viple_layer_inter.inc）
  if (rptime_cfg() && c) {
    rptime_flush_disp(c, 0);
    rptime_flush_disp(c, 1);
  }
  // 第二張卡的顯存節省：只屬於左眼、旁觀鏡頭、第一幀還不知道眼別的繪圖層 B 不 begin（viple_layer_vsave.inc）
  const bool vs_skip_v = c && info && vs_rp(c, info);
  // 另一眼的前置繪圖層（B 之後讀不到它的輸出）B 也不 begin（viple_layer_ep.inc）
  const bool vs_skip_b = (c && info && ep_rp(c, info, vs_skip_v)) || vs_skip_v;
  bool rp_do_b = false;
  if (vs_skip_b && c->b_recording) {
    c->skip_rp++;  // 和 begin 失敗同一套：之後的 draw、clear 不在 B 錄，end 也跳過
    c->b_rp = false;
  } else if (c && c->b_recording && g.B.cmd_begin_rendering && info) {
    vs_rp_need(c, info);  // B 上延後配置的 attachment 現在配好
    std::vector<VkRenderingAttachmentInfo> cols;
    VkRenderingAttachmentInfo depth {}, stencil {};
    bool ok = true;
    auto conv = [&](VkRenderingAttachmentInfo &a, const char *what) {
      if (a.imageView) {
        auto vt = g.views.find(K(a.imageView));
        if (vt == g.views.end() || !vt->second.b) {
          ok = false;
          miss(what);
        } else a.imageView = vt->second.b;
      }
      if (a.resolveImageView) {
        auto vt = g.views.find(K(a.resolveImageView));
        if (vt == g.views.end() || !vt->second.b) {
          ok = false;
          miss(what);
        } else a.resolveImageView = vt->second.b;
      }
    };
    if (info->colorAttachmentCount && info->pColorAttachments) {
      cols.assign(info->pColorAttachments, info->pColorAttachments + info->colorAttachmentCount);
      for (auto &a : cols) conv(a, "vkCmdBeginRendering.view");
    }
    const VkRenderingAttachmentInfo *pd = nullptr;
    const VkRenderingAttachmentInfo *ps = nullptr;
    if (info->pDepthAttachment) {
      depth = *info->pDepthAttachment;
      conv(depth, "vkCmdBeginRendering.depth");
      pd = &depth;
    }
    if (info->pStencilAttachment) {
      stencil = *info->pStencilAttachment;
      conv(stencil, "vkCmdBeginRendering.stencil");
      ps = &stencil;
    }
    if (!ok) {
      // 這一層 begin 沒有鏡像。後面的 draw／end 要跟著跳過，否則 B 的 CB 不合法。
      ep_disable("B 上 begin 失敗");
      ei_b_fail(c);  // §EYE-INTER
      c->skip_rp++;
      c->b_rp = false;
      if (c->mvs_vma || c->mvs_vmb) c->mvs_split = false, c->mvs_vma = c->mvs_vmb = 0;  // multiview：第二張卡畫不了，第一張卡照原樣兩眼都畫
    } else {
      rp_do_b = true;
      VkRenderingInfo bi = *info;
      if (c->mvs_vmb) bi.viewMask = c->mvs_vmb;
      bi.pColorAttachments = cols.empty() ? nullptr : cols.data();
      bi.pDepthAttachment = pd;
      bi.pStencilAttachment = ps;
      VkRenderingFragmentShadingRateAttachmentInfoKHR fsr {};
      if (vrs_ok()) vrs_attach(c, info, bi, fsr);  // 弱卡那隻眼：只在第二張卡掛密度附件（viple_layer_vrs.inc）
      if (rptime_cfg()) rptime_rp_begin(c, info, g.A.cmd_begin_rendering != nullptr, true);
      g.B.cmd_begin_rendering(c->b, &bi);
      c->b_rp = true;
    }
  }
  if (c && info && g.dev_b) xfb_note_rp(info, rp_do_b && (c->mp_side != 0 || c->q_active > 0));  // 只屬於左眼的層 B 就算 begin 了也不畫
  if (rp_do_b && shr_any() && (c->mp_side != 0 || c->q_active > 0)) shr_note_rp(c, info);  // §DUAL-SHARED：這個裝置自己畫進匯入的影像
  if (rptime_cfg() && !rp_do_b && c && info && g.A.cmd_begin_rendering) rptime_rp_begin(c, info, true, false);
  if (c && info && c->mvs_vma && g.A.cmd_begin_rendering) {
    VkRenderingInfo ai = *info;
    ai.viewMask = c->mvs_vma;
    g.A.cmd_begin_rendering(cb, &ai);
  } else if (g.A.cmd_begin_rendering) g.A.cmd_begin_rendering(cb, info);
  if (c) c->inside_rp = true;
  if (c && !c->aq.empty()) s2b_rp_begin(c);
}

VKAPI_ATTR void VKAPI_CALL CmdEndRendering(VkCommandBuffer cb) {
  B8eTrace _t8e(20, "CmdEndRendering");
  Cb *c = cb_hot(cb);
  RecLock lk(g.mu, !g.out_local || (c && !c->aq.empty()));
  hit("vkCmdEndRendering");
  ep_end_rp(c);
  if (c) ei_end_rp(c);  // §EYE-INTER：要在 mp_end_rp 清掉 mp_side 之前
  mp_end_rp(c);
  if (c && !c->aq.empty()) s2b_rp_end(c);
  if (c && !c->res_pend.empty()) img_apply_resolves(c);
  if (c && c->b_recording && g.B.cmd_end_rendering) {
    if (c->skip_rp > 0) c->skip_rp--;
    else {
      g.B.cmd_end_rendering(c->b);
      if (rptime_cfg()) rptime_rp_end(c, 1);
    }
  }
  if (c) {
    c->inside_rp = false;
    c->b_rp = false;
    c->cs_gsets_dirty = false;
  }
  if (g.A.cmd_end_rendering) {
    g.A.cmd_end_rendering(cb);
    if (rptime_cfg()) rptime_rp_end(c, 0);
  }
}

VKAPI_ATTR void VKAPI_CALL CmdCopyBuf2(VkCommandBuffer cb, const VkCopyBufferInfo2 *info) {
  std::lock_guard lk(g.mu);
  hit("vkCmdCopyBuffer2");
  Cb *c = cb_of(cb);
  VkBuffer bs = VK_NULL_HANDLE, bd = VK_NULL_HANDLE;
  if (c && c->b_recording && g.B.cmd_copy_buf2 && info) {
    bs = tr_u(g.buffers, info->srcBuffer, "vkCmdCopyBuffer2.src");
    bd = tr_u(g.buffers, info->dstBuffer, "vkCmdCopyBuffer2.dst");
  }
  const bool do_b = c && c->b_recording && g.B.cmd_copy_buf2 && info && bs && bd;
  const bool do_a = g.A.cmd_copy_buf2 != nullptr;
  const uint64_t rpk = (rptime_cfg() && info) ? rptime_copy_key(c, K(info->srcBuffer), K(info->dstBuffer), 1) : 0;
  const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
  if (do_b) {
    VkCopyBufferInfo2 bi = *info;
    bi.srcBuffer = bs;
    bi.dstBuffer = bd;
    if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, 0, 0, 0, info->regionCount, rps);
    g.B.cmd_copy_buf2(c->b, &bi);
    if (rptime_cfg()) rptime_copy_end(c, 1);
  }
  s1b_note_copy_buf2(cb, info);
  if (do_a) {
    if (rptime_cfg() && info) rptime_copy_begin(c, 0, rpk, 0, 0, 0, info->regionCount, rps);
    g.A.cmd_copy_buf2(cb, info);
    if (rptime_cfg() && info) rptime_copy_end(c, 0);
  }
}

VKAPI_ATTR void VKAPI_CALL CmdCopyImg2(VkCommandBuffer cb, const VkCopyImageInfo2 *info) {
  B8eTrace _t8e(26, "CmdCopyImg2");  // §DUAL-WD
  std::unique_lock lk(g.mu);
  hit("vkCmdCopyImage2");
  Cb *c = cb_of(cb);
  if (info) split_prepare_read(lk, c, cb, info->srcImage);
  VkCopyImageInfo2 ai {};
  const VkCopyImageInfo2 *use_a = info;
  if (info) {
    ai = *info;
    prepare_transfer_read(cb, info->srcImage, &ai.srcImageLayout);
    use_a = &ai;
  }
  VkImage bs = VK_NULL_HANDLE, bd = VK_NULL_HANDLE;
  if (c && c->b_recording && g.B.cmd_copy_img2 && info && vs_xfer(c, info->srcImage, info->dstImage, info->dstImageLayout, "copy2")) {
    auto is = g.images.find(K(info->srcImage));
    auto id = g.images.find(K(info->dstImage));
    if (is != g.images.end() && id != g.images.end() && is->second.b && id->second.b) bs = is->second.b, bd = id->second.b;
    else miss("vkCmdCopyImage2");
  }
  const bool do_b = bs && bd;
  const bool do_a = g.A.cmd_copy_img2 != nullptr;
  uint32_t rpw = 0, rph = 0, rpl = 1;
  uint64_t rpk = 0;
  const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
  if (rptime_cfg() && info) {
    rpk = rptime_copy_key(c, K(info->srcImage), K(info->dstImage), 2);
    if (info->regionCount && info->pRegions) {
      rpw = info->pRegions[0].extent.width;
      rph = info->pRegions[0].extent.height;
      rpl = info->pRegions[0].dstSubresource.layerCount ? info->pRegions[0].dstSubresource.layerCount : 1;
    } else if (auto id = g.images.find(K(info->dstImage)); id != g.images.end()) {
      rpw = id->second.w;
      rph = id->second.h;
      rpl = id->second.layers;
    }
  }
  if (do_b) {
    VkCopyImageInfo2 bi = *info;
    bi.srcImage = bs;
    bi.dstImage = bd;
    if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.B.cmd_copy_img2(c->b, &bi);
    if (rptime_cfg()) rptime_copy_end(c, 1);
  }
  if (do_a) {
    if (rptime_cfg() && info) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.A.cmd_copy_img2(cb, use_a);
    if (rptime_cfg() && info) rptime_copy_end(c, 0);
  }
  for (uint32_t i = 0; info && info->pRegions && i < info->regionCount; i++) {
    const VkImageCopy2 &r = info->pRegions[i];
    img_note_copy_ext(info->srcImage, info->dstImage, r.srcSubresource, r.dstSubresource, r.srcOffset, r.dstOffset, r.extent);
    mp_note_xfer(c, info->srcImage, info->dstImage, r.srcSubresource, r.dstSubresource, r.srcOffset, r.extent.width, r.extent.height, "copy2");
  }
  if (info) s1_note_present_src(info->srcImage, info->dstImage);
}

VKAPI_ATTR void VKAPI_CALL CmdB2I2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *info) {
  std::lock_guard lk(g.mu);
  hit("vkCmdCopyBufferToImage2");
  Cb *c = cb_of(cb);
  VkBuffer bs = VK_NULL_HANDLE;
  VkImage bd = VK_NULL_HANDLE;
  if (c && c->b_recording && g.B.cmd_b2i2 && info && vs_xfer(c, VK_NULL_HANDLE, info->dstImage, info->dstImageLayout, "buffer→image2")) {
    bs = tr_u(g.buffers, info->srcBuffer, "vkCmdCopyBufferToImage2.src");
    auto id = g.images.find(K(info->dstImage));
    if (bs && id != g.images.end() && id->second.b) bd = id->second.b;
    else miss("vkCmdCopyBufferToImage2");
  }
  const bool do_b = bs && bd;
  const bool do_a = g.A.cmd_b2i2 != nullptr;
  uint32_t rpw = 0, rph = 0, rpl = 1;
  uint64_t rpk = 0;
  const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
  if (rptime_cfg() && info) {
    rpk = rptime_copy_key(c, K(info->srcBuffer), K(info->dstImage), 3);
    if (info->regionCount && info->pRegions) {
      rpw = info->pRegions[0].imageExtent.width;
      rph = info->pRegions[0].imageExtent.height;
      rpl = info->pRegions[0].imageSubresource.layerCount ? info->pRegions[0].imageSubresource.layerCount : 1;
    }
  }
  if (do_b) {
    VkCopyBufferToImageInfo2 bi = *info;
    bi.srcBuffer = bs;
    bi.dstImage = bd;
    if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.B.cmd_b2i2(c->b, &bi);
    if (rptime_cfg()) rptime_copy_end(c, 1);
  }
  for (uint32_t i = 0; info && info->pRegions && i < info->regionCount; i++) img_note_b2i(info->dstImage, info->pRegions[i].imageSubresource, info->pRegions[i].imageOffset, info->pRegions[i].imageExtent);
  if (do_a) {
    if (rptime_cfg() && info) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.A.cmd_b2i2(cb, info);
    if (rptime_cfg() && info) rptime_copy_end(c, 0);
  }
}

void align_read_layout(VkCommandBuffer cb, VkImage img, VkImageLayout want) {
  if (!g.split_viewport || !img || want == VK_IMAGE_LAYOUT_UNDEFINED || want == VK_IMAGE_LAYOUT_PREINITIALIZED) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) return;
  VkImageLayout cur = it->second.layout;
  if (cur == VK_IMAGE_LAYOUT_UNDEFINED || cur == VK_IMAGE_LAYOUT_PREINITIALIZED || cur == want) return;
  VkAccessFlags src_a = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  cmd_barrier_one(false, cb, img, cur, want, src_a, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
  Cb *c = cb_of(cb);
  if (c && c->b_recording && it->second.b)
    cmd_barrier_one(true, c->b, it->second.b, cur, want, src_a, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, true);
  note_img_layout(img, want);
  if (static std::atomic<uint32_t> n {0}; log_first(n, 8)) logfmt("讀取前補 layout %d→%d", (int) cur, (int) want);
}

// 應用程式那條 command buffer 裡把色附件轉去 TRANSFER_SRC 再拷，右半會變黑。
// 改在我們自己的 command buffer 用 GENERAL 立刻拷進目的 buffer，應用程式那份拷貝就不要再錄。
bool copy_out_now(const VkCopyImageToBufferInfo2 *info) {
  if (g.out_local) return false;
  if (!info || !info->srcImage || !info->dstBuffer || !info->regionCount || !info->pRegions) return false;
  if (!find_snap(K(info->srcImage))) return false;
  if (!g.queue_a || g.split_dev_a != g.dev_a || !split_ensure_pool(false) || !g.A.cmd_i2b2 || !g.A.begin_cb || !g.A.end_cb) return false;
  auto it = g.images.find(K(info->srcImage));
  if (it == g.images.end()) return false;
  VkImageLayout cur = it->second.layout;
  if (cur == VK_IMAGE_LAYOUT_UNDEFINED || cur == VK_IMAGE_LAYOUT_PREINITIALIZED) cur = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  VkCommandBuffer scb = g.split_cb_a;
  VkFence fa = g.split_fence_a;
  VkDevice da = devA();
  if (g.A.reset_fences) g.A.reset_fences(da, 1, &fa);
  if (g.A.reset_cb) g.A.reset_cb(scb, 0);
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (g.A.begin_cb(scb, &bi) != VK_SUCCESS) return false;
  if (cur != VK_IMAGE_LAYOUT_GENERAL) {
    cmd_barrier_one(false, scb, info->srcImage, cur, VK_IMAGE_LAYOUT_GENERAL,
      VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  }
  VkCopyImageToBufferInfo2 ci = *info;
  ci.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
  g.A.cmd_i2b2(scb, &ci);
  Img im = it->second;
  bool self = im.format == VK_FORMAT_R8G8B8A8_UNORM && im.w > 1 && im.h > 1 && g.split_buf_a && g.A.cmd_i2b;
  if (self) record_half(false, scb, info->srcImage, VK_IMAGE_LAYOUT_GENERAL, g.split_buf_a, true, im.w / 2, im.w - im.w / 2, im.h, VK_IMAGE_LAYOUT_GENERAL);
  if (g.A.end_cb(scb) != VK_SUCCESS) return false;
  VkCommandBufferSubmitInfo cbi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
  cbi.commandBuffer = scb;
  VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
  si.commandBufferInfoCount = 1;
  si.pCommandBufferInfos = &cbi;
  VkResult rs = g.A.queue_submit2 ? g.A.queue_submit2(g.queue_a, 1, &si, fa) : VK_ERROR_EXTENSION_NOT_PRESENT;
  if (rs != VK_SUCCESS && g.A.queue_submit) {
    VkSubmitInfo si1 {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si1.commandBufferCount = 1;
    si1.pCommandBuffers = &scb;
    rs = g.A.queue_submit(g.queue_a, 1, &si1, fa);
  }
  if (rs != VK_SUCCESS) {
    logfmt("直接拷貝提交失敗 %d", (int) rs);
    return false;
  }
  VkResult wr = g.A.wait_fences ? g.A.wait_fences(da, 1, &fa, VK_TRUE, split_wait_ns()) : VK_ERROR_INITIALIZATION_FAILED;
  if (wr != VK_SUCCESS) {
    logfmt("直接拷貝等待失敗 %d", (int) wr);
    return false;
  }
  note_img_layout(info->srcImage, VK_IMAGE_LAYOUT_GENERAL);
  const VkBufferImageCopy2 &r = info->pRegions[0];
  static int nlog = 0;
  if (nlog < 4) {
    nlog++;
    unsigned pr = 0, pg = 0, pb = 0, pa = 0;
    if (self && g.split_ptr_a) {
      size_t bpp = 4;
      size_t hw = (size_t) (im.w - im.w / 2);
      size_t at = (hw / 2) * bpp + (size_t) (im.h / 2) * hw * bpp;
      if (at + 4 <= (size_t) hw * im.h * bpp) {
        auto *p = (const uint8_t *) g.split_ptr_a;
        pr = p[at]; pg = p[at + 1]; pb = p[at + 2]; pa = p[at + 3];
      }
    }
    logfmt("直接拷貝區 off=%llu row=%u ih=%u xy=%d,%d ext=%ux%u n=%u 右半中央=%u,%u,%u,%u",
      (unsigned long long) r.bufferOffset, r.bufferRowLength, r.bufferImageHeight, r.imageOffset.x, r.imageOffset.y, r.imageExtent.width, r.imageExtent.height, info->regionCount, pr, pg, pb, pa);
  }
  return true;
}

// 貼回過的影像不要轉去 TRANSFER_SRC。那次轉換會把右半解壓回清除色。GENERAL 讀得到剛寫進去的像素。
void prepare_transfer_read(VkCommandBuffer cb, VkImage img, VkImageLayout *layout) {
  if (!layout || !g.split_viewport || !img) return;
  if (!find_snap(K(img))) {
    align_read_layout(cb, img, *layout);
    return;
  }
  auto it = g.images.find(K(img));
  VkImageLayout cur = it == g.images.end() ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : it->second.layout;
  if (cur == VK_IMAGE_LAYOUT_UNDEFINED || cur == VK_IMAGE_LAYOUT_PREINITIALIZED) cur = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  static int nlog = 0;
  if (cur != VK_IMAGE_LAYOUT_GENERAL) {
    cmd_barrier_one(false, cb, img, cur, VK_IMAGE_LAYOUT_GENERAL,
      VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    note_img_layout(img, VK_IMAGE_LAYOUT_GENERAL);
  }
  if (nlog < 4) {
    nlog++;
    logfmt("讀取改走 GENERAL（影像 layout %d，呼叫端要 %d）img=%llx", (int) cur, (int) *layout, (unsigned long long) K(img));
  }
  *layout = VK_IMAGE_LAYOUT_GENERAL;
}

VKAPI_ATTR void VKAPI_CALL CmdI2B2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *info) {
  std::unique_lock lk(g.mu);
  hit("vkCmdCopyImageToBuffer2");
  Cb *c = cb_of(cb);
  if (info) mvs_dep_img_use(info->srcImage, "深度陣列被拷貝到 buffer");
  static std::atomic<uint32_t> n_i2b2 {0};
  if (info && g.split_viewport && !g.out_local && log_first(n_i2b2, 4)) logfmt("拷貝到 buffer2 cb=%llx layout=%d img=%llx", (unsigned long long) K(cb), (int) info->srcImageLayout, (unsigned long long) K(info->srcImage));
  // 左右眼在另一條 command buffer。這條只是讀回。先放開鎖，等 DXVK 把畫圖那條送出並貼回，
  // 否則會在常數緩衝還沒更新時就把上一幀拷走。
  if (info && g.split_viewport && image_is_dirty(info->srcImage)) {
    bool here = false;
    uint64_t id = K(info->srcImage);
    if (c) {
      for (int i = 0; i < c->n_drawn; i++)
        if (c->drawn_img[i] == id) here = true;
    }
    if (!here) {
      static int nwait = 0;
      if (nwait < 4) {
        nwait++;
        logf("讀回等畫圖的 command buffer 先送出");
      }
      for (int i = 0; i < 2000 && image_is_dirty(info->srcImage); i++) {
        lk.unlock();
        usleep(1000);
        lk.lock();
      }
    }
  }
  if (info) split_prepare_read(lk, c, cb, info->srcImage);
  bool copied = info && g.split_viewport && copy_out_now(info);
  VkCopyImageToBufferInfo2 ai {};
  const VkCopyImageToBufferInfo2 *use_a = info;
  if (info && !copied) {
    ai = *info;
    prepare_transfer_read(cb, info->srcImage, &ai.srcImageLayout);
    use_a = &ai;
  }
  VkImage bs = VK_NULL_HANDLE;
  VkBuffer bd = VK_NULL_HANDLE;
  if (c && c->b_recording && g.B.cmd_i2b2 && info && vs_xfer(c, info->srcImage, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, "image→buffer2")) {
    auto is = g.images.find(K(info->srcImage));
    bd = tr_u(g.buffers, info->dstBuffer, "vkCmdCopyImageToBuffer2.dst");
    if (bd && is != g.images.end() && is->second.b) bs = is->second.b;
    else miss("vkCmdCopyImageToBuffer2");
  }
  const bool do_b = bs && bd;
  const bool do_a = !copied && g.A.cmd_i2b2 != nullptr;
  uint32_t rpw = 0, rph = 0, rpl = 1;
  uint64_t rpk = 0;
  const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
  if (rptime_cfg() && info && (do_a || do_b)) {
    rpk = rptime_copy_key(c, K(info->srcImage), K(info->dstBuffer), 4);
    if (info->regionCount && info->pRegions) {
      rpw = info->pRegions[0].imageExtent.width;
      rph = info->pRegions[0].imageExtent.height;
      rpl = info->pRegions[0].imageSubresource.layerCount ? info->pRegions[0].imageSubresource.layerCount : 1;
    }
  }
  if (do_b) {
    VkCopyImageToBufferInfo2 bi = *info;
    bi.srcImage = bs;
    bi.dstBuffer = bd;
    if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.B.cmd_i2b2(c->b, &bi);
    if (rptime_cfg()) rptime_copy_end(c, 1);
  }
  s1b_note_i2b2(cb, info);
  if (do_a) {
    if (rptime_cfg() && info) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.A.cmd_i2b2(cb, use_a);
    if (rptime_cfg() && info) rptime_copy_end(c, 0);
  }
}

VKAPI_ATTR void VKAPI_CALL CmdBlit2(VkCommandBuffer cb, const VkBlitImageInfo2 *info) {
  B8eTrace _t8e(28, "CmdBlit2");  // §DUAL-WD
  std::unique_lock lk(g.mu);
  hit("vkCmdBlitImage2");
  Cb *c = cb_of(cb);
  if (info) split_prepare_read(lk, c, cb, info->srcImage);
  VkImage bs = VK_NULL_HANDLE, bd = VK_NULL_HANDLE;
  if (c && c->b_recording && g.B.cmd_blit2 && info && vs_xfer(c, info->srcImage, info->dstImage, info->dstImageLayout, "blit2")) {
    auto is = g.images.find(K(info->srcImage));
    auto id = g.images.find(K(info->dstImage));
    if (is != g.images.end() && id != g.images.end() && is->second.b && id->second.b) bs = is->second.b, bd = id->second.b;
    else miss("vkCmdBlitImage2");
  }
  const bool do_b = bs && bd;
  const bool do_a = g.A.cmd_blit2 != nullptr;
  uint32_t rpw = 0, rph = 0, rpl = 1;
  uint64_t rpk = 0;
  const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
  if (rptime_cfg() && info) {
    rpk = rptime_copy_key(c, K(info->srcImage), K(info->dstImage), 5);
    if (info->regionCount && info->pRegions) {
      const auto &r = info->pRegions[0];
      rpw = (uint32_t) std::abs(r.dstOffsets[1].x - r.dstOffsets[0].x);
      rph = (uint32_t) std::abs(r.dstOffsets[1].y - r.dstOffsets[0].y);
      rpl = r.dstSubresource.layerCount ? r.dstSubresource.layerCount : 1;
    }
  }
  if (do_b) {
    VkBlitImageInfo2 bi = *info;
    bi.srcImage = bs;
    bi.dstImage = bd;
    if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.B.cmd_blit2(c->b, &bi);
    if (rptime_cfg()) rptime_copy_end(c, 1);
  }
  if (do_a) {
    if (rptime_cfg() && info) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, info->regionCount, rps);
    g.A.cmd_blit2(cb, info);
    if (rptime_cfg() && info) rptime_copy_end(c, 0);
  }
  for (uint32_t i = 0; info && info->pRegions && i < info->regionCount; i++) {
    const VkImageBlit2 &r = info->pRegions[i];
    img_note_copy(info->srcImage, info->dstImage, r.srcSubresource, r.dstSubresource, r.srcOffsets[0], r.srcOffsets[1], r.dstOffsets[0], r.dstOffsets[1]);
    mp_note_xfer(c, info->srcImage, info->dstImage, r.srcSubresource, r.dstSubresource, r.srcOffsets[0], (uint32_t) std::abs(r.dstOffsets[1].x - r.dstOffsets[0].x), (uint32_t) std::abs(r.dstOffsets[1].y - r.dstOffsets[0].y), "blit2");
  }
  if (info) s1_note_present_src(info->srcImage, info->dstImage);
}

VKAPI_ATTR void VKAPI_CALL CmdUpdateBuf(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize off, VkDeviceSize sz, const void *data) {
  std::lock_guard lk(g.mu);
  hit("vkCmdUpdateBuffer");
  Cb *c = cb_of(cb);
  if (rptime_cfg() && c) rptime_flush_disp(c, 0), rptime_flush_disp(c, 1);
  if (c && c->b_recording && g.B.cmd_update_buf) {
    VkBuffer b = tr_u(g.buffers, dst, "vkCmdUpdateBuffer");
    if (b) g.B.cmd_update_buf(c->b, b, off, sz, data);
  }
  s1b_add(cb, dst, off, sz, OWN_BOTH);
  xfb_ctr_reset(dst, off, sz);
  if (g.A.cmd_update_buf) g.A.cmd_update_buf(cb, dst, off, sz, data);
}

VKAPI_ATTR void VKAPI_CALL CmdFillBuf(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize off, VkDeviceSize sz, uint32_t data) {
  std::lock_guard lk(g.mu);
  hit("vkCmdFillBuffer");
  Cb *c = cb_of(cb);
  if (rptime_cfg() && c) rptime_flush_disp(c, 0), rptime_flush_disp(c, 1);
  if (c && c->b_recording && g.B.cmd_fill) {
    VkBuffer b = tr_u(g.buffers, dst, "vkCmdFillBuffer");
    if (b) g.B.cmd_fill(c->b, b, off, sz, data);
  }
  s1b_add(cb, dst, off, sz, OWN_BOTH);
  if (g.A.cmd_fill) g.A.cmd_fill(cb, dst, off, sz, data);
}

VKAPI_ATTR void VKAPI_CALL CmdClearColor(VkCommandBuffer cb, VkImage img, VkImageLayout layout, const VkClearColorValue *color, uint32_t n, const VkImageSubresourceRange *ranges) {
  B8eTrace _t8e(37, "CmdClearColor");  // §DUAL-WD
  std::lock_guard lk(g.mu);
  hit("vkCmdClearColorImage");
  Cb *c = cb_of(cb);
  if (rptime_cfg() && c) rptime_flush_disp(c, 0), rptime_flush_disp(c, 1);
  if (c && c->b_recording && c->skip_rp == 0 && g.B.cmd_clear_color && vs_clear(img, color, nullptr)) {
    auto it = g.images.find(K(img));
    if (it != g.images.end() && it->second.b) g.B.cmd_clear_color(c->b, it->second.b, layout, color, n, ranges);
    else miss("vkCmdClearColorImage");
    ep_clear(c, img, n, ranges);
    xfb_note_clear(img, n, ranges);
  }
  ei_clear(img, n, ranges);  // §EYE-INTER
  note_clear_img(img);
  img_cleared(img, n, ranges);
  note_img_layout(img, layout);
  if (g.A.cmd_clear_color) g.A.cmd_clear_color(cb, img, layout, color, n, ranges);
}

VKAPI_ATTR void VKAPI_CALL CmdClearAtt(VkCommandBuffer cb, uint32_t na, const VkClearAttachment *atts, uint32_t nr, const VkClearRect *rects) {
  std::lock_guard lk(g.mu);
  hit("vkCmdClearAttachments");
  Cb *c = cb_of(cb);
  if (c) ei_clear_att(c, na, atts, nr, rects);  // §EYE-INTER
  if (c && c->b_recording && c->skip_rp == 0 && !c->xfb_rp && g.B.cmd_clear_att) g.B.cmd_clear_att(c->b, na, atts, nr, rects);
  if (g.A.cmd_clear_att) g.A.cmd_clear_att(cb, na, atts, nr, rects);
}

VKAPI_ATTR void VKAPI_CALL CmdVPCount(VkCommandBuffer cb, uint32_t n, const VkViewport *vp) {
  hit("vkCmdSetViewportWithCount");
  Cb *c = cb_hot(cb);
  if (c && vp) {
    c->nvp = n > 8 ? 8 : n;
    c->side_c = -1;
    for (uint32_t i = 0; i < c->nvp; i++) c->vps[i] = vp[i];
  }
  if (c && c->b_recording && g.B.cmd_vp_count) g.B.cmd_vp_count(c->b, n, vp);
  if (g.A.cmd_vp_count) g.A.cmd_vp_count(cb, n, vp);
}

VKAPI_ATTR void VKAPI_CALL CmdScissorCount(VkCommandBuffer cb, uint32_t n, const VkRect2D *sc) {
  hit("vkCmdSetScissorWithCount");
  Cb *c = cb_hot(cb);
  if (c && sc) {
    c->nsc = n > 8 ? 8 : n;
    c->sc_wc = true;
    c->side_c = -1;
    for (uint32_t i = 0; i < c->nsc; i++) c->scissors[i] = sc[i];
  }
  if (c && c->b_recording && g.B.cmd_sc_count) g.B.cmd_sc_count(c->b, n, sc);
  if (g.A.cmd_sc_count) g.A.cmd_sc_count(cb, n, sc);
}

VKAPI_ATTR void VKAPI_CALL CmdCull(VkCommandBuffer cb, VkCullModeFlags mode) {
  hit("vkCmdSetCullMode");
  Cb *c = cb_hot(cb);
  if (c) { c->has_cull = true; c->cull = mode; }
  if (c && c->b_recording && g.B.cmd_cull) g.B.cmd_cull(c->b, mode);
  if (g.A.cmd_cull) g.A.cmd_cull(cb, mode);
}
VKAPI_ATTR void VKAPI_CALL CmdFront(VkCommandBuffer cb, VkFrontFace face) {
  hit("vkCmdSetFrontFace");
  Cb *c = cb_hot(cb);
  if (c) { c->has_front = true; c->front = face; }
  if (c && c->b_recording && g.B.cmd_front) g.B.cmd_front(c->b, face);
  if (g.A.cmd_front) g.A.cmd_front(cb, face);
}
VKAPI_ATTR void VKAPI_CALL CmdTopo(VkCommandBuffer cb, VkPrimitiveTopology topo) {
  hit("vkCmdSetPrimitiveTopology");
  Cb *c = cb_hot(cb);
  if (c) { c->has_topo = true; c->topo = topo; }
  if (c && c->b_recording && g.B.cmd_topo) g.B.cmd_topo(c->b, topo);
  if (g.A.cmd_topo) g.A.cmd_topo(cb, topo);
}
VKAPI_ATTR void VKAPI_CALL CmdDepthTest(VkCommandBuffer cb, VkBool32 en) {
  hit("vkCmdSetDepthTestEnable");
  Cb *c = cb_hot(cb);
  if (c) { c->has_dtest = true; c->dtest = en; }
  if (c && c->b_recording && g.B.cmd_depth_test) g.B.cmd_depth_test(c->b, en);
  if (g.A.cmd_depth_test) g.A.cmd_depth_test(cb, en);
}
VKAPI_ATTR void VKAPI_CALL CmdDepthWrite(VkCommandBuffer cb, VkBool32 en) {
  hit("vkCmdSetDepthWriteEnable");
  Cb *c = cb_hot(cb);
  if (c) { c->has_dwrite = true; c->dwrite = en; }
  if (c && c->b_recording && g.B.cmd_depth_write) g.B.cmd_depth_write(c->b, en);
  if (g.A.cmd_depth_write) g.A.cmd_depth_write(cb, en);
}
VKAPI_ATTR void VKAPI_CALL CmdDepthCmp(VkCommandBuffer cb, VkCompareOp op) {
  hit("vkCmdSetDepthCompareOp");
  Cb *c = cb_hot(cb);
  if (c) { c->has_dcmp = true; c->dcmp = op; }
  if (c && c->b_recording && g.B.cmd_depth_cmp) g.B.cmd_depth_cmp(c->b, op);
  if (g.A.cmd_depth_cmp) g.A.cmd_depth_cmp(cb, op);
}
VKAPI_ATTR void VKAPI_CALL CmdRastDiscard(VkCommandBuffer cb, VkBool32 en) {
  hit("vkCmdSetRasterizerDiscardEnable");
  Cb *c = cb_hot(cb);
  if (c) { c->has_rast = true; c->rast_discard = en; }
  if (c && c->b_recording && g.B.cmd_rast_discard) g.B.cmd_rast_discard(c->b, en);
  if (g.A.cmd_rast_discard) g.A.cmd_rast_discard(cb, en);
}
VKAPI_ATTR void VKAPI_CALL CmdRestart(VkCommandBuffer cb, VkBool32 en) {
  hit("vkCmdSetPrimitiveRestartEnable");
  Cb *c = cb_hot(cb);
  if (c) { c->has_restart = true; c->restart = en; }
  if (c && c->b_recording && g.B.cmd_restart) g.B.cmd_restart(c->b, en);
  if (g.A.cmd_restart) g.A.cmd_restart(cb, en);
}
VKAPI_ATTR void VKAPI_CALL CmdDepthBiasEn(VkCommandBuffer cb, VkBool32 en) {
  hit("vkCmdSetDepthBiasEnable");
  Cb *c = cb_hot(cb);
  if (c) { c->has_dbias_en = true; c->dbias_en = en; }
  if (c && c->b_recording && g.B.cmd_dbias_en) g.B.cmd_dbias_en(c->b, en);
  if (g.A.cmd_dbias_en) g.A.cmd_dbias_en(cb, en);
}
VKAPI_ATTR void VKAPI_CALL CmdStencilTest(VkCommandBuffer cb, VkBool32 en) {
  hit("vkCmdSetStencilTestEnable");
  Cb *c = cb_hot(cb);
  if (c) { c->has_stencil = true; c->stencil_en = en; }
  if (c && c->b_recording && g.B.cmd_stencil_test) g.B.cmd_stencil_test(c->b, en);
  if (g.A.cmd_stencil_test) g.A.cmd_stencil_test(cb, en);
}
VKAPI_ATTR void VKAPI_CALL CmdStencilOpFn(VkCommandBuffer cb, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass, VkStencilOp dfail, VkCompareOp cmp) {
  hit("vkCmdSetStencilOp");
  Cb *c = cb_hot(cb);
  if (c) {
    c->has_stencil_op = true;
    c->stencil_face = face;
    c->stencil_fail = fail;
    c->stencil_pass = pass;
    c->stencil_dfail = dfail;
    c->stencil_cmp = cmp;
  }
  if (c && c->b_recording && g.B.cmd_stencil_op) g.B.cmd_stencil_op(c->b, face, fail, pass, dfail, cmp);
  if (g.A.cmd_stencil_op) g.A.cmd_stencil_op(cb, face, fail, pass, dfail, cmp);
}
VKAPI_ATTR void VKAPI_CALL CmdBlendConst(VkCommandBuffer cb, const float c[4]) {
  hit("vkCmdSetBlendConstants");
  Cb *cbx = cb_hot(cb);
  if (cbx && c) {
    cbx->has_blend_c = true;
    for (int i = 0; i < 4; i++) cbx->blend_c[i] = c[i];
  }
  if (cbx && cbx->b_recording && g.B.cmd_blend_const) g.B.cmd_blend_const(cbx->b, c);
  if (g.A.cmd_blend_const) g.A.cmd_blend_const(cb, c);
}
VKAPI_ATTR void VKAPI_CALL CmdDepthBiasFn(VkCommandBuffer cb, float cf, float cl, float sl) {
  hit("vkCmdSetDepthBias");
  Cb *c = cb_hot(cb);
  if (c) { c->has_dbias = true; c->dbias_cf = cf; c->dbias_cl = cl; c->dbias_sl = sl; }
  if (c && c->b_recording && g.B.cmd_depth_bias) g.B.cmd_depth_bias(c->b, cf, cl, sl);
  if (g.A.cmd_depth_bias) g.A.cmd_depth_bias(cb, cf, cl, sl);
}
VKAPI_ATTR void VKAPI_CALL CmdBlendEn(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBool32 *en) {
  hit("vkCmdSetColorBlendEnableEXT");
  Cb *c = cb_hot(cb);
  if (c && en) {
    c->has_blend_en = true;
    c->blend_en_first = first;
    c->blend_en_n = n > 8 ? 8 : n;
    for (uint32_t i = 0; i < c->blend_en_n; i++) c->blend_en[i] = en[i];
  }
  if (c && c->b_recording && g.B.cmd_blend_en) g.B.cmd_blend_en(c->b, first, n, en);
  if (g.A.cmd_blend_en) g.A.cmd_blend_en(cb, first, n, en);
}
VKAPI_ATTR void VKAPI_CALL CmdBlendEq(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkColorBlendEquationEXT *eq) {
  hit("vkCmdSetColorBlendEquationEXT");
  Cb *c = cb_hot(cb);
  if (c && eq) {
    c->has_blend_eq = true;
    c->blend_eq_first = first;
    c->blend_eq_n = n > 8 ? 8 : n;
    for (uint32_t i = 0; i < c->blend_eq_n; i++) c->blend_eq[i] = eq[i];
  }
  if (c && c->b_recording && g.B.cmd_blend_eq) g.B.cmd_blend_eq(c->b, first, n, eq);
  if (g.A.cmd_blend_eq) g.A.cmd_blend_eq(cb, first, n, eq);
}
VKAPI_ATTR void VKAPI_CALL CmdWriteMask(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkColorComponentFlags *mask) {
  hit("vkCmdSetColorWriteMaskEXT");
  Cb *c = cb_hot(cb);
  if (c && mask) {
    c->has_wmask = true;
    c->wmask_first = first;
    c->wmask_n = n > 8 ? 8 : n;
    for (uint32_t i = 0; i < c->wmask_n; i++) c->wmask[i] = mask[i];
  }
  if (c && c->b_recording && g.B.cmd_write_mask) g.B.cmd_write_mask(c->b, first, n, mask);
  if (g.A.cmd_write_mask) g.A.cmd_write_mask(cb, first, n, mask);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, VkFence fence) {
  TwWait _tw(TwKind::Submit, tw_table());  // §THREAD-WAIT
  B8eTrace _t8e(8, "QueueSubmit2");
  note_phase(1);
  arm_segv();
#if defined(_WIN32)
  wp_pool_prewarm();  // §SCAN-PAR：先叫醒掃描用的輔助執行緒（拿鎖、等錄製的這段時間就是它們醒來的時間）
#endif
  std::unique_lock lk(g.mu);
  note_phase(2);
  hit("vkQueueSubmit2");
  init_split();
  if (!g.A.queue_submit2 && g.next_gdpa && devA()) g.A.queue_submit2 = (PFN_vkQueueSubmit2) g.next_gdpa(devA(), "vkQueueSubmit2");
  if (g.out_local) {
    mp_dev_fault(false);
    b_fault_service();  // §DUAL-BFAIL：第二張卡壞了就在這裡停分眼、回報。載入畫面沒有擷取幀，等 mp_present 的話這段時間還會一直送給它
  }
  if (g.nvk_log && n && si) nvk_on_submit(lk, n, si);  // 排在後面：原生 Vulkan 的放棄分眼由它執行
  if (!g.split_viewport || !n || !si) {
    if (g.out_local && fence) s1b_note_empty(queue, 0, nullptr, fence);  // 只帶 fence：代表這條 queue 之前的都做完
    lk.unlock();
    note_phase(3);
    return g.A.queue_submit2 ? g.A.queue_submit2(queue, n, si, fence) : VK_ERROR_EXTENSION_NOT_PRESENT;
  }
  if (g.out_local) return s1b_submit2(lk, queue, n, si, fence);  // 第 1b 階段
  return split_submit2(lk, queue, n, si, fence);
}

#include "viple_layer_b8.inc"
