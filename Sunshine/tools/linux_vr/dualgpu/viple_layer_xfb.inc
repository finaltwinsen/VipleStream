// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-XFB：transform feedback（D3D11 的 stream output，Unity 的蒙皮常用）。
// 輸出的 buffer 之後兩隻眼都會拿來當頂點，所以兩張卡都要各自算一份完整的：進行中的 draw 兩張卡都畫整張
//（和管線統計 query 同一個開關 q_active）。
//   - 應用程式一定先 begin 繪圖層才 begin transform feedback，B 決定跳過那一層（左眼、旁觀鏡頭、第一幀、另一眼的前置繪圖層）時
//     還不知道裡面有它。這時 B 臨時開一層沒有附件的「代用繪圖層」，只包住 Begin～End 那一段。
//   - 代用層能不能合規看 B 的功能：開了 dynamicRenderingUnusedAttachments，空的附件可以配任何格式的 pipeline
//     （VUID-vkCmdDraw-08911／08915）；沒開時，附件數要等於 pipeline 的、而且 pipeline 的附件格式全部要是 UNDEFINED
//     （VUID 06179、08912、08913、08916）——rasterizer discard 的蒙皮 pipeline 通常就是這樣。都不符合就不做。
//   - B 只要有一次做不到，輸出就和 A 不同，而且應用程式可能之後一直拿它來畫：直接停分眼（第一張卡送兩眼），
//     並把這一幀標成不送。不留「B 的內容可能是舊的」這種狀態。
//   - 頂點側取樣的影像在 B 上是空的或舊的，輸出一樣會不同，也算做不到。逐張記在 Img::b_old：寫入只在 A 做就設，B 自己整張重畫才清。
//   - 熱路徑的 draw 只拿內層鎖，不能在那裡停分眼（要拿外層）：記在 Cb::xfb_miss，End 時處理。End 一定在同一條
//     command buffer 裡、送出之前。

constexpr uint32_t kXfbMax = 4;  // 一次最多幾個輸出 buffer／counter（NVIDIA、AMD 的上限都是 4）

struct XfbGlobal {
  std::atomic<uint64_t> n {0}, proxy {0}, lost {0}, append {0};
  uint64_t s[4] {};  // 上一個 MP-STAT 視窗的值
  std::atomic<uint32_t> logs {0};
};
XfbGlobal g_xfb;

struct XfbArr {  // buffer 陣列：handle 已換成第二張卡的，照值編進錄製佇列
  VkBuffer b[kXfbMax] {};
  VkDeviceSize o[kXfbMax] {}, s[kXfbMax] {};
};

// 這個裝置現在要不要讓第二張卡跟著做
bool xfb_live() { return g.out_local && g.dev_b && !g.split_off && !g.b_failed; }

uint64_t xfb_ctr_key(VkBuffer b, VkDeviceSize off) { return K(b) * 0x9E3779B97F4A7C15ull + off; }
// vkCmdUpdateBuffer 寫到 counter：從頭開始，下一次 Begin 不算接續
void xfb_ctr_reset(VkBuffer buf, VkDeviceSize off, VkDeviceSize sz) {
  if (g.xfb_ctrs.empty() || sz > 256) return;  // 重設 counter 一次只寫幾個位元組；大筆更新不必逐格查
  for (VkDeviceSize o = off; o < off + sz; o += 4) g.xfb_ctrs.erase(xfb_ctr_key(buf, o));
}

// 第二張卡實際開了哪些功能（建立時帶過去的功能鏈；layer 不認得的節點會被略過，所以不能假設和第一張卡一樣）
int xfb_feats() {
  if (g.xfb_feats < 0) {
    g.xfb_feats = 0;
    for (auto *n = (const VkBaseInStructure *) g.feat_head; n; n = n->pNext) {
      if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT && ((const VkPhysicalDeviceTransformFeedbackFeaturesEXT *) n)->transformFeedback) g.xfb_feats |= 1;
      if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT &&
          ((const VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT *) n)->dynamicRenderingUnusedAttachments)
        g.xfb_feats |= 2;
    }
  }
  return g.xfb_feats;
}

// 影像在 B 上的內容是不是跟得上（Img::b_old）。錄製順序當成執行順序，和 §EP-SKIP 同一個假設；陣列影像每層各屬一眼，不追蹤。
// on_b：這一層 B 有沒有照畫。沒照畫＝這次寫入 B 上沒有；照畫時整張蓋掉才算跟上（LOAD 的底是舊的，還是舊的）
void xfb_note_rp(const VkRenderingInfo *info, bool on_b) {
  auto one = [&](VkImageView view, bool load) {
    const View *v = view ? g.views.get(K(view)) : nullptr;
    auto it = v ? g.images.find(K(v->image)) : g.images.end();
    if (it == g.images.end() || it->second.layers != 1) return;
    Img &im = it->second;
    if (!on_b) im.b_old = true;
    else if (im.b_old && !load && v->mip == 0 && !info->renderArea.offset.x && !info->renderArea.offset.y && info->renderArea.extent.width >= im.w && info->renderArea.extent.height >= im.h) im.b_old = false;
  };
  auto att = [&](const VkRenderingAttachmentInfo &a) {
    const VkImageLayout l = a.imageLayout;  // 唯讀的深度（只拿來做深度測試）不是寫入
    const bool ro = a.storeOp == VK_ATTACHMENT_STORE_OP_NONE || l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
                    l == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
    if (!ro) one(a.imageView, a.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD || (info->flags & VK_RENDERING_RESUMING_BIT));
    if (a.resolveMode != VK_RESOLVE_MODE_NONE) one(a.resolveImageView, false);
  };
  for (uint32_t i = 0; info->pColorAttachments && i < info->colorAttachmentCount; i++) att(info->pColorAttachments[i]);
  // 深度與 stencil 是同一張影像：取樣的幾乎都是深度，有深度就照深度的
  if (info->pDepthAttachment && info->pDepthAttachment->imageView) att(*info->pDepthAttachment);
  else if (info->pStencilAttachment) att(*info->pStencilAttachment);
}
// copy／blit 類。B 跳過＝目的少了這次內容；來源是舊的，拷過去也是舊的。這裡不知道範圍，兩張一樣大才當成整張蓋掉
void xfb_note_xfer(VkImage src, VkImage dst, bool on_b) {
  auto id = dst ? g.images.find(K(dst)) : g.images.end();
  if (id == g.images.end() || id->second.layers != 1) return;
  Img &d = id->second;
  auto is = src ? g.images.find(K(src)) : g.images.end();
  if (!on_b || (is != g.images.end() && is->second.b_old)) d.b_old = true;
  else if (d.b_old && is != g.images.end() && is->second.w == d.w && is->second.h == d.h) d.b_old = false;
}
void xfb_note_clear(VkImage img, uint32_t n, const VkImageSubresourceRange *r) {
  auto it = g.images.find(K(img));
  for (uint32_t i = 0; it != g.images.end() && it->second.b_old && r && i < n; i++)
    if (r[i].baseMipLevel == 0 && r[i].baseArrayLayer == 0) it->second.b_old = false;
}

// 這個 set 裡頂點側看得到的影像，B 讀到的是不是和 A 不同。回原因，nullptr＝沒問題。n_rt：順便數看了幾張
const char *xfb_set_bad(SetRec &s, uint32_t *n_rt) {
  const char *why = s.vs_php && !s.vs_php->empty() ? "頂點側取樣的影像在第二張卡上是空 descriptor" : nullptr;
  set_pre_imgs(s, [&](uint64_t key) {
    if (n_rt) ++*n_rt;
    auto it = g.images.find(key);
    if (why || it == g.images.end()) return;
    const Img &im = it->second;
    if (im.vs == 1) why = "頂點側取樣的影像在第二張卡上還沒配置";
    else if (im.b_old) why = vs_aonly(im) ? "頂點側取樣左眼專用的影像，第二張卡沒有畫它" : "頂點側取樣的影像在第二張卡上是空的或舊的";
    // 並排的眼睛 RT（與同尺寸的深度）每張卡只有自己那一半、眼睛陣列只有自己那一層。多 pass 又沒認出並排時，眼睛尺寸的影像整張屬於一眼，不算
    else if (im.mvs_eye == 1 || ((g_mp.mode != 1 || g_mp.sbs) && (img_default_split(im) || !im.rects.empty()))) why = "頂點側取樣的影像兩眼分在兩張卡上";
  });
  return why;
}

// 記下代用層要用的事：位元 0～7 是用到幾個 set（255＝不知道）、位元 8 是「確定沒有任何附件格式」、位元 16～23 是 color 附件數
void xfb_note_pipe(VkPipeline p, const VkGraphicsPipelineCreateInfo &ci) {
  uint64_t sets = 255, ncol = 0;
  if (auto it = g.playout_sets.find(K(ci.layout)); it != g.playout_sets.end()) sets = std::min<uint64_t>(it->second, 255);
  VkPipelineCreateFlags2 fl = ci.flags;
  bool linked = false;
  const VkPipelineRenderingCreateInfo *r = nullptr;
  for (auto *n = (const VkBaseInStructure *) ci.pNext; n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) fl = ((const VkPipelineCreateFlags2CreateInfo *) n)->flags;  // 有這個結構時 ci.flags 無效
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) linked = true;
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) r = (const VkPipelineRenderingCreateInfo *) n;
  }
  // 附件格式只有在「完整的 pipeline、自己帶 fragment output 狀態」時才有意義。library 與由 library 連結的、用 renderPass 的：
  // 規格說忽略，欄位可以是任意值，不能讀；格式也看不到，當成有附件
  bool none = !ci.renderPass && !linked && !(fl & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR);
  if (none && r) {
    // 固定丟棄光柵化的 pipeline 不需要 fragment output 狀態：格式陣列的指標不保證有效，只看個數
    bool discard = ci.pRasterizationState && ci.pRasterizationState->rasterizerDiscardEnable;
    for (uint32_t i = 0; discard && ci.pDynamicState && i < ci.pDynamicState->dynamicStateCount; i++) discard = ci.pDynamicState->pDynamicStates[i] != VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
    ncol = r->colorAttachmentCount;
    if (discard) none = !ncol;
    for (uint32_t i = 0; none && i < r->colorAttachmentCount; i++) none = r->pColorAttachmentFormats && r->pColorAttachmentFormats[i] == VK_FORMAT_UNDEFINED;
    none = none && r->depthAttachmentFormat == VK_FORMAT_UNDEFINED && r->stencilAttachmentFormat == VK_FORMAT_UNDEFINED;
  }
  g.xfb_pipes[K(p)] = sets | (none ? 0x100u : 0u) | (std::min<uint64_t>(ncol, 255) << 16);
}

// 第二張卡做不到：停分眼。呼叫端兩層鎖都拿著
void xfb_lost(Cb *c, const char *why) {
  g_xfb.lost++;
  vs_taint_xfb(c);  // 這一幀的右眼已經有一部分只送給 B：整幀不送
  logfmt("[VIPLE-DUAL-XFB] lost: %s (skip_rp=%d b_rp=%d proxy=%d mp_side=%d %ux%u)", why, c->skip_rp, c->b_rp ? 1 : 0, c->xfb_rp ? 1 : 0, (int) c->mp_side, c->render_w, c->render_h);
  split_disable("vkCmdBeginTransformFeedbackEXT");  // 回報給 server 的欄位很短，細節看上面那一行
}

// 開代用繪圖層。回 nullptr＝開好了（或可以開，do_it=false）；否則是做不到的原因
const char *xfb_proxy(Cb *c, bool do_it) {
  // 傳統 render pass 的 pipeline 綁著 renderPass，不能用在 dynamic rendering 裡
  if (!c->inside_rp) return "第二張卡跳過的是傳統 render pass";
  if (c->rp_flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT | VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT)) return "分段或次級 command buffer 的繪圖層開不了代用層";
  if (!g.B.cmd_begin_rendering || !g.B.cmd_end_rendering) return "第二張卡沒有 vkCmdBeginRendering";
  uint32_t ncol = c->rp_ncol_all;
  if (!(xfb_feats() & 2)) {
    auto it = g.xfb_pipes.find(K(c->cur_pipe));
    if (it == g.xfb_pipes.end() || !(it->second & 0x100)) return "沒有 dynamicRenderingUnusedAttachments，而 pipeline 有附件格式";
    ncol = (uint32_t) (it->second >> 16) & 255;
  }
  if (ncol > 8) return "color 附件超過 8 個";
  if (!do_it) return nullptr;
  VkRenderingAttachmentInfo none[8];
  for (auto &a : none) {
    a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  }
  VkRenderingInfo ri {VK_STRUCTURE_TYPE_RENDERING_INFO};
  ri.renderArea = c->rp_area;
  ri.layerCount = c->rp_layers;         // 照應用程式那一層：geometry shader 可能寫 gl_Layer
  ri.viewMask = c->rp_view_mask;        // 要等於 pipeline 的（VUID-vkCmdDraw-viewMask-06178）；不是 0 的在呼叫端已經擋掉
  ri.colorAttachmentCount = ncol;
  ri.pColorAttachments = ncol ? none : nullptr;
  g.B.cmd_begin_rendering(c->b, &ri);
  c->xfb_skip = c->skip_rp;
  c->skip_rp = 0;
  c->b_rp = true;
  return nullptr;
}

bool xfb_tr(uint32_t n, const VkBuffer *bufs, const VkDeviceSize *offs, XfbArr &a) {
  if (n > kXfbMax) return false;
  for (uint32_t i = 0; bufs && i < n; i++) {
    a.o[i] = offs ? offs[i] : 0;
    if (!bufs[i]) continue;
    a.b[i] = tr_u(g.buffers, bufs[i], "transform feedback counter");
    if (!a.b[i]) return false;
  }
  return true;
}

VKAPI_ATTR void VKAPI_CALL CmdBindXfb(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *bufs, const VkDeviceSize *offs, const VkDeviceSize *sizes) {
  std::lock_guard lk(g.mu);
  hit("vkCmdBindTransformFeedbackBuffersEXT");
  auto f = fn2<PFN_vkCmdBindTransformFeedbackBuffersEXT>(16, "vkCmdBindTransformFeedbackBuffersEXT");
  if (Cb *c = cb_of(cb)) {
    const bool live = xfb_live() && c->b_recording;
    const bool fits = first + n <= kXfbMax;
    XfbArr a;
    bool ok = live && f.b && fits;
    for (uint32_t i = 0; fits && i < n; i++) {
      c->xfb_bufs[first + i] = {bufs[i], offs[i], sizes ? sizes[i] : VK_WHOLE_SIZE};
      a.o[i] = offs[i];
      a.s[i] = sizes ? sizes[i] : VK_WHOLE_SIZE;
      if (ok && !(a.b[i] = tr_u(g.buffers, bufs[i], "vkCmdBindTransformFeedbackBuffersEXT"))) ok = false;
    }
    if (ok) {
      bq_put([f = f.b, b = c->b, first, n, a] { f(b, first, n, a.b, a.o, a.s); });
      c->xfb_bad &= (uint8_t) ~(((1u << n) - 1) << first);
    } else c->xfb_bad |= fits ? (uint8_t) (((1u << n) - 1) << first) : (uint8_t) 0x80;  // 綁了不一定會用：Begin 時才算漏掉
  }
  if (!g.out_local) split_disable("vkCmdBindTransformFeedbackBuffersEXT");
  if (f.a) f.a(cb, first, n, bufs, offs, sizes);
}

VKAPI_ATTR void VKAPI_CALL CmdBeginXfb(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *ctrs, const VkDeviceSize *offs) {
  std::lock_guard lk(g.mu);
  hit("vkCmdBeginTransformFeedbackEXT");
  auto f = fn2<PFN_vkCmdBeginTransformFeedbackEXT>(17, "vkCmdBeginTransformFeedbackEXT");
  Cb *c = cb_of(cb);
  if (!g.out_local) split_disable("vkCmdBeginTransformFeedbackEXT");
  if (c) {
    c->xfb_on = true;
    c->xfb_miss = nullptr;
    c->q_active++;  // 之後的 draw 兩張卡都畫整張
    const bool live = xfb_live();
    const char *why = nullptr;
    const int skip0 = c->skip_rp;
    if (live) {
      auto fe = fn2<PFN_vkCmdEndTransformFeedbackEXT>(18, "vkCmdEndTransformFeedbackEXT");
      if (c->is_secondary) why = "在次級 command buffer 裡";
      else if (!c->b_recording) why = "第二張卡沒有在錄這條 command buffer";
      else if (!c->b_ok) why = "第二張卡的狀態不完整";
      else if (!f.b || !fe.b || !(xfb_feats() & 1)) why = "第二張卡沒有 transform feedback";
      else if (c->xfb_bad) why = "輸出 buffer 在第二張卡沒有綁好";
      else if (n > kXfbMax) why = "counter 太多";
      // 一次畫兩眼的 multiview 繪圖層裡本來就不可以有 transform feedback（VUID-vkCmdBeginTransformFeedbackEXT-None-02373）
      else if (c->inside_rp && c->rp_view_mask) why = "在 multiview 的繪圖層裡";
      else if (skip0 > 0) why = xfb_proxy(c, false);
      else if (!c->b_rp) why = "第二張卡不在 render pass 裡";
    }
    if (live && !why) {
      c->xfb_rp = skip0 > 0;  // 下面編綁定之前就要知道：代用層用不到的影像放空 descriptor，不在這裡配置
      auto it = g.xfb_pipes.find(K(c->cur_pipe));
      c->xfb_sets = it == g.xfb_pipes.end() ? 255 : (uint8_t) it->second;
    }
    // transform feedback 進行中不可以再綁 pipeline（VUID-vkCmdBindPipeline-None-02323），而這裡的綁定是延後到 draw 才送的：
    // 先換回原本的 pipeline（不是單眼版）、再把兩張卡欠的全部送完
    if (g.out_local && g_mvs.split > 0 && (c->mvs_split || c->mvs_tgt || c->mvs_bound)) {
      static std::atomic<int> nl {0};
      if (c->mvs_split && nl++ < 4) logf("[VIPLE-DUAL-XFB] begin inside a single-pass stereo render pass: both GPUs draw both eyes while it is active");
      mvs_draw_state(c);
    }
    bind_flush(c, true, live && !why);
    XfbArr a;
    uint32_t nrt = 0;
    if (live && !why) {
      // 前面的 draw 已經編給 B、這裡沒有重綁的 set 也要看（之後重綁的在 bind_emit 看）
      for (uint32_t i = 0; i < 8 && i < c->xfb_sets; i++)
        if (const char *w = c->gsets[i] ? xfb_set_bad(*set_rec(c->gsets[i]), &nrt) : nullptr; w && !c->xfb_miss) c->xfb_miss = w;
      if (!c->b_ok) why = "pipeline 或 descriptor 在第二張卡沒有對應";
      else if (c->xfb_miss) why = c->xfb_miss;
      else if (!xfb_tr(n, ctrs, offs, a)) why = "counter buffer 在第二張卡沒有對應";
    }
    if (live && !why) {
      if (skip0 > 0) xfb_proxy(c, true);
      bq_put([f = f.b, b = c->b, first, n, a, has = ctrs != nullptr] { f(b, first, n, has ? a.b : nullptr, has ? a.o : nullptr); });
      c->xfb_b = true;
      g_xfb.n++;
      if (skip0 > 0) g_xfb.proxy++;
      uint32_t nctr = 0, napp = 0;
      for (uint32_t i = 0; ctrs && i < n; i++)
        if (ctrs[i]) nctr++, napp += (uint32_t) g.xfb_ctrs.count(xfb_ctr_key(ctrs[i], a.o[i]));
      if (napp) g_xfb.append++;
      if (g_xfb.logs.load(std::memory_order_relaxed) < 12 && g_xfb.logs++ < 12)
        logfmt("[VIPLE-DUAL-XFB] begin skip_rp=%d mp_side=%d mp_tag=%d rp_eye=%d w=%u h=%u mode=%s counters=%u append=%u pre_rt=%u unused_attachments=%d", skip0, (int) c->mp_side, (int) c->mp_tag, c->rp_eye ? 1 : 0,
          c->render_w, c->render_h, skip0 > 0 ? "proxy" : "direct", nctr, napp, nrt, xfb_feats() & 2 ? 1 : 0);
    } else if (live) {
      xfb_lost(c, why);
      c->xfb_rp = false;
    }
  }
  if (f.a) f.a(cb, first, n, ctrs, offs);
}

VKAPI_ATTR void VKAPI_CALL CmdEndXfb(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *ctrs, const VkDeviceSize *offs) {
  std::lock_guard lk(g.mu);
  hit("vkCmdEndTransformFeedbackEXT");
  auto f = fn2<PFN_vkCmdEndTransformFeedbackEXT>(18, "vkCmdEndTransformFeedbackEXT");
  Cb *c = cb_of(cb);
  if (c && c->xfb_on) {
    if (c->xfb_b) {  // 只看 B 有沒有 begin：中途停了分眼，B 那條 command buffer 還是要收尾成合法的
      XfbArr a;
      const bool ok = xfb_tr(n, ctrs, offs, a);
      const uint32_t nb = ok ? n : 0;
      if (!ok) c->xfb_miss = "End 的 counter buffer 在第二張卡沒有對應";
      else if (!c->b_ok && !c->xfb_miss) c->xfb_miss = "進行中第二張卡的狀態變成不完整";
      bq_put([f = f.b, b = c->b, first = nb ? first : 0, nb, a, has = nb && ctrs] { f(b, first, nb, has ? a.b : nullptr, has ? a.o : nullptr); });
      if (c->xfb_rp) {
        g.B.cmd_end_rendering(c->b);
        c->skip_rp = c->xfb_skip;
        c->b_rp = false;
      }
    }
    if (c->xfb_b && c->xfb_miss && xfb_live()) xfb_lost(c, c->xfb_miss);
    c->xfb_b = c->xfb_rp = c->xfb_on = false;
    c->xfb_miss = nullptr;
    if (c->q_active > 0) c->q_active--;
  }
  // GPU 寫了輸出 buffer，也在這裡寫 counter：兩張卡各有一份（主機要讀時才知道要讀回）
  if (c)
    for (auto &x : c->xfb_bufs) s1b_add(cb, x.buf, x.off, x.size, OWN_BOTH);
  if (g.xfb_ctrs.size() > 65536) g.xfb_ctrs.clear();  // 只給統計用
  for (uint32_t i = 0; ctrs && i < n; i++) {
    if (!ctrs[i]) continue;
    const VkDeviceSize o = offs ? offs[i] : 0;
    s1b_add(cb, ctrs[i], o, 4, OWN_BOTH);
    g.xfb_ctrs.insert(xfb_ctr_key(ctrs[i], o));
  }
  if (f.a) f.a(cb, first, n, ctrs, offs);
}

// 有編號的 query（transform feedback 的寫入數）：只在第一張卡算，期間的 draw 兩張卡都畫整張，第一張卡的數字就是完整的
VKAPI_ATTR void VKAPI_CALL BeginQueryIdx(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, VkQueryControlFlags fl, uint32_t idx) {
  std::lock_guard lk(g.mu);
  hit("vkCmdBeginQueryIndexedEXT");
  if (!g.out_local) split_disable("vkCmdBeginQueryIndexedEXT");
  if (Cb *c = cb_of(cb)) c->q_active++;
  auto f = fn2<PFN_vkCmdBeginQueryIndexedEXT>(19, "vkCmdBeginQueryIndexedEXT");
  if (f.a) f.a(cb, qp, q, fl, idx);
}
VKAPI_ATTR void VKAPI_CALL EndQueryIdx(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, uint32_t idx) {
  std::lock_guard lk(g.mu);
  hit("vkCmdEndQueryIndexedEXT");
  if (Cb *c = cb_of(cb); c && c->q_active > 0) c->q_active--;
  auto f = fn2<PFN_vkCmdEndQueryIndexedEXT>(20, "vkCmdEndQueryIndexedEXT");
  if (f.a) f.a(cb, qp, q, idx);
}

// 跟著 MP-STAT（每 5 秒）；沒用過 transform feedback 的遊戲不印
void xfb_stats(double df) {
  const uint64_t v[4] = {g_xfb.n.load(), g_xfb.proxy.load(), g_xfb.lost.load(), g_xfb.append.load()};
  if (!v[0] && !v[2]) return;
  const double d = df > 0 ? df : 1.0;
  logfmt("[VIPLE-DUAL-XFB] per frame: begins=%.1f proxy=%.1f append=%.1f | total begins=%llu lost=%llu", (v[0] - g_xfb.s[0]) / d, (v[1] - g_xfb.s[1]) / d, (v[3] - g_xfb.s[3]) / d, (unsigned long long) v[0],
    (unsigned long long) v[2]);
  for (int i = 0; i < 4; i++) g_xfb.s[i] = v[i];
}
