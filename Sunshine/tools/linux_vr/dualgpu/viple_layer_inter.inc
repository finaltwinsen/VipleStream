// SPDX-License-Identifier: GPL-3.0-only
// §EYE-INTER（VIPLE_MIRROR_INTER，2.1.196 起預設開）：先畫進中間貼圖、最後才貼到眼睛貼圖的遊戲，從最後那一步往回推每一層是哪一眼的。
// 判斷與核對的邏輯在 viple_layer_inter.h（單元測試 tests/unit/test_vr_dual_inter.cpp）；這裡只把 Vulkan 的呼叫翻成它的節點與讀寫。
//
// VIPLE_MIRROR_INTER：沒設或 0＝關、probe＝照樣學與統計但不分、1＝分（只用證明得出來的）、
// 2＝分，加上量測式切斷（第一筆 draw 蓋滿整張的，保留的舊內容不算讀；每一次都量、量完才送，見 viple_layer_inter_cut.h）。只在多 pass 立體分眼（VIPLE_MIRROR_MP=1、OUT=local）時作用。
//
// 適用條件（不成立就整個不動，兩張卡照舊都畫）：
//   - 錄製順序等於執行順序：引擎名稱是 DXVK（D3D 轉譯層，一條執行緒依 API 順序錄），而且實際看到的繪圖層都在同一條執行緒、
//     command buffer 都是 ONE_TIME_SUBMIT、沒有次級 command buffer。這是在看轉譯層、不是看遊戲。
//   - 遊戲用複製把兩眼交給 XR swapchain（一幀在哪裡結束看它）。直接畫進 XR swapchain 的不會啟動。
//   - 兩眼並排在同一張貼圖的走 viewport 分眼，不歸這裡。
//
// 分給一張卡之後，後面全部沿用眼睛貼圖那一層的做法（c->mp_side／mp_tag／rp_eye）：draw 只送那張卡、occlusion query 在畫的那張卡算、
// 第二張卡可以不 begin。猜錯時走 §DUAL-TAINT（這一對不送），不會有錯的畫面送出去；taint 被關掉時就不分。
//
// 「第二眼要不要用到第一眼留在貼圖裡的內容」能證明的判斷（這裡全部做了；不能證明的在 probe 量、在 2 邊用邊量，見 README.md）：
//   - loadOp 不是 LOAD、renderArea 滿版；vkCmdClear*Image 整張；barrier 的 oldLayout 是 UNDEFINED。
//   - LOAD 但第一筆 draw 之前就用 vkCmdClearAttachments 整張清掉；從頭到尾沒有 draw。
//   - 綁了深度但每一筆 draw 都沒開深度、模板、depth bounds 測試：沒讀也沒寫。唯讀的深度（layout 或 STORE_OP_NONE）：只讀不寫。
//   - 這一層會不會寫別的地方、讀了哪幾個 descriptor set：看 pipeline 的 SPIR-V（viple_layer_inter_spv.h），不看 set layout 的型別。
//
// 限制：compute 只寫影像的那一筆在這個開關（VIPLE_MIRROR_INTER_CS＝1）打開時也當節點（見下 ei_dispatch）；
// 其餘 compute、拷到 buffer、陣列或 mipmap 的貼圖一律當成兩眼都要，所以鏈上有這些的遊戲只分得到它們之後的部分。
// 只在一張卡畫過、之後很久沒再畫、突然給另一眼用的貼圖：會抓到並停送兩幀，但那張卡上的內容要等遊戲重畫才會對。

struct EiGlobal {
  int on = -1;  // 0 關、1 probe、2 分眼
  bool cut = false;  // 分眼加量測式切斷
  bool cs_on = false;  // VIPLE_MIRROR_INTER_CS＝1：只寫影像的 compute dispatch 也當節點（預設關，關著時與舊行為相同）
  viple_dual_inter::Tracker t;
  std::atomic<State *> dev {nullptr};  // 目前追蹤哪個裝置（第一個把眼睛畫面複製進 XR swapchain 的）
  const void *tid = nullptr;  // 錄繪圖層的那條執行緒
  bool stop_logged = false;
  uint64_t n_draw = 0, s_draw = 0, miss_logged = 0, broken_logged = 0;
  viple_dual_inter::Stats s;  // 上一次統計時的值
};
EiGlobal g_ei;

// probe 專用：量「接著畫在另一眼內容上的那一層，第一筆 draw 有沒有蓋滿整張」。用 occlusion query 包住第一張卡上的那一筆
//（probe 時第一張卡每一層都會畫），之後不等待地讀結果。每幀最多 8 個、最多 128 個在途
struct EiCov {
  static constexpr int kN = 128, kPerFrame = 8;
  struct S {
    uint64_t key = 0, want = 0, frame = 0;  // key＝0：沒人用
  } s[kN];
  VkQueryPool pool = VK_NULL_HANDLE;
  bool failed = false;
  int next = 0, now = 0;
  uint64_t frame = 1;
  // 每張貼圖一行的診斷
  uint64_t rep_ns = 0, rep_frame = 0;
  int reps = 0;
};
EiCov g_eic;
EiCut g_eiq;

// 讀 VIPLE_MIRROR_INTER（只讀一次）：不設＝`2`（分眼＋量測式切斷，2.1.196 起的預設），`0` 關。建 shader 與 pipeline 時就要知道，那時還沒有任何一幀
int ei_cfg() {
  static const int v = [] {
    const char *e = vcfg("VIPLE_MIRROR_INTER");
    return !e || !e[0] || e[0] == '2' ? 3 : e[0] == '0' ? 0 : e[0] == 'p' ? 1 : 2;
  }();
  return v;
}

// VIPLE_MIRROR_INTER_CS（只讀一次）：1＝只寫影像的 compute dispatch 也當鏈上的節點；沒設或 0＝關
int ei_cfg_cs() {
  static const bool v = [] {
    const char *e = vcfg("VIPLE_MIRROR_INTER_CS");
    return e && e[0] == '1';
  }();
  return v ? 1 : 0;
}

// ---------------------------------------------------------------- pipeline 的靜態資訊

// g.ei_pipes 的內容。bit0～7：shader 宣告了哪幾個 set
constexpr uint64_t kEiShader = 1ull << 8;  // 看得到全部 shader（沒有這個位元時，bit0～7 與 kEiWrites 不能用）
constexpr uint64_t kEiHidden = 1ull << 9;  // 有看不到內容的 shader 或不認得的 library
constexpr uint64_t kEiWrites = 1ull << 10;  // 會寫附件以外的地方
constexpr uint64_t kEiDs = 1ull << 11;  // 看得到深度模板狀態
constexpr uint64_t kEiDsOn = 1ull << 12;  // 靜態開著深度、模板或 depth bounds 測試
constexpr uint64_t kEiDsDynD = 1ull << 13, kEiDsDynS = 1ull << 14, kEiDsDynB = 1ull << 15;  // 開關是動態狀態
constexpr uint64_t kEiCb = 1ull << 16;  // 看得到混合狀態
constexpr uint64_t kEiCbPart = 1ull << 17;  // 有混合、logic op、只寫部分通道，或開關是動態狀態
constexpr uint64_t kEiKills = 1ull << 18;  // 有 shader 會丟掉像素（SpvIo::kills）
constexpr int kEiOuts = 24;  // bit24～31：fragment shader 寫哪幾張顏色附件（SpvIo::outs）

uint64_t ei_shader_bits(const viple_dual_inter::SpvIo &s) {
  return s.known ? kEiShader | s.sets | (s.writes ? kEiWrites : 0) | (s.kills ? kEiKills : 0) | ((uint64_t) s.outs << kEiOuts) : kEiHidden;
}

void ei_note_module(uint64_t key, const uint32_t *code, size_t words) {
  using namespace viple_dual_inter;
  g.ei_mods[key] = ei_shader_bits(spv_io(code, words));
}

// 建 pipeline 之後（拿著 g.mu）。library 與由 library 連結的只能讀「自己那一部分」的狀態，其餘指標規格說可以是任意值
void ei_note_pipe(VkPipeline p, const VkGraphicsPipelineCreateInfo &ci) {
  using namespace viple_dual_inter;
  constexpr VkGraphicsPipelineLibraryFlagsEXT kPre = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, kFs = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
                                              kOut = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
  const VkGraphicsPipelineLibraryCreateInfoEXT *lib = nullptr;
  const VkPipelineLibraryCreateInfoKHR *link = nullptr;
  const VkPipelineRenderingCreateInfo *fmt = nullptr;
  VkPipelineCreateFlags2 fl = ci.flags;
  for (auto *n = (const VkBaseInStructure *) ci.pNext; n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) fl = ((const VkPipelineCreateFlags2CreateInfo *) n)->flags;
    if (n->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) lib = (const VkGraphicsPipelineLibraryCreateInfoEXT *) n;
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) link = (const VkPipelineLibraryCreateInfoKHR *) n;
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) fmt = (const VkPipelineRenderingCreateInfo *) n;
  }
  const bool linked = link && link->libraryCount;
  const VkGraphicsPipelineLibraryFlagsEXT part = lib ? lib->flags : (linked || (fl & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR)) ? 0 : kPre | kFs | kOut;
  uint64_t f = 0;
  for (uint32_t i = 0; linked && i < link->libraryCount; i++) {
    const uint64_t *l = g.ei_pipes.get(K(link->pLibraries[i]));
    f |= l ? *l : kEiHidden;
  }
  if (part & (kPre | kFs))
    for (uint32_t i = 0; i < ci.stageCount; i++) {
      const auto &s = ci.pStages[i];
      if (!(part & (s.stage == VK_SHADER_STAGE_FRAGMENT_BIT ? kFs : kPre))) continue;
      uint64_t m = kEiHidden;  // 只給識別碼（VK_EXT_shader_module_identifier）的也算看不到
      if (s.module) {
        if (const uint64_t *x = g.ei_mods.get(K(s.module))) m = *x;
      } else
        for (auto *n = (const VkBaseInStructure *) s.pNext; n; n = n->pNext)
          if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            auto *c = (const VkShaderModuleCreateInfo *) n;
            m = ei_shader_bits(spv_io(c->pCode, c->codeSize / 4));
          }
      f |= m;
    }
  bool dyn_discard = false;
  auto each_dyn = [&](auto fn) {
    for (uint32_t i = 0; ci.pDynamicState && i < ci.pDynamicState->dynamicStateCount; i++) fn(ci.pDynamicState->pDynamicStates[i]);
  };
  each_dyn([&](VkDynamicState d) { dyn_discard = dyn_discard || d == VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE; });
  const bool discard = (part & kPre) && !dyn_discard && ci.pRasterizationState && ci.pRasterizationState->rasterizerDiscardEnable;
  // 完整的 pipeline：附件格式都是 UNDEFINED 時，對應的狀態指標不保證有效
  const bool has_ds = !(part & kOut) || ci.renderPass || (fmt && (fmt->depthAttachmentFormat != VK_FORMAT_UNDEFINED || fmt->stencilAttachmentFormat != VK_FORMAT_UNDEFINED));
  if ((part & kFs) && !discard) {
    if (!has_ds) f |= kEiDs;  // 沒有深度格式：這支 pipeline 碰不到深度
    else {
      each_dyn([&](VkDynamicState d) {
        if (d == VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE) f |= kEiDsDynD;
        if (d == VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE) f |= kEiDsDynS;
        if (d == VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE) f |= kEiDsDynB;
      });
      if (const auto *ds = ci.pDepthStencilState) {
        f |= kEiDs;
        if ((ds->depthTestEnable && !(f & kEiDsDynD)) || (ds->stencilTestEnable && !(f & kEiDsDynS)) || (ds->depthBoundsTestEnable && !(f & kEiDsDynB))) f |= kEiDsOn;
      } else if ((f & kEiDsDynD) && (f & kEiDsDynS) && (f & kEiDsDynB)) f |= kEiDs;
    }
  }
  if ((part & kOut) && !discard) {
    bool col = ci.renderPass != VK_NULL_HANDLE;
    for (uint32_t i = 0; !col && fmt && i < fmt->colorAttachmentCount; i++) col = fmt->pColorAttachmentFormats[i] != VK_FORMAT_UNDEFINED;
    if (const auto *cb = col ? ci.pColorBlendState : nullptr; cb && cb->pAttachments) {
      f |= kEiCb;
      if (cb->logicOpEnable) f |= kEiCbPart;
      for (uint32_t i = 0; i < cb->attachmentCount; i++) {
        if (fmt && !ci.renderPass && (i >= fmt->colorAttachmentCount || fmt->pColorAttachmentFormats[i] == VK_FORMAT_UNDEFINED)) continue;
        if (cb->pAttachments[i].blendEnable || (cb->pAttachments[i].colorWriteMask & 0xf) != 0xf) f |= kEiCbPart;
      }
    }
    each_dyn([&](VkDynamicState d) {
      if (d == VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT || d == VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT || d == VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT || d == VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT ||
          d == VK_DYNAMIC_STATE_COLOR_BLEND_ADVANCED_EXT)
        f |= kEiCbPart;
    });
  }
  g.ei_pipes[K(p)] = f;
}

// 目前這支 pipeline 的 draw 會不會讀寫深度或模板。看不到就當成會
bool ei_uses_depth(const Cb *c, uint64_t f) {
  if (!(f & kEiDs) || (f & kEiDsOn)) return true;
  if ((f & kEiDsDynD) && !(c->has_dtest && !c->dtest)) return true;
  if ((f & kEiDsDynS) && !(c->has_stencil && !c->stencil_en)) return true;
  return (f & kEiDsDynB) && c->ei_dbounds != 1;
}
thread_local int t_ei_hold = 0;  // 產生的包裝正在翻譯 resolve：影像由 ei_xfer 處理，不當成看不懂的讀者

bool ei_live() { return g_ei.on > 0 && g_ei.dev.load(std::memory_order_relaxed) == t_dev && g_ei.t.on(); }

void ei_stop(const char *why) {
  if (g_ei.on <= 0 || g_ei.dev.load(std::memory_order_relaxed) != t_dev || g_ei.t.off()) return;
  g_ei.t.disable();
  logfmt("[VIPLE-DUAL-INTER] stopped: %s; every pass is drawn on both GPUs from now on", why);
  g_ei.stop_logged = true;
}

void ei_new_tracker() {
  using namespace viple_dual_inter;
  g_ei.t = Tracker(g_ei.on == 2 ? Mode::Split : Mode::Probe, g_ei.cut, g_ei.cs_on);
  if (g_ei.on == 1) g_ei.t.enable_diag();
}

void ei_device_gone() {
  if (g_ei.dev.load(std::memory_order_relaxed) != t_dev) return;
  if (g_eic.pool && g.A.destroy_qp) g.A.destroy_qp(devA(), g_eic.pool, nullptr);  // 應用程式關裝置前已經等 GPU 閒置
  g_eic = {};
  if (g_eiq.pool[0] && g.A.destroy_qp) g.A.destroy_qp(devA(), g_eiq.pool[0], nullptr);
  if (g_eiq.pool[1]) g.q_pools.push_back(g_eiq.pool[1]);  // 第二張卡的物件統一在關它的裝置時銷毀（destroy_b_objects）
  g_eiq = {};
  ei_new_tracker();
  g_ei.tid = nullptr;
  g_ei.stop_logged = false;
  g_ei.s = {};
  g_ei.n_draw = g_ei.s_draw = g_ei.miss_logged = g_ei.broken_logged = 0;
  g_ei.dev.store(nullptr);
}

// 有節點猜錯：記下來，並讓這條 command buffer 所在的那一幀不送
void ei_after(Cb *c) {
  if (g_ei.t.healing()) vs_taint(c, kTaintInter);
  if (g_ei.t.off() && !g_ei.stop_logged) {
    g_ei.stop_logged = true;
    logf("[VIPLE-DUAL-INTER] stopped: too many wrong guesses; every pass is drawn on both GPUs from now on");
  }
  if (g_ei.t.stats().miss == g_ei.miss_logged) return;
  g_ei.miss_logged = g_ei.t.stats().miss;
  const auto &m = g_ei.t.last_miss();
  if (!m.key) return;  // 切斷撤回：ei_cut_note 記
  auto it = g.images.find(m.img);
  logfmt("[VIPLE-DUAL-INTER] wrong guess #%llu: image %ux%u fmt=%d is valid on GPU mask %u but mask %u was needed; pass %016llx goes back to both GPUs and this pair is not sent", (unsigned long long) g_ei.miss_logged,
    it == g.images.end() ? 0 : it->second.w, it == g.images.end() ? 0 : it->second.h, it == g.images.end() ? 0 : (int) it->second.format, (unsigned) m.valid, (unsigned) m.need, (unsigned long long) m.key);
}

// 任何一個顏色 XR swapchain（投影層以外的也算：平面層的內容兩張卡都要）
bool ei_is_xr(uint64_t key) {
  if (mp_is_sc(key)) return true;
  if (!g.eye || !(g.eye->flags & kVipleEyeFlagImages)) return false;
  const uint32_t n = std::min(g.eye->sc_count, kVipleEyeMaxImages);
  for (uint32_t i = 0; i < n; i++)
    if (g.eye->sc_image[i] == key) return true;
  return false;
}
// 只追蹤能當附件的：descriptor 裡的影像只掃得到這種（ep_set_imgs），複製進別種貼圖再取樣會看不到誰讀了
bool ei_trackable(uint64_t key, const Img &im) {
  return (im.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && im.layers == 1 && im.mips == 1 && im.depth == 1 && !im.proxy && !im.ext && !im.mvs_eye && im.mp_tag != 1 && im.mp_tag != 2 && im.mp_tag != 4 && !ei_is_xr(key);
}
// ---------------------------------------------------------------- 量第一筆 draw 有沒有蓋滿（只在 probe）

// BeginRendering 之前：先拿一格、重設（vkCmdResetQueryPool 只能在繪圖層外面）
void ei_cov_arm(Cb *c) {
  if (g_eic.failed || g_eic.now >= EiCov::kPerFrame || !c->app || !c->aq.empty() || c->q_active || c->xfb_on) return;
  if (!g.A.create_qp || !g.A.get_query || !g.A.cmd_reset_q || !g.occl_precise || !fn2<PFN_vkCmdBeginQuery>(2, "vkCmdBeginQuery").a || !fn2<PFN_vkCmdEndQuery>(3, "vkCmdEndQuery").a) return;
  if (!g_ei.t.want_cover(c->ei)) return;
  if (!g_eic.pool) {
    VkQueryPoolCreateInfo ci {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType = VK_QUERY_TYPE_OCCLUSION;
    ci.queryCount = EiCov::kN;
    if (g.A.create_qp(devA(), &ci, nullptr, &g_eic.pool) != VK_SUCCESS) return (void) (g_eic.failed = true, g_eic.pool = VK_NULL_HANDLE);
  }
  for (int i = 0; i < EiCov::kN; i++) {
    const int s = (g_eic.next + i) % EiCov::kN;
    if (g_eic.s[s].key) continue;
    g_eic.next = s + 1;
    g_eic.now++;
    g_eic.s[s] = {c->ei.key, 0, g_eic.frame};
    c->ei_q = (int16_t) s;
    c->ei_qon = false;
    g.A.cmd_reset_q(c->app, g_eic.pool, (uint32_t) s, 1);
    return;
  }
}
void ei_cov_end(Cb *c) {
  if (c->ei_q < 0) return;
  if (c->ei_qon) fn2<PFN_vkCmdEndQuery>(3, "vkCmdEndQuery").a(c->app, g_eic.pool, (uint32_t) c->ei_q);
  else g_eic.s[c->ei_q].key = 0;  // 這一層沒有可以量的 draw
  c->ei_q = -1;
  c->ei_qon = false;
}
// 第一筆 draw：不混合、寫全部通道才量得出意義。樣本數把深度測試、discard、scissor、sample mask 都算進去了
void ei_cov_begin(Cb *c, uint64_t pf) {
  if (c->ei_q < 0) return;
  if (!(pf & kEiCb) || (pf & kEiCbPart) || !c->aq.empty() || c->q_active || c->xfb_on) return ei_cov_end(c);
  g_eic.s[c->ei_q].want = c->ei_want;
  fn2<PFN_vkCmdBeginQuery>(2, "vkCmdBeginQuery").a(c->app, g_eic.pool, (uint32_t) c->ei_q, VK_QUERY_CONTROL_PRECISE_BIT);
  c->ei_qon = true;
}
// 一幀結束：讀已經做完的。不等待；command buffer 沒送出去的永遠不會好，120 幀後放掉
void ei_cov_poll() {
  g_eic.frame++;
  g_eic.now = 0;
  for (int i = 0; g_eic.pool && i < EiCov::kN; i++) {
    auto &s = g_eic.s[i];
    if (!s.key || s.frame + 4 > g_eic.frame) continue;
    uint64_t v[2] {};
    const VkResult r = g.A.get_query(devA(), g_eic.pool, (uint32_t) i, 1, sizeof v, v, sizeof v, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (r == VK_SUCCESS && v[1]) g_ei.t.cover(s.key, v[0], s.want);
    else if (s.frame + 120 > g_eic.frame) continue;
    s.key = 0;
  }
}

// ---------------------------------------------------------------- 量測式切斷（VIPLE_MIRROR_INTER=2）

// 目前這一筆（那一層的第一筆）能不能當成蓋滿整張。蓋不蓋得滿由 query 決定，這裡擋的是 query 看不出來的，與一看就知道不會滿的
uint8_t ei_cut_no(const Cb *c, uint64_t pf) {
  using namespace viple_dual_inter;
  if (!c->ei_want) return kCutAttachments;
  if (c->draw_inst != 1 || (c->draw_vtx != 3 && c->draw_vtx != 4 && c->draw_vtx != 6)) return kCutDraw;
  if (!(pf & kEiCb) || (pf & kEiCbPart)) return kCutBlend;
  if (ei_uses_depth(c, pf)) return kCutDepth;
  if (!(pf & kEiShader) || (pf & kEiHidden)) return kCutShader;
  if (pf & kEiKills) return kCutDiscard;
  if (c->ei_outs & ~(uint8_t) (pf >> kEiOuts)) return kCutOutputs;
  const auto &v = c->vps[0];
  const auto &r = c->scissors[0];
  if (!c->nvp || !c->nsc || !full_view(v.x, v.y, v.width, v.height, r.offset.x, r.offset.y, r.extent.width, r.extent.height, c->ei_w, c->ei_h)) return kCutView;
  return !c->aq.empty() || c->q_active || c->xfb_on ? kCutQuery : kCutOk;
}

void ei_cut_fail(const char *why) {
  if (!g_ei.t.cutting()) return;
  g_ei.t.cut_stop();
  logfmt("[VIPLE-DUAL-INTER] cut stopped: %s; kept content counts as read from now on, pairs up to frame %llu are not sent", why, (unsigned long long) g_ei.t.frame() + viple_dual_inter::kHealFrames - 1);
}

bool ei_cut_pool(bool b) {
  if (g_eiq.failed || g_eiq.pool[b]) return !g_eiq.failed;
  Disp &d = own_disp(b);
  const auto q0 = fn2<PFN_vkCmdBeginQuery>(2, "vkCmdBeginQuery");
  const auto q1 = fn2<PFN_vkCmdEndQuery>(3, "vkCmdEndQuery");
  VkQueryPoolCreateInfo ci {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  ci.queryType = VK_QUERY_TYPE_OCCLUSION;
  ci.queryCount = viple_dual_inter::CutSlots::kN;
  if (g.occl_precise && d.create_qp && d.get_query && d.cmd_reset_q && d.fence_status && (b ? q0.b && q1.b : q0.a && q1.a) && d.create_qp(b ? g.dev_b : devA(), &ci, nullptr, &g_eiq.pool[b]) == VK_SUCCESS) return true;
  g_eiq.pool[b] = VK_NULL_HANDLE;
  g_eiq.failed = true;
  logfmt("[VIPLE-DUAL-INTER] cut not available: no precise occlusion query on GPU %d", b ? 2 : 1);
  return false;
}

// BeginRendering 之前：在實際會畫的那張卡（兩張都畫時量第一張）拿一格、重設。拿不到就不切，那一筆照舊算讀到
void ei_cut_arm(Cb *c) {
  if (!c->app || !c->ei_want || !c->aq.empty() || c->q_active || c->xfb_on || !g_ei.t.want_cover(c->ei)) return;
  const bool b = c->ei.exec == 2;
  if ((b && !(c->b_recording && c->b && c->b_ok && c->skip_rp == 0)) || !ei_cut_pool(b)) return;
  c->ei_cut = g_eiq.slots.take(b, c->ei.key, g_ei.t.frame());
  if (!c->ei_cut.id) return;
  g_eiq.used = true;
  if (b) g.B.cmd_reset_q(c->b, g_eiq.pool[1], (uint32_t) c->ei_cut.i, 1);
  else g.A.cmd_reset_q(c->app, g_eiq.pool[0], (uint32_t) c->ei_cut.i, 1);
}
void ei_cut_begin(Cb *c, uint64_t sig, bool claim) {
  g_eiq.slots.measure(c->ei_cut, sig, c->ei_want, claim);
  c->ei_cuts.push_back(c->ei_cut);
  c->ei_con = true;
  const auto f = fn2<PFN_vkCmdBeginQuery>(2, "vkCmdBeginQuery");
  if (c->ei_cut.b) bq_call(f.b, c->b, g_eiq.pool[1], (uint32_t) c->ei_cut.i, (VkQueryControlFlags) VK_QUERY_CONTROL_PRECISE_BIT);
  else f.a(c->app, g_eiq.pool[0], (uint32_t) c->ei_cut.i, VK_QUERY_CONTROL_PRECISE_BIT);
}
// 下一筆 draw、清除、應用程式自己的 query 或這一層結束之前
void ei_cut_end(Cb *c) {
  if (!c->ei_cut.id) return;
  if (c->ei_con) {
    const auto f = fn2<PFN_vkCmdEndQuery>(3, "vkCmdEndQuery");
    if (c->ei_cut.b) bq_call(f.b, c->b, g_eiq.pool[1], (uint32_t) c->ei_cut.i);
    else f.a(c->app, g_eiq.pool[0], (uint32_t) c->ei_cut.i);
  } else {
    HotLock lk(g.mu);
    g_eiq.slots.drop(c->ei_cut);
  }
  c->ei_cut = {};
  c->ei_con = false;
}
// 有節點不再切：最多記 16 個
void ei_cut_note(const Cb *c, const char *why) {
  const auto n = g_ei.t.stats().cut_broken;
  if (n == g_ei.broken_logged) return;
  g_ei.broken_logged = n;
  if (n <= 16)
    logfmt("[VIPLE-DUAL-INTER] cut withdrawn #%llu: pass %016llx on %ux%u no longer qualifies (%s, %u verts x%u); its kept content counts as read%s", (unsigned long long) n, (unsigned long long) c->ei.key, c->ei_w, c->ei_h, why,
      c->draw_vtx, c->draw_inst, g_ei.t.healing() ? ", this pair is not sent" : "");
}

// 以下三個在送出那邊（拿著外層鎖）
void ei_cut_sent(Cb *c, uint64_t seq, bool b) {
  if (c->ei_fr) g_eiq.fr = std::exchange(c->ei_fr, 0);
  if (c->ei_cuts.empty()) return;
  HotLock lk(g.mu);
  bool ok = true;
  for (const auto &r : c->ei_cuts) ok = g_eiq.slots.sent(r, seq, !r.b || b) && ok;
  c->ei_cuts.clear();
  if (!ok) ei_cut_fail("a measured draw did not reach the second GPU");
}
void ei_cut_lost(uint64_t seq, bool b) {
  if (!g_eiq.used || g_ei.dev.load(std::memory_order_relaxed) != t_dev) return;
  HotLock lk(g.mu);
  if (g_eiq.slots.lost(seq, b)) ei_cut_fail("a measured submission did not run");
}
bool ei_sub_done(bool b, uint64_t seq) {
  for (const auto &s : g.s1b_subs) {
    if (s.seq != seq) continue;
    if (!s.sent) return false;
    if (b ? s.b_done : s.a_done) return true;
    const VkFence f = b ? s.fb : s.fa;
    return f && own_disp(b).fence_status(b ? g.dev_b : devA(), f) == VK_SUCCESS;
  }
  return true;
}
void ei_cut_poll() {
  using namespace viple_dual_inter;
  if (!g_eiq.used || g_ei.dev.load(std::memory_order_relaxed) != t_dev) return;
  HotLock lk(g.mu);
  if (g.split_off || g.b_failed || b_fault_now() != BFault::None) {  // 第二張卡的結果讀不到了。停分眼之後由第一張卡接手（§DUAL-BFAIL）
    g_eiq.slots.clear();
    return ei_cut_fail("the second GPU stopped");
  }
  g_eiq.slots.poll(g_ei.t.frame(), ei_sub_done,
    [](bool b, int i, uint64_t *got) {
      uint64_t v[2] {};
      const VkResult r = own_disp(b).get_query(b ? g.dev_b : devA(), g_eiq.pool[b], (uint32_t) i, 1, sizeof v, v, sizeof v, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
      *got = v[0];
      return r == VK_SUCCESS && v[1];
    },
    [](const CutSlots::Slot &s, bool b, uint64_t got) {
      if (!s.claim) return g_ei.t.cover(s.key, got, s.want, s.sig);
      const bool was = g_ei.t.cutting();
      if (g_ei.t.cut_result(s.key, got, s.want) || g_eiq.logs++ >= 16) return;
      logfmt("[VIPLE-DUAL-INTER] cut was wrong: pass %016llx covered %llu of %llu samples on GPU %d in frame %llu; %s", (unsigned long long) s.key, (unsigned long long) got, (unsigned long long) s.want, b ? 2 : 1,
        (unsigned long long) s.frame, !was ? "already stopped" : g_ei.t.cutting() ? "this pass is not cut from now on and pairs are held until both GPUs have redrawn" : "nothing is cut from now on and pairs are held until both GPUs have redrawn");
    });
}
// 兩眼都畫完、要送出去之前：這一對以前「當成蓋滿」的每一筆都要核對過
bool ei_send_ok(State::CapFrame *f) {
  if (!g_eiq.used || g_ei.dev.load(std::memory_order_relaxed) != t_dev) return true;
  HotLock lk(g.mu);
  ei_cut_poll();
  const bool wait = g_eiq.slots.pending(f->ei_seq);
  g_eiq.late = wait ? g_eiq.late + 1 : 0;
  if (g_eiq.late >= 8) ei_cut_fail("results are still missing when pairs are ready");
  if (!wait && g_ei.t.may_send(f->ei_fr)) return true;
  g_eiq.held++;
  return false;
}

uint64_t ei_shape(const Img &im) { return ((uint64_t) im.w << 40) ^ ((uint64_t) im.h << 16) ^ ((uint64_t) im.format << 4) ^ im.samples; }

// BeginRendering：mp_begin_rp 之後（已知眼別的它分好了）、vs_rp 之前。呼叫端拿著 g.mu
void ei_rp(Cb *c, const VkRenderingInfo *info) {
  using namespace viple_dual_inter;
  if (g_ei.on <= 0) return;  // 沒開：c->ei 從開始錄就是空的
  c->ei = {};
  c->ei_q = -1;
  c->ei_want = 0;
  if (!ei_live()) return;
  static thread_local char me;
  if (!g_ei.tid) g_ei.tid = &me;
  // 停用之後不可以直接離開：已經分過的內容要等補救期（兩張卡都重畫、那幾幀不送）走完，下面照走，begin 會回兩張都畫
  if (g_ei.tid != &me) ei_stop("render passes are recorded on more than one thread");
  if (!(c->begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) || c->is_secondary) ei_stop("command buffer is reusable or secondary");
  if (g_mp.sbs.load(std::memory_order_relaxed)) ei_stop("both eyes share one side-by-side texture");
  struct A {
    uint64_t key;
    Img *im;
    const View *v;
    bool load, color, dep, sten;
    bool write;  // 有任何一個 aspect 可以寫
    uint8_t lo;
    VkImageLayout lay;
    bool now;  // 不等 draw：這一層本身就會讀或改它（load op 清掉、結束時 resolve）
  } at[16];
  int n = 0;
  bool lost = false;
  // kind：0 color、1 depth、2 stencil、3 resolve。wr：這個 aspect 可以寫。rs：這一層結束時會從它 resolve 出去、或 resolve 進來
  // §REVIEW-1223：DXVK 的 ResolveSubresource 是一層只有 begin／end 的繪圖層，沒有任何 draw 也會讀整張來源、寫目標
  auto add = [&](VkImageView view, VkAttachmentLoadOp lo, int kind, VkImageLayout lay, bool wr, bool rs) {
    if (!view) return;
    const View *v = g.views.get(K(view));
    auto it = v ? g.images.find(K(v->image)) : g.images.end();
    if (!v || it == g.images.end() || n >= 16) return (void) (lost = true);
    const bool load = (kind != 3 && lo == VK_ATTACHMENT_LOAD_OP_LOAD) || (info->flags & VK_RENDERING_RESUMING_BIT);
    const bool now = rs || lo == VK_ATTACHMENT_LOAD_OP_CLEAR || lo == VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    for (int i = 0; i < n; i++)
      if (at[i].key == it->first) {
        at[i].load = at[i].load || load;
        at[i].dep = at[i].dep || kind == 1;
        at[i].sten = at[i].sten || kind == 2;
        at[i].write = at[i].write || wr;
        at[i].now = at[i].now || now;
        if (load) at[i].lo = (uint8_t) lo;
        return;
      }
    at[n++] = {it->first, &it->second, v, load, kind == 0 || kind == 3, kind == 1, kind == 2, wr, (uint8_t) lo, lay, now};
  };
  for (uint32_t i = 0; info->pColorAttachments && i < info->colorAttachmentCount; i++) {
    const auto &a = info->pColorAttachments[i];
    const bool rs = a.resolveMode != VK_RESOLVE_MODE_NONE;
    add(a.imageView, a.loadOp, 0, a.imageLayout, true, rs);
    if (rs) add(a.resolveImageView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 3, a.resolveImageLayout, true, true);
  }
  // 唯讀的深度（規格保證內容不變）：layout 是唯讀的，或 storeOp 是 NONE
  auto ro_d = [](const VkRenderingAttachmentInfo &a) {
    return a.storeOp == VK_ATTACHMENT_STORE_OP_NONE || a.imageLayout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL || a.imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
           a.imageLayout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL || a.imageLayout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
  };
  auto ro_s = [](const VkRenderingAttachmentInfo &a) {
    return a.storeOp == VK_ATTACHMENT_STORE_OP_NONE || a.imageLayout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL || a.imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
           a.imageLayout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL || a.imageLayout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
  };
  if (const auto *a = info->pDepthAttachment) {
    const bool rs = a->resolveMode != VK_RESOLVE_MODE_NONE;
    add(a->imageView, a->loadOp, 1, a->imageLayout, !ro_d(*a), rs);
    if (rs) add(a->resolveImageView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 1, a->resolveImageLayout, true, true);
  }
  if (const auto *a = info->pStencilAttachment) {
    const bool rs = a->resolveMode != VK_RESOLVE_MODE_NONE;
    add(a->imageView, a->loadOp, 2, a->imageLayout, !ro_s(*a), rs);
    if (rs) add(a->resolveImageView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 2, a->resolveImageLayout, true, true);
  }
  const bool odd = lost || info->viewMask || info->layerCount > 1 || c->mvs_split || c->mvs_tgt || c->mvs_vma || c->mvs_vmb || (info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT));
  Att a[16];
  bool desktop = c->rp_proxy;
  for (int i = 0; i < n; i++) {
    const Img &im = *at[i].im;
    const VkImageAspectFlags asp = vs_aspect(im.format);
    // 整張蓋掉：不是 LOAD、renderArea 滿版；深度與模板共用一張時兩個都要有
    const bool full = !at[i].load && im.layers == 1 && im.mips == 1 && im.depth == 1 && info->renderArea.offset.x == 0 && info->renderArea.offset.y == 0 && info->renderArea.extent.width >= im.w &&
                      info->renderArea.extent.height >= im.h && (at[i].color || ((!(asp & VK_IMAGE_ASPECT_DEPTH_BIT) || at[i].dep) && (!(asp & VK_IMAGE_ASPECT_STENCIL_BIT) || at[i].sten)));
    a[i] = {at[i].key, !full, !odd && at[i].v->n == 1 && ei_trackable(at[i].key, im), ei_shape(im), !at[i].color, !full && !at[i].color && !at[i].write, at[i].lo, (uint32_t) at[i].lay, at[i].now};
    desktop = desktop || im.proxy;
  }
  const bool may = !odd && c->mp_side == 2 && c->mp_tag == 0 && g_mp.mode == 1 && g.out_local && g.dev_b && !g.split_off && !g.b_failed && c->b_recording && c->b_ok && c->skip_rp == 0 && c->q_active == 0 &&
                   c->aq.empty() && !c->xfb_on && vs_taint_drop_on() && !g_mp.taint_off;
  // 次級 command buffer 裡的 draw、暫停後繼續的層看不完整：保留的內容一開始就算讀到
  const bool defer = !odd && !(info->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
  const uint8_t s = g_ei.t.begin(c->ei, a, n, odd ? 0 : c->mp_tag, desktop, ((uint64_t) info->renderArea.extent.width << 32) | info->renderArea.extent.height, may, defer);
  c->ei_dirty = 1;  // 前面的繪圖層綁的 set 這一層可能沒重綁就直接用
  if ((g_ei.on == 1 || g_ei.t.cutting()) && !odd && c->ei.kind == Ctx::Node && c->ei.npend) {
    // 蓋滿要涵蓋每一張保留的顏色：尺寸與樣本數都一樣才量
    const Img *one = nullptr;
    bool same = info->colorAttachmentCount <= 8;
    for (int i = 0; i < n; i++)
      if (at[i].color) same = same && (!one || (one->w == at[i].im->w && one->h == at[i].im->h && one->samples == at[i].im->samples)), one = at[i].im;
    if (one && asym_ms_cap() && one->samples > asym_ms_cap()) same = false;  // 兩張卡的倍數不同，數到的樣本數不能比
    if (one && same && info->renderArea.offset.x == 0 && info->renderArea.offset.y == 0 && info->renderArea.extent.width >= one->w && info->renderArea.extent.height >= one->h) {
      c->ei_w = one->w, c->ei_h = one->h;
      c->ei_want = (uint64_t) one->w * one->h * std::max<uint32_t>(1, one->samples);
      c->ei_outs = 0;
      for (uint32_t i = 0; i < info->colorAttachmentCount; i++)
        if (info->pColorAttachments[i].imageView) c->ei_outs |= (uint8_t) (1u << i);
      if (g_ei.on == 1) ei_cov_arm(c);
      else ei_cut_arm(c);
    }
  }
  if (s != 3) {
    const int tag = s;  // 1 左＝第一張卡、2 右＝第二張卡
    const int vf = c->pv_a ? 1 : g_mp.verify;  // §DUAL-VERIFY：同 mp_begin_rp
    const int side = ((vf == 1 && tag == 2) || (vf == 2 && tag == 1)) ? 2 : tag - 1;
    c->mp_side = (int8_t) side;
    c->mp_eye_side = side != 2;
    c->rp_eye = side != 2;
    c->mp_tag = (int8_t) tag;
    c->side_c = -1;
  }
  ei_after(c);
}

void ei_end_rp(Cb *c) {
  if (c->ei.kind == viple_dual_inter::Ctx::None) return;
  HotLock lk(g.mu);
  ei_cov_end(c);
  ei_cut_end(c);
  if (c->ei.want != 3) g_ei.n_draw += c->mp_draws;
  g_ei.t.end(c->ei, c->mp_draws);
}

// vkCmdClearAttachments（拿著 g.mu）：第一筆 draw 之前整張清掉的附件，舊內容就沒有人看得到
void ei_clear_att(Cb *c, uint32_t na, const VkClearAttachment *atts, uint32_t nr, const VkClearRect *rects) {
  using namespace viple_dual_inter;
  if (g_ei.on <= 0 || c->ei.kind == Ctx::None || !ei_live() || !atts || !rects) return;
  ei_cov_end(c);
  ei_cut_end(c);
  struct {
    uint64_t img;
    VkImageAspectFlags got;
  } seen[10];
  int n = 0;
  auto add = [&](VkImageView view, VkImageAspectFlags asp) {
    const View *v = view ? g.views.get(K(view)) : nullptr;
    if (!v) return;
    for (int i = 0; i < n; i++)
      if (seen[i].img == K(v->image)) return (void) (seen[i].got |= asp);
    if (n < 10) seen[n++] = {K(v->image), asp};
  };
  for (uint32_t i = 0; i < na; i++) {
    const auto &a = atts[i];
    if (a.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
      if (a.colorAttachment < 4 && a.colorAttachment < c->rp_ncol) add(c->rp_col[a.colorAttachment].imageView, VK_IMAGE_ASPECT_COLOR_BIT);
      else if (a.colorAttachment != VK_ATTACHMENT_UNUSED) g_ei.t.draw(c->ei, false);  // 沒記到是哪一張：全部當成讀到
    }
    if ((a.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) && c->rp_has_depth) add(c->rp_depth.imageView, VK_IMAGE_ASPECT_DEPTH_BIT);
    if ((a.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) && c->rp_has_stencil) add(c->rp_stencil.imageView, VK_IMAGE_ASPECT_STENCIL_BIT);
  }
  for (int i = 0; i < n; i++) {
    auto it = g.images.find(seen[i].img);
    if (it == g.images.end()) continue;
    const Img &im = it->second;
    const VkImageAspectFlags all = vs_aspect(im.format);
    uint32_t w = 0, h = 0;
    bool whole = false;
    for (uint32_t r = 0; r < nr; r++) {
      const VkRect2D &q = rects[r].rect;
      w = std::max(w, q.extent.width), h = std::max(h, q.extent.height);
      whole = whole || (rects[r].baseArrayLayer == 0 && rects[r].layerCount >= 1 && q.offset.x == 0 && q.offset.y == 0 && q.extent.width >= im.w && q.extent.height >= im.h);
    }
    whole = whole && (seen[i].got & all) == all && im.layers == 1 && im.mips == 1 && im.depth == 1;
    g_ei.t.note_clear(c->ei, seen[i].img, w, h, whole);
    g_ei.t.clear_att(c->ei, seen[i].img, whole);
  }
  ei_cut_note(c, "cleared in part");
  ei_after(c);
}

// 第二張卡上這一層 begin 失敗：第一張卡把整層畫完，之後不再分
void ei_b_fail(Cb *c) {
  if (c->ei.exec == 3) return;
  ei_cut_end(c);
  c->mp_side = 2;
  c->mp_eye_side = false;
  c->rp_eye = false;
  ei_stop("a pass could not be recorded on the second GPU");
  vs_taint(c, kTaintInter);
}

// draw 之前：綁定有變動時看它讀了哪些影像、會不會寫到別的地方；還有附件的舊內容沒算讀到時，每一筆都進來
void ei_draw(Cb *c) {
  using namespace viple_dual_inter;
  const uint8_t dirty = std::exchange(c->ei_dirty, (uint8_t) 0);
  if (c->ei_qon) ei_cov_end(c);  // 量的只有第一筆
  if (c->ei_con) ei_cut_end(c);
  if (c->ei.kind == Ctx::None) return;
  HotLock lk(g.mu);
  if (!ei_live()) return;
  const uint64_t *pi = c->cur_pipe ? g.ei_pipes.get(K(c->cur_pipe)) : nullptr;
  const uint64_t pf = pi ? *pi : 0;
  const bool seen = (pf & kEiShader) && !(pf & kEiHidden);  // 每一支 shader 都看得到
  uint64_t sig = 0;
  bool claim = false;
  if (c->ei.npend) {
    const bool blend_known = (pf & kEiCb) || (pf & kEiCbPart);
    g_ei.t.note_draw(c->ei, c->draw_inst ? c->draw_vtx : 0, c->draw_inst, !blend_known ? 0 : (pf & kEiCbPart) ? 2 : 1);
    const uint8_t no = g_ei.on == 1 || g_ei.t.cutting() ? ei_cut_no(c, pf) : (uint8_t) kCutQuery;
    if (g_ei.on == 1) g_ei.t.note_cut(c->ei, no);
    // 第二張卡的這一層沒有 begin 起來就不能在它上面量
    if (c->ei_cut.id && no == kCutOk && (!c->ei_cut.b || (c->b_rp && c->skip_rp == 0 && c->b_recording))) sig = mix(c->draw_vtx, c->ei_outs) | 1;
    claim = g_ei.t.draw(c->ei, ei_uses_depth(c, pf), sig);
    ei_cut_note(c, no ? cut_no_name(no) : sig ? "other draw" : "no query");
  }
  if (c->xfb_on) g_ei.t.effect(c->ei);
  if (dirty & 1) {
    // 會不會寫：看得到 shader 就看 shader，看不到才看 set layout 有沒有 storage（唯讀的 buffer 也會是這個型別）
    if (seen ? (pf & kEiWrites) != 0 : !c->push_stor.empty()) g_ei.t.effect(c->ei);
    for (int i = 0; i < 8; i++) {
      if (!c->gsets[i] || (seen && !(pf & (1ull << i)))) continue;  // 前一支 pipeline 留下來、這一支沒宣告的 set 讀不到
      SetRec &r = *set_rec(c->gsets[i]);
      if (!seen && ep_storage_dsl(r.dsl)) g_ei.t.effect(c->ei);
      ep_set_imgs(r, [&](uint64_t k) { g_ei.t.read(c->ei, k, kByOpaque); });
    }
    for (uint64_t k : c->push_imgs) g_ei.t.read(c->ei, k, kByOpaque);
    for (auto &s : c->push_stor) g_ei.t.read(c->ei, s.img, kByOpaque);
  }
  if (c->ei_q >= 0) ei_cov_begin(c, pf);
  if (c->ei_cut.id) {
    if (sig) ei_cut_begin(c, sig, claim);
    else ei_cut_end(c);
  }
  if (c->ei.npend || c->ei_qon || c->ei_con) c->ei_dirty = 2;  // 下一筆也要進來
  ei_after(c);
}

// dispatch：只寫 storage image 的那一筆（VIPLE_MIRROR_INTER_CS 開著時）也當鏈上的節點，
// 往回推到它讀的影像；其餘照舊讀寫都當成兩張卡都要。mask：這支 shader 用到哪幾個 set（不知道就全部）；
// kind：0 直接、1 間接、2 base（組數）；cs_eye：§SBS-CS-SPLIT 已經決定的分法（≠2 時以它為準，這裡只做舊行為）。
// 回傳這一筆該給哪張卡（0 第一張、1 第二張、2 兩張）與 cs_eye 合併之後的值由 img_note_dispatch 決定；
// 這裡回的是 §EYE-INTER 的判斷（含 §DUAL-VERIFY 的調整）
int ei_dispatch(Cb *c, uint32_t mask, int kind, uint32_t gx, uint32_t gy, uint32_t gz, int cs_eye) {
  using namespace viple_dual_inter;
  if (!ei_live()) return 2;
  auto old_reads = [&] {
    Ctx none;
    for (uint32_t i = 0; i < 8; i++)
      if (c->csets[i] && (mask & (1u << i))) ep_set_imgs(*set_rec(c->csets[i]), [&](uint64_t k) { g_ei.t.read(none, k, kByCompute); });
    for (uint64_t k : c->push_imgs) g_ei.t.read(none, k, kByCompute);
    for (auto &s : c->push_stor) g_ei.t.read(none, s.img, kByCompute);
    ei_after(c);
  };
  if (!g_ei.cs_on || cs_eye != 2) return old_reads(), 2;
  // 這支 pipeline 的 shader 統計（看不懂就 known=false，分類會退回）
  const CsPipe *pp = nullptr;
  if (auto pi = c->cs_pipe ? g.cs_pipes.find(K(c->cs_pipe)) : g.cs_pipes.end(); pi != g.cs_pipes.end()) pp = &pi->second;
  const CsIo io = pp ? pp->csio : CsIo {};
  const uint32_t used = io.known ? io.sets : mask;
  // 綁定的 storage image（輸出）與 set 本身看不看得見（bindless）
  bool bindless = false;
  std::vector<uint64_t> outs, oshapes;
  std::vector<ImgSub> osubs;
  bool untracked = false;
  auto add_out = [&](const ImgSub &sub) {
    if (!sub.img) return;
    for (uint64_t o : outs)
      if (o == sub.img) return;
    auto it = g.images.find(sub.img);
    if (it == g.images.end() || sub.mip != 0 || !ei_trackable(sub.img, it->second)) untracked = true;
    outs.push_back(sub.img);
    oshapes.push_back(it == g.images.end() ? 0 : ei_shape(it->second));
    osubs.push_back(sub);
  };
  for (uint32_t i = 0; i < 8; i++) {
    if (!(used & (1u << i))) continue;
    if (!c->csets[i]) {
      bindless = true;  // shader 用得到、卻沒有綁 set：看不到它寫／讀什麼
      continue;
    }
    SetRec &r = *set_rec(c->csets[i]);
    if (r.dsl && r.dsl->ubind) bindless = true;
    if (r.px && r.dsl) {
      std::vector<uint32_t> seen;
      const uint64_t *A = r.px->arena.p;
      for (uint32_t sg = r.head; sg && sg <= r.px->arena.n; sg = (uint32_t) (A[sg - 1] >> 32))
        seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
          if (!desc_is_img(x.type)) return;
          for (uint32_t j = 0; j < x.count; j++) {
            const uint32_t key = x.binding * 4096u + x.elem + j;
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            if (x.type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) continue;
            const View *v = q[j * 3 + 1] ? g.views.get(q[j * 3 + 1]) : nullptr;
            if (v) add_out(v->ref());
            else untracked = true;  // storage image 綁了但認不出來是哪一張
          }
        });
    }
    if (r.imgs)
      for (auto &e : *r.imgs)
        if (e.storage) add_out(e.sub);
  }
  for (auto &s : c->push_stor) add_out(s);
  if ((int) outs.size() > kMaxOut) untracked = true;
  // 讀到的影像（取樣與 push descriptor；純寫的 storage image 不算讀，shader 也讀 storage image 時見下）；
  // ep_set_imgs 不分取樣與否（storage 也回報），不能直接拿來當輸入清單，會把寫的誤當成讀的
  std::vector<uint64_t> ins;
  for (uint32_t i = 0; i < 8; i++) {
    if (!c->csets[i] || !(used & (1u << i))) continue;
    SetRec &r = *set_rec(c->csets[i]);
    if (r.px && r.dsl) {
      std::vector<uint32_t> seen;
      const uint64_t *A = r.px->arena.p;
      for (uint32_t sg = r.head; sg && sg <= r.px->arena.n; sg = (uint32_t) (A[sg - 1] >> 32))
        seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
          if (!desc_is_img(x.type) || x.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) return;
          for (uint32_t j = 0; j < x.count; j++) {
            const uint32_t key = x.binding * 4096u + x.elem + j;
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            const View *v = q[j * 3 + 1] ? g.views.get(q[j * 3 + 1]) : nullptr;
            if (v && (v->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) ins.push_back(K(v->image));
          }
        });
    }
    if (r.imgs)
      for (auto &e : *r.imgs)
        if (!e.storage) ins.push_back(e.sub.img);
  }
  for (uint64_t k : c->push_imgs) ins.push_back(k);
  if (io.img_read)
    for (uint64_t o : outs) ins.push_back(o);
  std::sort(ins.begin(), ins.end());
  ins.erase(std::unique(ins.begin(), ins.end()), ins.end());
  // 蓋不蓋得滿：組數 × LocalSize 要蓋住每一張輸出的每個 texel（間接 dispatch 的組數不知道，不量）
  std::vector<char> keeps(outs.size(), 0);
  bool partial = false;
  if (kind != 1)
    for (size_t i = 0; i < outs.size(); i++) {
      auto it = g.images.find(outs[i]);
      if (it == g.images.end()) continue;
      const Img &im = it->second;
      const ImgSub &sub = osubs[i];
      const bool cov = cs_covers(gx, io.lx, std::max(1u, im.w >> sub.mip)) && cs_covers(gy, io.ly, std::max(1u, im.h >> sub.mip)) &&
                       cs_covers(gz, io.lz, im.depth > 1 ? im.depth : std::max(1u, sub.n));
      keeps[i] = cov ? 0 : 1;
      partial = partial || !cov;
    }
  CsFacts f;
  f.secondary = c->is_secondary;
  f.bindless = bindless;
  f.spv_known = io.known;
  f.img_write = io.img_write;
  f.texel = io.texel;
  f.buf_write = io.buf_write;
  f.buf_read = io.buf_read;
  f.atomic = io.atomic;
  f.indirect = kind == 1;  // 參數 buffer 是不是 GPU 寫的沒有可靠紀錄，間接一律退回（比清單嚴格，不放寬）
  f.has_output = io.img_write && !outs.empty();
  f.untracked_output = untracked || (io.img_write && outs.empty());
  f.partial = partial;
  const uint8_t why = cs_classify(f);
  if (why == kCsSecondary || why == kCsBindless || why == kCsUnknown || why == kCsNoOutput || why == kCsUntracked) {
    g_ei.t.cs_fail(why);  // 節點建不起來：照舊把讀到的記成兩張卡都要
    return old_reads(), 2;
  }
  const bool may = g_mp.mode == 1 && g.out_local && g.dev_b && !g.split_off && !g.b_failed && c->b_recording && c->b_ok && c->skip_rp == 0 && c->q_active == 0 && c->aq.empty() &&
                   !c->xfb_on && vs_taint_drop_on() && !g_mp.taint_off;
  bool kb[kMaxOut] {};
  for (size_t i = 0; i < outs.size() && i < kMaxOut; i++) kb[i] = keeps[i] != 0;
  const uint8_t ex = g_ei.t.dispatch(K(c->cs_pipe), outs.data(), oshapes.data(), (int) outs.size(), ins.data(), (int) ins.size(), kb, why, may);
  ei_after(c);
  int eye = ex == 1 ? 0 : ex == 2 ? 1 : 2;
  if (eye != 2) {
    const int vf = c->pv_a ? 1 : g_mp.verify;  // §DUAL-VERIFY：同 ei_rp
    if ((vf == 1 && eye == 1) || (vf == 2 && eye == 0)) eye = 2;
    else if (eye == 1) c->pv_old = true;  // A 沒做右眼這一筆，這一幀不能比
  }
  return eye;
}

// render pass 外、看不懂或會離開 GPU 的用途
void ei_other(Cb *c, VkImage x, uint16_t why) {
  if (!x || !ei_live()) return;
  viple_dual_inter::Ctx none;
  g_ei.t.read(none, K(x), why);
  ei_after(c);
}
void ei_gen_img(VkImage x) {
  if (!t_ei_hold) ei_other(nullptr, x, viple_dual_inter::kByUnknown);
}

// 舊式 render pass：附件從 framebuffer 查。當成看不懂的繪圖層（它讀到的兩張卡都要）
void ei_legacy_rp(Cb *c, const Fb *fb) {
  using namespace viple_dual_inter;
  if (!c || g_ei.on <= 0) return;
  c->ei = {};
  c->ei_q = -1;
  if (!ei_live()) return;
  if (!fb || (fb->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)) ei_stop("legacy render pass with unknown attachments");
  std::vector<Att> a;
  for (uint64_t k : fb ? fb->imgs : std::vector<uint64_t> {}) a.push_back({k, true, false, 0});
  g_ei.t.begin(c->ei, a.data(), (int) a.size(), 0, false, 0, false);
  c->ei_dirty = 1;
  ei_after(c);
}

// copy／blit／resolve 的一個 region（mp_note_xfer 認完眼別之後）。一幀的結尾也在這裡看：兩眼都複製進 XR swapchain
void ei_xfer(Cb *c, VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, uint32_t w, uint32_t h) {
  using namespace viple_dual_inter;
  if (g_ei.on == 0) return;
  if (g_ei.on < 0) {
    const int v = ei_cfg();
    g_ei.cut = v == 3;
    g_ei.on = std::min(v, 2);
    if (mp_mode() != 1 || !g.out_local) g_ei.on = 0;
    if (g_ei.on) {
      g_ei.cs_on = ei_cfg_cs() != 0;
      ei_new_tracker();
      logfmt("[VIPLE-DUAL-INTER] intermediate textures by eye: %s (VIPLE_MIRROR_INTER)", g_ei.cut ? "split, first draws that cover everything cut the old content" : g_ei.on == 2 ? "split" : "probe only");
      if (g_ei.cs_on) logf("[VIPLE-DUAL-INTER] compute dispatches that only write images are chain nodes too (VIPLE_MIRROR_INTER_CS=1)");
    }
    if (!g_ei.on) return;
  }
  auto is = g.images.find(K(src)), id = g.images.find(K(dst));
  if (is == g.images.end() || id == g.images.end()) return;
  Img &D = id->second;
  uint8_t eyes = 0;
  bool sc = false;
  if (mp_is_sc(K(dst))) {
    const int se = D.layers == 1 ? mp_sc_eye(K(dst)) : -1;
    const uint32_t nl = ds.layerCount == VK_REMAINING_ARRAY_LAYERS ? D.layers - std::min(D.layers, ds.baseArrayLayer) : ds.layerCount;
    if (se >= 0) eyes = (uint8_t) (1u << se);
    else
      for (uint32_t l = ds.baseArrayLayer; l < ds.baseArrayLayer + nl && l < 2; l++) eyes |= (uint8_t) (1u << l);
    sc = eyes != 0;
  } else if (D.mp_tag == 1 || D.mp_tag == 2) eyes = D.mp_tag;
  if (sc && !g_ei.dev.load(std::memory_order_relaxed)) {
    // 從這裡開始追蹤這個裝置。已經在畫的那一幀只看到後半，照樣當一幀（鍵不會穩定，不會學到東西）
    if (g.engine != "DXVK") {
      g_ei.on = 0;
      logf("[VIPLE-DUAL-INTER] not used: this device does not record in execution order");
      return;
    }
    g_ei.dev.store(t_dev);
  }
  if (!ei_live()) return;
  const bool whole = D.layers == 1 && D.mips == 1 && D.depth == 1 && w >= D.w && h >= D.h && (ds.aspectMask & vs_aspect(D.format)) == vs_aspect(D.format);
  g_ei.t.copy(K(src), {K(dst), !whole, ei_trackable(K(dst), D), ei_shape(D)}, eyes, D.proxy, whole, mix(((uint64_t) w << 32) | h, ((uint64_t) ss.baseArrayLayer << 32) | ss.mipLevel));
  ei_after(c);
  const uint64_t fr = g_ei.t.frame();
  if (!sc || !g_ei.t.submit_eyes(eyes)) return;
  if (g_ei.on == 1) ei_cov_poll();
  if (c && g_ei.cut) c->ei_fr = fr;  // 這條 command buffer 送出去時，第 fr 幀就齊了
}

void ei_clear(VkImage img, uint32_t n, const VkImageSubresourceRange *ranges) {
  if (!ei_live()) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) return;
  const Img &im = it->second;
  VkImageAspectFlags got = 0;
  for (uint32_t i = 0; ranges && i < n; i++)
    if (ranges[i].baseMipLevel == 0 && ranges[i].baseArrayLayer == 0 && im.mips == 1 && im.layers == 1) got |= ranges[i].aspectMask;
  if ((got & vs_aspect(im.format)) == vs_aspect(im.format)) g_ei.t.cleared(K(img));
}

// barrier 的 oldLayout 是 UNDEFINED：內容依規格可以丟掉，之後的 LOAD 不算用到舊的
void ei_barrier(VkImage img, const VkImageSubresourceRange &r) { ei_clear(img, 1, &r); }

void ei_image_gone(uint64_t key) {
  if (ei_live()) g_ei.t.gone(key);
}

// probe：還是兩張卡都要的 draw，是被誰要去的。只看「哪些原因碰到它」不夠：很少出現的層、猜錯過的層擋住整串時，那些原因全是 0
void ei_report_why(int level, const char *what) {
  using namespace viple_dual_inter;
  static const char *const kRoot[] = {"left-eye-image", "right-eye-image", "desktop", "compute", "cpu", "untracked-pass", "unknown-command", "shader-writes-storage", "too-many-readers", "reader-not-known-yet", "wrong-guess-before", "nothing"};
  static_assert(sizeof kRoot / sizeof kRoot[0] == kRootNone + 1);
  static const char *const kPhase[] = {"left", "right", "after"};
  auto tex = [](uint64_t img) {
    char b[64];
    auto it = g.images.find(img);
    std::snprintf(b, sizeof b, "%ux%u fmt=%d", it == g.images.end() ? 0 : it->second.w, it == g.images.end() ? 0 : it->second.h, it == g.images.end() ? 0 : (int) it->second.format);
    return std::string(b);
  };
  auto side = [&](const Why::Side &x) {
    char b[200];
    std::snprintf(b, sizeof b, "%s (%u reads later, last one %s; pass on %s in phase %s, seen %u times, last %llu frames ago)", kRoot[x.root], x.steps, !x.steps ? "none" : x.how & Tracker::kReal ? "sampled" : x.how & Tracker::kKeepOwn ? "drawn-over-same-eye" : "drawn-over-old-content",
      tex(x.img).c_str(), kPhase[x.phase < 3 ? x.phase : 0], x.times, (unsigned long long) x.ago);
    return std::string(b);
  };
  const auto v = g_ei.t.why(level);
  for (size_t i = 0; i < v.size() && i < 5; i++)
    logfmt("[VIPLE-DUAL-INTER] why both (%s) %zu/%zu: %llu draws/frame in %u passes, largest on %s | GPU 1 for %s | GPU 2 for %s", what, i + 1, v.size(), (unsigned long long) v[i].draws, v[i].nodes, tex(v[i].img).c_str(), side(v[i].side[0]).c_str(),
      side(v[i].side[1]).c_str());
}

// probe：被判成兩眼都要的貼圖，每張一行。30 秒一輪、整場最多 6 輪、每輪最多 24 張（自己有原因的先，再照「面積×層數」）
void ei_report_images() {
  using namespace viple_dual_inter;
  Diag *dg = g_ei.t.diag();
  if (!dg || g_eic.reps >= 6) return;
  const uint64_t now = now_ns(), fr = g_ei.t.stats().frames;
  if (!g_eic.rep_ns) return (void) (g_eic.rep_ns = now, g_eic.rep_frame = fr, g_ei.t.next_window());
  if (now - g_eic.rep_ns < 30ull * 1000000000ull || fr < g_eic.rep_frame + 300) return;
  const double d = (double) (fr - g_eic.rep_frame);
  g_eic.rep_ns = now;
  g_eic.rep_frame = fr;
  g_eic.reps++;
  struct Row {
    const ImgDiag *d;
    const Img *im;
    uint16_t cause;
    bool own;
    uint64_t rank;
  };
  std::vector<Row> v;
  for (auto &kv : g_ei.t.both_images()) {
    const ImgDiag *x = dg->find(kv.first);
    auto it = g.images.find(kv.first);
    if (!x || it == g.images.end() || !(x->w[0] + x->w[1] + x->w[2])) continue;
    const bool own = kv.second || x->keep_this || x->keep_prev || x->dkeep_this || x->dkeep_prev || x->read_other;
    v.push_back({x, &it->second, kv.second, own, (uint64_t) it->second.w * it->second.h * (x->w[0] + x->w[1] + x->w[2])});
  }
  std::sort(v.begin(), v.end(), [](const Row &a, const Row &b) { return a.own != b.own ? a.own : a.rank > b.rank; });
  const WhatIf w0 = g_ei.t.what_if(0), w1 = g_ei.t.what_if(1), w2 = g_ei.t.what_if(2);
  logfmt("[VIPLE-DUAL-INTER] what-if (draws/frame left/right/both): now=%llu/%llu/%llu full-cover-draws-cut=%llu/%llu/%llu every-carry-over-cut=%llu/%llu/%llu (the last one is only an upper bound)", (unsigned long long) w0.dleft,
    (unsigned long long) w0.dright, (unsigned long long) w0.dboth, (unsigned long long) w1.dleft, (unsigned long long) w1.dright, (unsigned long long) w1.dboth, (unsigned long long) w2.dleft, (unsigned long long) w2.dright,
    (unsigned long long) w2.dboth);
  ei_report_why(0, "now");
  ei_report_why(1, "full-cover-draws-cut");
  logfmt("[VIPLE-DUAL-INTER] textures needed by both eyes: %zu (report %d of 6, listing up to 24)", v.size(), g_eic.reps);
  static const char *const kHow[] = {"none", "pass", "copy", "copy-part", "clear-image", "sampled"};
  static const char *const kLoad[] = {"load", "clear", "dontcare"};
  static const char *const kClr[] = {"no", "part", "whole"};
  static const char *const kBlend[] = {"unknown", "opaque", "blend-or-mask"};
  for (size_t i = 0; i < v.size() && i < 24; i++) {
    const ImgDiag &x = *v[i].d;
    const Img &im = *v[i].im;
    const Touch &t = x.second;
    std::string why;
    auto add = [&](bool on, const char *s) {
      if (on) why += (why.empty() ? "" : ",") + std::string(s);
    };
    const int cov = t.key ? g_ei.t.cover_of(t.key) : -1;
    add(x.keep_this, "color-kept-from-other-eye");
    add(x.keep_prev, "color-kept-from-last-frame");
    add(x.dkeep_this, "depth-kept-from-other-eye");
    add(x.dkeep_prev, "depth-kept-from-last-frame");
    add(x.read_other, "sampled-by-other-eye");
    add(v[i].cause & kByEyes, "both-eye-images-read-it");
    add(v[i].cause & kByDesktop, "desktop");
    add(v[i].cause & kByCompute, "compute");
    add(v[i].cause & kByCpu, "cpu");
    add(v[i].cause & kByOpaque, "untracked-pass");
    add(v[i].cause & kByUnknown, "unknown-command");
    add(v[i].cause & kByStorage, "shader-writes-storage");
    add(v[i].cause & kByMany, "too-many-readers");
    if (why.empty()) why = "only-because-of-later-passes";
    char draw[96] = "none", cover[24] = "not-measured";
    if (!t.keeps || t.clr == Touch::ClearWhole) std::snprintf(draw, sizeof draw, "-");  // 舊內容用不到，第一筆畫什麼不重要
    else if (t.drawn) std::snprintf(draw, sizeof draw, "%u verts x%u %s", t.vtx, t.inst, kBlend[t.blend < 3 ? t.blend : 0]);
    if (cov >= 0) std::snprintf(cover, sizeof cover, "%d.%d%%", cov / 10, cov % 10);
    logfmt("[VIPLE-DUAL-INTER] tex %zu: %ux%u fmt=%d samples=%u usage=0x%x passes/frame=%.1f/%.1f/%.1f | second eye starts with %s load=%s layout=%d cleared=%s(%ux%u) first-draw=%s covers=%s cut=%s | blocked by %s", i + 1, im.w, im.h,
      (int) im.format, (unsigned) im.samples, (unsigned) im.usage, x.w[0] / d, x.w[1] / d, x.w[2] / d, kHow[t.how < 6 ? t.how : 0], t.how != Touch::Pass ? "-" : t.load < 3 ? kLoad[t.load] : "none", (int) t.layout, kClr[t.clr < 3 ? t.clr : 0],
      t.cw, t.ch, draw, cover, !t.keeps || t.clr == Touch::ClearWhole || !t.drawn ? "-" : cut_no_name(g_ei.t.cut_no_of(t.key)), why.c_str());
  }
  g_ei.t.next_window();
}

// MP-STAT 每 5 秒一次（mp_present 進來前兩層鎖都拿著，見 s1b_submit2）
void ei_stats(double df) {
  if (g_ei.on <= 0 || g_ei.dev.load(std::memory_order_relaxed) != t_dev) return;
  const double d = df > 0 ? df : 1.0;
  const auto &t = g_ei.t.stats();
  const auto s = g_ei.t.summary();
  logfmt("[VIPLE-DUAL-INTER] %s: passes/frame=%.1f left=%.1f right=%.1f draws=%.1f | known=%u left=%u right=%u both=%u unread=%u learning=%u bad=%u | both because eyes=%u desktop=%u compute=%u cpu=%u opaque=%u unknown=%u storage=%u many=%u "
         "| kept-from-other-eye=%.1f/frame wrong=%llu",
    g_ei.t.off() ? "stopped" : g_ei.on == 2 ? "split" : "probe", (t.nodes - g_ei.s.nodes) / d, (t.split_a - g_ei.s.split_a) / d, (t.split_b - g_ei.s.split_b) / d, (g_ei.n_draw - g_ei.s_draw) / d, s.keys, s.left, s.right, s.both,
    s.unread, s.learning, s.bad, s.by[0], s.by[1], s.by[2], s.by[3], s.by[4], s.by[5], s.by[6], s.by[7], (t.keep_cross - g_ei.s.keep_cross) / d, (unsigned long long) t.miss);
  if (g_ei.cut)
    logfmt("[VIPLE-DUAL-INTER] cut %s: passes trusted=%u measuring=%u never=%u | cut/frame=%.1f checked=%llu not-covered=%llu withdrawn=%llu in-flight=%zu pairs-held=%llu", g_ei.t.cutting() ? "on" : "stopped", s.cut, s.cut_learn, s.cut_never,
      (t.cuts - g_ei.s.cuts) / d, (unsigned long long) t.cut_ok, (unsigned long long) t.cut_fail, (unsigned long long) t.cut_broken, g_eiq.slots.live(), (unsigned long long) g_eiq.held);
  if (g_ei.cs_on) {
    using namespace viple_dual_inter;
    auto fail = [&](uint8_t why) { return (unsigned long long) (t.cs_fail[why] - g_ei.s.cs_fail[why]); };
    logfmt("[VIPLE-DUAL-INTER] compute nodes: %s/frame=%.1f seen/frame=%.1f | not split (this window) secondary=%llu bindless=%llu unknown=%llu buffer-write=%llu texel=%llu atomic=%llu buffer-read=%llu indirect=%llu cross-frame=%llu cpu=%llu both-eyes=%llu no-output=%llu untracked=%llu partial=%llu not-ready=%llu learning=%llu",
      g_ei.on == 1 ? "would-split" : "split", (t.cs_split - g_ei.s.cs_split) / d, (t.cs_seen - g_ei.s.cs_seen) / d, fail(kCsSecondary), fail(kCsBindless), fail(kCsUnknown), fail(kCsBufferWrite), fail(kCsTexel),
      fail(kCsAtomic), fail(kCsBufferRead), fail(kCsIndirect), fail(kCsCrossFrame), fail(kCsCpuReadback), fail(kCsBothEyes), fail(kCsNoOutput), fail(kCsUntracked), fail(kCsPartial),
      fail(kCsNotReady), fail(kCsLearning));
  }
  g_ei.s = t;
  g_ei.s_draw = g_ei.n_draw;
  if (g_ei.on == 1) ei_report_images();
}
