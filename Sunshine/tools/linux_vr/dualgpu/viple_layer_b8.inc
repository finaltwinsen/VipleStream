// SPDX-License-Identifier: GPL-3.0-only
// 第五輪：同一條 command buffer 裡取樣「這幀已經分眼畫過」的 color 時，
// 先把錄到一半的命令送出、等 GPU B、把右半貼回 GPU A，再只在 A 接著畫。
// 後處理若拆成左右各做一半，B 沒有左半來源，之後的貼回又會蓋掉 A 上正確的右半。
// 所以貼回之後這張標成 a_complete，取樣它的全畫面 pass 只在 A 做，提交結尾不再貼。
// swapchain 的影像應用程式碰不到：GetImages 回代理，Present 前 blit 回真的。

void note_img_layout(VkImage img, VkImageLayout layout) {
  if (!img) return;
  if (layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) return;
  it->second.layout = layout;
}

void compact_dirty() {
  if (g.dirty_ids.size() < 256) return;
  std::vector<uint64_t> keep;
  keep.reserve(g.dirty_ids.size());
  for (uint64_t id : g.dirty_ids) {
    auto it = g.images.find(id);
    if (it != g.images.end() && it->second.dirty) keep.push_back(id);
  }
  g.dirty_ids.swap(keep);
}

void mark_dirty_img(VkImage img) {
  if (!img) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) return;
  it->second.a_complete = false;
  if (!it->second.dirty) {
    it->second.dirty = true;
    g.dirty_ids.push_back(K(img));
    compact_dirty();
  }
}

void mark_complete_img(VkImage img) {
  if (!img) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) return;
  it->second.dirty = false;
  it->second.a_complete = true;
}

void note_clear_img(VkImage img) {
  if (!img) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) return;
  it->second.dirty = false;
  it->second.a_complete = false;
}

bool bound_samples(const Cb *c, bool want_dirty, bool want_complete) {
  if (!c || !c->has_sets) return false;
  for (uint32_t i = 0; i < c->nsets; i++) {
    bool r = false;
    set_each_img(c->cur_sets[i], [&](bool, const ImgSub &x) {
      auto im = g.images.find(x.img);
      if (im != g.images.end()) r = r || (want_dirty && im->second.dirty) || (want_complete && im->second.a_complete);
    });
    if (r) return true;
  }
  return false;
}

bool image_is_dirty(VkImage img) {
  if (!img) return false;
  auto it = g.images.find(K(img));
  return it != g.images.end() && it->second.dirty;
}

void replay_after_cut(VkCommandBuffer app, Cb *c, bool was_rp, uint32_t draws) {
  if (was_rp) {
    VkRenderingAttachmentInfo cols[4] {};
    uint32_t ncol = c->rp_ncol > 4 ? 4 : c->rp_ncol;
    for (uint32_t i = 0; i < ncol; i++) {
      cols[i] = c->rp_col[i];
      cols[i].pNext = nullptr;
      if (draws > 0) cols[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    }
    VkRenderingAttachmentInfo depth = c->rp_depth;
    VkRenderingAttachmentInfo stencil = c->rp_stencil;
    depth.pNext = nullptr;
    stencil.pNext = nullptr;
    if (draws > 0) {
      if (c->rp_has_depth) depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      if (c->rp_has_stencil) stencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    }
    VkRenderingInfo ri {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.flags = c->rp_flags;
    ri.renderArea = c->rp_area;
    ri.layerCount = c->rp_layers ? c->rp_layers : 1;
    ri.viewMask = c->rp_view_mask;
    ri.colorAttachmentCount = ncol;
    ri.pColorAttachments = ncol ? cols : nullptr;
    ri.pDepthAttachment = c->rp_has_depth ? &depth : nullptr;
    ri.pStencilAttachment = c->rp_has_stencil ? &stencil : nullptr;
    CmdBeginRendering(app, &ri);
  }
  if (c->has_pipe && c->cur_pipe) CmdBindPipe(app, c->cur_pipe_bp, c->cur_pipe);
  if (c->has_sets && c->nsets) {
    if (c->sets2) {
      VkBindDescriptorSetsInfo inf {VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO};
      inf.stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS;
      inf.layout = c->set_layout;
      inf.firstSet = c->set_first;
      inf.descriptorSetCount = c->nsets;
      inf.pDescriptorSets = c->cur_sets;
      inf.dynamicOffsetCount = c->ndyn;
      inf.pDynamicOffsets = c->ndyn ? c->cur_dyn : nullptr;
      CmdBindSets2(app, &inf);
    } else {
      CmdBindSets(app, c->set_bp, c->set_layout, c->set_first, c->nsets, c->cur_sets, c->ndyn, c->ndyn ? c->cur_dyn : nullptr);
    }
  }
  if (c->has_push && c->push_sz && c->push_off + c->push_sz <= sizeof c->push_bytes)
    CmdPush(app, c->push_layout, c->push_stages, c->push_off, c->push_sz, c->push_bytes);
  if (c->has_vb && c->vb_n) CmdBindVB(app, c->vb_first, c->vb_n, c->vb_buf, c->vb_off);
  if (c->has_ib) CmdBindIB(app, c->ib_buf, c->ib_off, c->ib_type);
  if (c->nvp) {
    if (g.A.cmd_vp_count) CmdVPCount(app, c->nvp, c->vps);
    if (g.A.cmd_vp) CmdVP(app, 0, c->nvp, c->vps);
  }
  if (c->nsc) {
    if (g.A.cmd_sc_count) CmdScissorCount(app, c->nsc, c->scissors);
    if (g.A.cmd_scissor) CmdScissor(app, 0, c->nsc, c->scissors);
  }
  if (c->has_cull) CmdCull(app, c->cull);
  if (c->has_front) CmdFront(app, c->front);
  if (c->has_topo) CmdTopo(app, c->topo);
  if (c->has_dtest) CmdDepthTest(app, c->dtest);
  if (c->has_dwrite) CmdDepthWrite(app, c->dwrite);
  if (c->has_dcmp) CmdDepthCmp(app, c->dcmp);
  if (c->has_rast) CmdRastDiscard(app, c->rast_discard);
  if (c->has_restart) CmdRestart(app, c->restart);
  if (c->has_dbias_en) CmdDepthBiasEn(app, c->dbias_en);
  if (c->has_stencil) CmdStencilTest(app, c->stencil_en);
  if (c->has_stencil_op) CmdStencilOpFn(app, c->stencil_face, c->stencil_fail, c->stencil_pass, c->stencil_dfail, c->stencil_cmp);
  if (c->has_blend_c) CmdBlendConst(app, c->blend_c);
  if (c->has_dbias) CmdDepthBiasFn(app, c->dbias_cf, c->dbias_cl, c->dbias_sl);
  if (c->has_blend_en && c->blend_en_n) CmdBlendEn(app, c->blend_en_first, c->blend_en_n, c->blend_en);
  if (c->has_blend_eq && c->blend_eq_n) CmdBlendEq(app, c->blend_eq_first, c->blend_eq_n, c->blend_eq);
  if (c->has_wmask && c->wmask_n) CmdWriteMask(app, c->wmask_first, c->wmask_n, c->wmask);
}

VkResult submit_one_cb(bool on_b, VkQueue queue, VkCommandBuffer cb, VkFence fen) {
  if (on_b) upload_wait_all();  // §UPLOAD-PAR：B 的提交之前等上傳拷貝做完
  Disp &d = own_disp(on_b);
  if (d.queue_submit2) {
    VkCommandBufferSubmitInfo cbi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cb;
    VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    return d.queue_submit2(queue, 1, &si, fen);
  }
  if (!d.queue_submit) return VK_ERROR_EXTENSION_NOT_PRESENT;
  VkSubmitInfo si1 {VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si1.commandBufferCount = 1;
  si1.pCommandBuffers = &cb;
  return d.queue_submit(queue, 1, &si1, fen);
}

void split_prepare_read(std::unique_lock<DevMu> &lk, Cb *c, VkCommandBuffer app, VkImage extra) {
  if (g.out_local || g.splitting || !g.split_viewport || !c || !app) return;
  B8eTrace _t8e(16, "split_prepare_read");
  if (!image_is_dirty(extra) && !bound_samples(c, true, false)) return;
  resolve_b_entrypoints();
  if (!g.queue_a || !split_ensure_pool(false)) {
    logf("中途切斷失敗：沒有 GPU A 的 queue 或 fence，這筆照常錄");
    return;
  }
  g.splitting = true;
  struct Guard {
    ~Guard() { g.splitting = false; }
  } guard;

  bool was_rp = c->inside_rp;
  bool had_b = c->b_recording;
  int slot = c->cur;
  uint32_t draws = c->rp_draws;
  VkCommandBuffer bcb = c->b;

  if (was_rp) {
    if (c->b_recording && g.B.cmd_end_rendering) {
      if (c->b_rp) g.B.cmd_end_rendering(c->b);
      else if (c->skip_rp > 0) c->skip_rp--;
    }
    if (g.A.cmd_end_rendering) g.A.cmd_end_rendering(app);
    c->inside_rp = false;
    c->b_rp = false;
  }
  if (rptime_cfg()) rptime_end_cb(c);
  std::vector<std::shared_ptr<RpRec>> cut_rpa, cut_rpb;
  if (rptime_cfg()) {
    rptime_collect_cb(c, 0, cut_rpa);
    if (had_b) rptime_collect_cb(c, 1, cut_rpb);
  }
  if (had_b && c->b_recording && g.B.end_cb && bcb) {
    g.B.end_cb(bcb);
    c->b_recording = false;
    if (slot >= 0 && slot < c->ring_n && c->ring_st[slot] == 1) c->ring_st[slot] = 2;
  }
  if (!g.A.end_cb || g.A.end_cb(app) != VK_SUCCESS) {
    logf("中途切斷：結束應用程式 command buffer 失敗");
    if (extra) {
      auto it = g.images.find(K(extra));
      if (it != g.images.end()) it->second.dirty = false;
    }
    return;
  }

  copy_all_host();
  VkFence fa = g.split_fence_a;
  VkDevice da = devA();
  if (g.A.reset_fences) g.A.reset_fences(da, 1, &fa);
  // 應用的 CB 可能來自 transfer family，不能用 graphics queue 送。
  VkQueue qa = a_queue_for_fam(c->pool_fam, g.queue_a);
  VkResult ra = submit_one_cb(false, qa, app, fa);
  bool a_ok = ra == VK_SUCCESS;
  if (!a_ok) {
    logfmt("中途切斷：GPU A 提交失敗 %d，仍把 command buffer 接著錄", (int) ra);
    had_b = false;
  } else g.submits_a++;

  VkFence fb = VK_NULL_HANDLE;
  bool did_b = false;
  VkQueue qb_fam = b_queue_for_fam(c->pool_fam, 0);
  if (a_ok && had_b && bcb && slot >= 0 && qb_fam && split_ensure_pool(true) && (g.B.queue_submit2 || g.B.queue_submit)) {
    fb = g.split_fence_b;
    VkDevice db = g.dev_b;
    if (g.B.reset_fences) g.B.reset_fences(db, 1, &fb);
    VkQueue qb = qb_fam;
    VkResult rb = submit_one_cb(true, qb, bcb, fb);
    if (rb != VK_SUCCESS) {
      logfmt("中途切斷：GPU B 提交失敗 %d", (int) rb);
      fb = VK_NULL_HANDLE;
    } else {
      did_b = true;
      g.submits_b++;
      if (slot < c->ring_n) c->ring_st[slot] = 4;
    }
  }

  uint64_t t0 = now_ns();
  VkResult wr = VK_SUCCESS;
  if (a_ok) {
    wr = g.A.wait_fences ? g.A.wait_fences(da, 1, &fa, VK_TRUE, split_wait_ns()) : VK_ERROR_DEVICE_LOST;
    if (wr == VK_SUCCESS && did_b && fb && g.B.wait_fences) wr = g.B.wait_fences(g.dev_b, 1, &fb, VK_TRUE, split_wait_ns());
  }
  uint64_t dt = now_ns() - t0;
  if (slot >= 0 && slot < c->ring_n) c->ring_st[slot] = 0;
  if (rptime_cfg()) {
    if (a_ok && wr == VK_SUCCESS && !cut_rpa.empty()) rptime_enqueue_done(0, g.present_calls + 1, cut_rpa);
    if (did_b && wr == VK_SUCCESS && !cut_rpb.empty()) rptime_enqueue_done(1, g.present_calls + 1, cut_rpb);
    rptime_poll(false);
  }
  if (wr != VK_SUCCESS || dt > 1000000000ull) logfmt("中途切斷等待結果 %d，耗時 %.1f ms", (int) wr, (double) dt / 1e6);
  if (wr != VK_SUCCESS) {
    logf("中途切斷等待失敗，仍嘗試把 command buffer 接著錄");
  }

  std::vector<uint64_t> ids = g.dirty_ids;
  if (g.split_mid == 0) {
    int lay = -1;
    auto eit = extra ? g.images.find(K(extra)) : g.images.end();
    if (extra && eit != g.images.end()) lay = (int) eit->second.layout;
    logfmt("切斷前 inside_rp=%d draws=%u extra_layout=%d dirty=%zu", was_rp ? 1 : 0, draws, lay, ids.size());
  }
  for (uint64_t id : ids) {
    auto it = g.images.find(id);
    if (it == g.images.end() || !it->second.dirty) continue;
    VkImage img = as_h<VkImage>(id);
    VkImageLayout layout = it->second.layout;
    if (layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
      layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (!composite_right(lk, qa, img, layout)) {
      miss("中途貼回");
      it = g.images.find(id);
      if (it != g.images.end()) it->second.dirty = false;
    }
  }
  c->split_need = false;
  g.split_mid++;
  if (g.split_mid <= 4) {
    int lay = -1;
    auto eit = extra ? g.images.find(K(extra)) : g.images.end();
    if (extra && eit != g.images.end()) lay = (int) eit->second.layout;
    logfmt("同 CB 取樣已畫過的 color，切斷提交（第 %llu 次）inside_rp=%d draws=%u layout=%d dirty=%d",
      (unsigned long long) g.split_mid, was_rp ? 1 : 0, draws, lay, (extra && eit != g.images.end() && eit->second.dirty) ? 1 : 0);
  }

  if (g.A.reset_cb) {
    VkResult rr = g.A.reset_cb(app, 0);
    if (rr != VK_SUCCESS) logfmt("中途切斷：重置 command buffer 失敗 %d", (int) rr);
  }
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = c->begin_flags;
  if (!g.A.begin_cb || g.A.begin_cb(app, &bi) != VK_SUCCESS) {
    logf("中途切斷：重新 begin 應用程式 command buffer 失敗");
    return;
  }
  c->b = VK_NULL_HANDLE;
  c->cur = -1;
  c->b_recording = false;
  if (g.B.begin_cb && c->ring_n > 0) {
    int ns = pick_shadow(c);
    if (ns < 0) {
      miss("中途切斷.slot");
      logf("中途切斷：GPU B 沒有可重用的影子 command buffer");
    } else {
      if (!c->ring_fresh[ns] && g.B.reset_cb) g.B.reset_cb(c->ring[ns], 0);
      if (g.B.begin_cb(c->ring[ns], &bi) == VK_SUCCESS) {
        c->ring_fresh[ns] = 0;
        c->ring_st[ns] = 1;
        c->cur = ns;
        c->b = c->ring[ns];
        c->b_recording = true;
      } else {
        logf("中途切斷：GPU B 重新 begin 失敗，右半這段不會鏡像");
      }
    }
  }
  replay_after_cut(app, c, was_rp, draws);
}

void note_present_interval() {
  uint64_t t = now_ns();
  if (g.last_present_ns != 0) {
    // 12-05：只留最近 1024～2048 筆（keep_recent；12-23 起其他每幀統計也一樣）。原本整場的樣本都留著，下面每 60 個 Present 把整個陣列複製、排序三次（在 g.mu 裡），
    // 72 Hz 開 12 分鐘後這一步要 9 ms、之後每分鐘再多 0.9 ms：別的執行緒的呼叫跟著等，變成每 60 幀掉一幀而且越來越長。
    // n 仍然印累計的 Present 數；avg／p50／p95／p99 變成最近這一段的值。
    static uint64_t present_total = 0;
    keep_recent(g.present_ms, (double) (t - g.last_present_ns) / 1e6);
    if (++present_total % 60 == 0) {
      char b[512];
      snprintf(b, sizeof b, "present_ms n=%zu avg=%.3f p50=%.3f p95=%.3f p99=%.3f mid_cut=%llu a_only=%llu present_blit=%llu composite=%llu",
        (size_t) present_total, avg_of(g.present_ms), pct_of(g.present_ms, 0.5), pct_of(g.present_ms, 0.95), pct_of(g.present_ms, 0.99),
        (unsigned long long) g.split_mid, (unsigned long long) g.split_aonly, (unsigned long long) g.present_blit_n, (unsigned long long) g.split_composite);
      logf(b);
      std::string path = stats_path();
      if (!path.empty()) log_push(1, path + ".present", std::string(b) + "\n");
    }
  }
  g.last_present_ns = t;
}

void ensure_swap_dispatch() {
  if (!g.next_gdpa || !devA()) return;
  auto grab = [&](auto &slot, const char *name) {
    if (slot) return;
    using Fn = std::decay_t<decltype(slot)>;
    slot = (Fn) g.next_gdpa(devA(), name);
  };
  grab(g.A.create_swap, "vkCreateSwapchainKHR");
  grab(g.A.destroy_swap, "vkDestroySwapchainKHR");
  grab(g.A.get_swap_imgs, "vkGetSwapchainImagesKHR");
  grab(g.A.present, "vkQueuePresentKHR");
  grab(g.A.release_swap, "vkReleaseSwapchainImagesEXT");
  grab(g.A.acquire_next, "vkAcquireNextImageKHR");
  grab(g.A.acquire_next2, "vkAcquireNextImage2KHR");
  grab(g.A.wait_present, "vkWaitForPresentKHR");
  grab(g.A.wait_present2, "vkWaitForPresent2KHR");
  grab(g.A.create_fence, "vkCreateFence");
  grab(g.A.destroy_fence, "vkDestroyFence");
  grab(g.A.reset_fences, "vkResetFences");
  grab(g.A.wait_fences, "vkWaitForFences");
  grab(g.A.fence_status, "vkGetFenceStatus");
  grab(g.A.queue_submit, "vkQueueSubmit");
  if (!g.A.queue_submit2) {
    grab(g.A.queue_submit2, "vkQueueSubmit2");
    if (!g.A.queue_submit2) grab(g.A.queue_submit2, "vkQueueSubmit2KHR");
  }
  grab(g.A.create_sem, "vkCreateSemaphore");
  grab(g.A.destroy_sem, "vkDestroySemaphore");
  grab(g.A.cmd_dispatch, "vkCmdDispatch");
  grab(g.A.cmd_copy_img, "vkCmdCopyImage");
  if (g.dev_b && g.B.gdpa && !g.bq_on && !g.B.cmd_dispatch) g.B.cmd_dispatch = (PFN_vkCmdDispatch) g.B.gdpa(g.dev_b, "vkCmdDispatch");
}

bool alloc_dev_image(bool on_b, VkImage img, VkDeviceMemory *mem) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  const VkPhysicalDeviceMemoryProperties &mp = on_b ? g.mem_b : g.mem_a;
  if (!d.img_req || !d.alloc_mem || !d.bind_img || !dev || !img) return false;
  VkMemoryRequirements req {};
  d.img_req(dev, img, &req);
  uint32_t ty = pick_type(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (ty == UINT32_MAX) return false;
  VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  ded.image = img;
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.pNext = &ded;
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ty;
  VkDeviceMemory mm = VK_NULL_HANDLE;
  if (d.alloc_mem(dev, &ai, nullptr, &mm) != VK_SUCCESS) {
    ai.pNext = nullptr;
    if (d.alloc_mem(dev, &ai, nullptr, &mm) != VK_SUCCESS) return false;
  }
  if (d.bind_img(dev, img, mm, 0) != VK_SUCCESS) {
    if (d.free_mem) d.free_mem(dev, mm, nullptr);
    return false;
  }
  *mem = mm;
  return true;
}

bool make_proxy_image(bool on_b, const State::SwapInf &s, VkImageUsageFlags usage, VkImage *img, VkDeviceMemory *mem) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  // 12-16：失敗時印出原因（之前只有一行「代理影像建立失敗」，查不出是哪一步；呼叫端會換 usage 再試一次，所以寫「這一次嘗試」）。
  // 整個行程最多 24 行，swapchain 反覆重建不洗版
  static std::atomic<uint32_t> fail_logs {0};
  auto why = [&](const char *step, int vr) {
    if (fail_logs.fetch_add(1, std::memory_order_relaxed) >= 24) return;
    // memtypes：這張卡的記憶體類型數。第一張卡的 mem_a 要到第二張卡建好才填，直通的裝置上是 0（找不到記憶體類型）
    logfmt("代理影像這一次嘗試沒成（裝置 #%d 第 %d 張卡）：%s VkResult=%d fmt=%d usage=0x%x layers=%u %ux%u（dispatch=%d dev=%d memtypes=%u）", g.devno, on_b ? 2 : 1, step, vr,
      (int) s.format, (unsigned) usage, (unsigned) (s.layers ? s.layers : 1), s.w, s.h, d.create_image ? 1 : 0, dev ? 1 : 0, (unsigned) (on_b ? g.mem_b : g.mem_a).memoryTypeCount);
  };
  if (!d.create_image || !dev || !s.w || !s.h) {
    why("dispatch 表沒載入、沒有裝置或尺寸是 0", 0);
    return false;
  }
  VkImageCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = s.format;
  ci.extent = {s.w, s.h, 1};
  ci.mipLevels = 1;
  ci.arrayLayers = s.layers ? s.layers : 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImageFormatListCreateInfo fl {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
  if (s.mut) {  // 真的 swapchain 影像帶這兩個旗標時，應用程式會對它建不同格式的 view，代理也要能建
    ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    fl.viewFormatCount = (uint32_t) s.mut_fmts.size();
    fl.pViewFormats = s.mut_fmts.data();
    if (!s.mut_fmts.empty()) ci.pNext = &fl;
  }
  VkImage im = VK_NULL_HANDLE;
  const VkResult cr = d.create_image(dev, &ci, nullptr, &im);
  if (cr != VK_SUCCESS) {
    why("vkCreateImage", (int) cr);
    return false;
  }
  if (!alloc_dev_image(on_b, im, mem)) {
    // alloc_dev_image 沒有回傳 VkResult：dispatch 缺、找不到記憶體類型（mem_a／mem_b 要第二張卡建好才填）、配置或綁定失敗
    why("配置或綁定記憶體（alloc_dev_image）", 0);
    if (d.destroy_image) d.destroy_image(dev, im, nullptr);
    return false;
  }
  *img = im;
  return true;
}

void destroy_tracked_image(VkImage img) {
  if (!img) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) {
    if (g.A.destroy_image) g.A.destroy_image(devA(), img, nullptr);
    return;
  }
  if (it->second.b && g.B.destroy_image) g.B.destroy_image(g.dev_b, it->second.b, nullptr);
  if (it->second.mem_b && g.B.free_mem) g.B.free_mem(g.dev_b, it->second.mem_b, nullptr);
  if (g.A.destroy_image) g.A.destroy_image(devA(), img, nullptr);
  if (it->second.mem_a && g.A.free_mem) g.A.free_mem(devA(), it->second.mem_a, nullptr);
  g.images.erase(it);
}

void free_swap_proxies(State::SwapInf &s) {
  for (VkImage img : s.proxy) destroy_tracked_image(img);
  s.proxy.clear();
}

void free_swap_blit(State::SwapInf &s) {
  VkDevice dev = devA();
  if (s.fence_pending && s.fence && g.A.wait_fences) {
    g.A.wait_fences(dev, 1, &s.fence, VK_TRUE, split_wait_ns());
    s.fence_pending = false;
  }
  if (s.sem && g.A.destroy_sem) g.A.destroy_sem(dev, s.sem, nullptr);
  if (s.fence && g.A.destroy_fence) g.A.destroy_fence(dev, s.fence, nullptr);
  if (s.pool && g.A.destroy_cpool) g.A.destroy_cpool(dev, s.pool, nullptr);
  s.sem = VK_NULL_HANDLE;
  s.fence = VK_NULL_HANDLE;
  s.cb = VK_NULL_HANDLE;
  s.pool = VK_NULL_HANDLE;
}

bool ensure_blit(State::SwapInf &s) {
  VkDevice dev = devA();
  if (!s.pool) {
    if (!g.A.create_cpool) return false;
    VkCommandPoolCreateInfo pi {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = g.qfam_a;
    if (g.A.create_cpool(dev, &pi, nullptr, &s.pool) != VK_SUCCESS) return false;
  }
  if (!s.cb) {
    if (!g.A.alloc_cb) return false;
    VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = s.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (g.A.alloc_cb(dev, &ai, &s.cb) != VK_SUCCESS) return false;
  }
  if (!s.fence) {
    if (!g.A.create_fence) return false;
    VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (g.A.create_fence(dev, &fi, nullptr, &s.fence) != VK_SUCCESS) return false;
  }
  if (!s.sem) {
    if (!g.A.create_sem) return false;
    VkSemaphoreCreateInfo si {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (g.A.create_sem(dev, &si, nullptr, &s.sem) != VK_SUCCESS) return false;
  }
  return true;
}

bool fill_swap_proxies(State::SwapInf &s) {
  VkImageUsageFlags usage = s.usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  s.proxy.assign(s.real.size(), VK_NULL_HANDLE);
  for (size_t i = 0; i < s.real.size(); i++) {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageUsageFlags use = usage;
    if (!make_proxy_image(false, s, use, &img, &mem)) {
      use = s.usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      if (!make_proxy_image(false, s, use, &img, &mem)) return false;
    }
    Img im;
    im.w = s.w;
    im.h = s.h;
    im.format = s.format;
    im.usage = use;
    im.proxy = true;
    im.mem_a = mem;
    if (g.dev_b && g.B.create_image) {
      VkImage ib = VK_NULL_HANDLE;
      VkDeviceMemory mb = VK_NULL_HANDLE;
      if (make_proxy_image(true, s, use, &ib, &mb)) {
        im.b = ib;
        im.mem_b = mb;
      } else {
        logf("swapchain 代理在 GPU B 建立失敗，右半這張不會鏡像");
      }
    }
    g.images[K(img)] = im;
    s.proxy[i] = img;
  }
  return true;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchain(VkDevice dev, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *ac, VkSwapchainKHR *out) {
  B8eTrace _t8e(13, "CreateSwapchain");
  std::lock_guard lk(g.mu);
  hit("vkCreateSwapchainKHR");
  seen_dev(dev);
  init_split();
  ensure_swap_dispatch();
  if (!g.A.create_swap || !ci || !out) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = g.A.create_swap(dev, ci, ac, out);
  if (r != VK_SUCCESS) return r;
  State::SwapInf s;
  s.format = ci->imageFormat;
  s.w = ci->imageExtent.width;
  s.h = ci->imageExtent.height;
  s.layers = ci->imageArrayLayers ? ci->imageArrayLayers : 1;
  s.usage = ci->imageUsage;
  if (g.nvk && (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)) {
    s.mut = true;
    for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
        auto *l = (const VkImageFormatListCreateInfo *) n;
        s.mut_fmts.assign(l->pViewFormats, l->pViewFormats + l->viewFormatCount);
      }
  }
  s.live = true;
  s.passthrough = !g.split_viewport;
  if (g.split_viewport) logfmt("swapchain %ux%u fmt=%d usage=0x%x，分眼時 GetImages 改回代理", s.w, s.h, (int) s.format, s.usage);
  g.swaps[K(*out)] = std::move(s);
  return r;
}

void spec_free_swap_rel(State::SwapInf &s) {
  VkDevice dev = devA();
  while (!s.pending_rel.empty()) {
    VkFence fen = s.pending_rel.front().fen;
    VkSemaphore sem = s.pending_rel.front().sem;
    s.pending_rel.pop_front();
    if (fen) {
      if (g.A.wait_fences) g.A.wait_fences(dev, 1, &fen, VK_TRUE, split_wait_ns());
      if (g.A.destroy_fence) g.A.destroy_fence(dev, fen, nullptr);
    }
    if (sem && g.A.destroy_sem) g.A.destroy_sem(dev, sem, nullptr);
  }
  for (VkFence f : s.free_fences)
    if (f && g.A.destroy_fence) g.A.destroy_fence(dev, f, nullptr);
  s.free_fences.clear();
  for (VkSemaphore m : s.free_sems)
    if (m && g.A.destroy_sem) g.A.destroy_sem(dev, m, nullptr);
  s.free_sems.clear();
}

void spec_destroy_all() {
  for (auto &kv : g.swaps) {
    free_swap_proxies(kv.second);
    free_swap_blit(kv.second);
    spec_free_swap_rel(kv.second);
  }
  g.swaps.clear();
}

void spec_release_indices(VkSwapchainKHR swap, const std::vector<uint32_t> &indices) {
  if (indices.empty() || !g.A.release_swap) return;
  VkReleaseSwapchainImagesInfoEXT ri {VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT};
  ri.swapchain = swap;
  ri.imageIndexCount = (uint32_t) indices.size();
  ri.pImageIndices = indices.data();
  VkResult rr = g.A.release_swap(devA(), &ri);
  if (rr != VK_SUCCESS && rr != VK_ERROR_OUT_OF_DATE_KHR && rr != VK_SUBOPTIMAL_KHR) {
    if (!g.spec_disabled) {
      g.spec_disabled = true;
      if (!g.spec_log_off) {
        g.spec_log_off = true;
        logfmt("[VIPLE-VR-DUAL] spectator-throttle: disabled (vkReleaseSwapchainImagesEXT failed: %d)", (int) rr);
      }
    }
  }
}

bool spec_drain_swap(std::unique_lock<DevMu> &lk, VkSwapchainKHR swap, bool wait_oldest, uint64_t wait_ns) {
  auto it = g.swaps.find(K(swap));
  if (it == g.swaps.end() || it->second.pending_rel.empty()) return false;
  VkDevice dev = devA();
  std::vector<uint32_t> ready;
  while (!it->second.pending_rel.empty()) {
    auto front = it->second.pending_rel.front();
    bool done = !front.fen;
    if (!done && g.A.fence_status) done = (g.A.fence_status(dev, front.fen) == VK_SUCCESS);
    if (!done) {
      if (!wait_oldest || !ready.empty()) break;
      VkFence fen = front.fen;
      lk.unlock();
      VkResult wr = g.A.wait_fences ? g.A.wait_fences(dev, 1, &fen, VK_TRUE, wait_ns) : VK_ERROR_DEVICE_LOST;
      lk.lock();
      it = g.swaps.find(K(swap));
      if (it == g.swaps.end()) return false;
      if (wr != VK_SUCCESS) break;
      wait_oldest = false;
    }
    if (it->second.pending_rel.empty()) break;
    auto rel = it->second.pending_rel.front();
    it->second.pending_rel.pop_front();
    ready.push_back(rel.idx);
    if (rel.fen) it->second.free_fences.push_back(rel.fen);
    if (rel.sem) it->second.free_sems.push_back(rel.sem);
  }
  if (ready.empty()) return false;
  spec_release_indices(swap, ready);
  return true;
}

bool swap_is_xr_eye(const State::SwapInf &s) {
  if (s.is_xr_eye) return true;
  for (VkImage img : s.real)
    if (mp_is_sc(K(img))) return true;
  for (VkImage img : s.proxy)
    if (mp_is_sc(K(img))) return true;
  return false;
}

VKAPI_ATTR void VKAPI_CALL DestroySwapchain(VkDevice dev, VkSwapchainKHR swap, const VkAllocationCallbacks *ac) {
  std::unique_lock lk(g.mu);
  hit("vkDestroySwapchainKHR");
  ensure_swap_dispatch();
  auto it = g.swaps.find(K(swap));
  if (it != g.swaps.end()) {
    while (!it->second.pending_rel.empty()) {
      VkFence fen = it->second.pending_rel.front().fen;
      VkSemaphore sem = it->second.pending_rel.front().sem;
      it->second.pending_rel.pop_front();
      if (fen) {
        if (g.A.wait_fences) {
          lk.unlock();
          g.A.wait_fences(devA(), 1, &fen, VK_TRUE, split_wait_ns());
          lk.lock();
        }
        if (g.A.destroy_fence) g.A.destroy_fence(devA(), fen, nullptr);
      }
      if (sem && g.A.destroy_sem) g.A.destroy_sem(devA(), sem, nullptr);
      it = g.swaps.find(K(swap));
      if (it == g.swaps.end()) break;
    }
  }
  it = g.swaps.find(K(swap));
  if (it != g.swaps.end()) {
    free_swap_proxies(it->second);
    free_swap_blit(it->second);
    spec_free_swap_rel(it->second);
    g.swaps.erase(it);
  }
  if (g.A.destroy_swap) {
    lk.unlock();
    g.A.destroy_swap(dev, swap, ac);
  }
}

VKAPI_ATTR VkResult VKAPI_CALL GetSwapchainImages(VkDevice dev, VkSwapchainKHR swap, uint32_t *count, VkImage *imgs) {
  B8eTrace _t8e(21, "GetSwapchainImages");
  std::lock_guard lk(g.mu);
  hit("vkGetSwapchainImagesKHR");
  seen_dev(dev);
  init_split();
  ensure_swap_dispatch();
  if (!g.A.get_swap_imgs || !count) return VK_ERROR_INITIALIZATION_FAILED;
  auto it = g.swaps.find(K(swap));
  if (!g.split_viewport || it == g.swaps.end() || it->second.passthrough) return g.A.get_swap_imgs(dev, swap, count, imgs);
  State::SwapInf &s = it->second;
  if (s.real.empty()) {
    if (!s.w || !s.h) {
      s.passthrough = true;
      logf("swapchain 尺寸是 0，代理不建，改走原本的影像");
      return g.A.get_swap_imgs(dev, swap, count, imgs);
    }
    uint32_t n = 0;
    VkResult qr = g.A.get_swap_imgs(dev, swap, &n, nullptr);
    if (qr != VK_SUCCESS || !n) return qr;
    s.real.resize(n);
    qr = g.A.get_swap_imgs(dev, swap, &n, s.real.data());
    if (qr != VK_SUCCESS) {
      s.real.clear();
      return qr;
    }
    s.real.resize(n);
    s.real_layout.assign(n, VK_IMAGE_LAYOUT_UNDEFINED);
    ensure_b();
    if (!fill_swap_proxies(s)) {
      free_swap_proxies(s);
      s.passthrough = true;
      logfmt("代理影像建立失敗，swapchain 改走原本的影像（裝置 #%d engine='%s' %u 張 %ux%u fmt=%d usage=0x%x layers=%u dev_b=%d b_failed=%d）", g.devno, g.engine.c_str(), n, s.w, s.h,
        (int) s.format, (unsigned) s.usage, (unsigned) s.layers, g.dev_b ? 1 : 0, (int) g.b_failed);
      return g.A.get_swap_imgs(dev, swap, count, imgs);
    }
    logfmt("swapchain 代理 %u 張 %ux%u fmt=%d", n, s.w, s.h, (int) s.format);
  }
  uint32_t n = (uint32_t) s.proxy.size();
  if (!imgs) {
    *count = n;
    return VK_SUCCESS;
  }
  uint32_t w = *count < n ? *count : n;
  for (uint32_t i = 0; i < w; i++) imgs[i] = s.proxy[i];
  *count = w;
  return w < n ? VK_INCOMPLETE : VK_SUCCESS;
}

bool ensure_present_probe() {
  if (g.pprobe.ptr) return true;
  Disp &d = g.A;
  VkDevice dev = devA();
  if (!d.create_buffer || !d.buf_req || !d.alloc_mem || !d.bind_buf || !d.map_mem) return false;
  VkBufferCreateInfo ci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = 64;
  ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (d.create_buffer(dev, &ci, nullptr, &g.pprobe.buf) != VK_SUCCESS) return false;
  VkMemoryRequirements req {};
  d.buf_req(dev, g.pprobe.buf, &req);
  uint32_t ty = pick_type(g.mem_a, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (ty == UINT32_MAX) return false;
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ty;
  if (d.alloc_mem(dev, &ai, nullptr, &g.pprobe.mem) != VK_SUCCESS) return false;
  if (d.bind_buf(dev, g.pprobe.buf, g.pprobe.mem, 0) != VK_SUCCESS) return false;
  if (d.map_mem(dev, g.pprobe.mem, 0, req.size, 0, &g.pprobe.ptr) != VK_SUCCESS) return false;
  return true;
}

void record_proxy_blit(State::SwapInf &s, uint32_t index, bool *probe_out) {
  if (probe_out) *probe_out = false;
  if (index >= s.proxy.size() || index >= s.real.size()) return;
  VkImage proxy = s.proxy[index];
  VkImage real = s.real[index];
  auto iit = g.images.find(K(proxy));
  VkImageLayout pl = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  if (iit != g.images.end() && iit->second.layout != VK_IMAGE_LAYOUT_UNDEFINED && iit->second.layout != VK_IMAGE_LAYOUT_PREINITIALIZED)
    pl = iit->second.layout;
  VkImageLayout rl = index < s.real_layout.size() ? s.real_layout[index] : VK_IMAGE_LAYOUT_UNDEFINED;
  static int logged = 0;
  if (logged < 3) {
    logged++;
    logfmt("present blit #%d proxy_layout=%d real_layout=%d %ux%u index=%u", logged, (int) pl, (int) rl, s.w, s.h, index);
  }
  VkImageLayout real_old = rl == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_UNDEFINED : rl;
  cmd_barrier_one(false, s.cb, proxy, pl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  cmd_barrier_one(false, s.cb, real, real_old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  if (g.A.cmd_copy_img) {
    VkImageCopy cp {};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {s.w, s.h, 1};
    g.A.cmd_copy_img(s.cb, proxy, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, real, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
  }
  // 真的 swapchain 往往沒有 TRANSFER_DST。前兩次把拷完的左右中央讀回來，確認視窗上的像素。
  bool probe = g.present_blit_n < 2 && ensure_present_probe() && g.A.cmd_i2b && g.pprobe.ptr;
  if (probe) {
    std::memset(g.pprobe.ptr, 0x5A, 32);
    cmd_barrier_one(false, s.cb, real, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy regs[2] {};
    for (int k = 0; k < 2; k++) {
      regs[k].bufferOffset = (VkDeviceSize) k * 16;
      regs[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      regs[k].imageOffset = {k == 0 ? (int32_t) (s.w / 4) : (int32_t) (s.w * 3 / 4), (int32_t) (s.h / 2), 0};
      regs[k].imageExtent = {1, 1, 1};
    }
    g.A.cmd_i2b(s.cb, real, VK_IMAGE_LAYOUT_GENERAL, g.pprobe.buf, 2, regs);
    cmd_barrier_one(false, s.cb, real, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (probe_out) *probe_out = true;
  } else {
    cmd_barrier_one(false, s.cb, real, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  }
  cmd_barrier_one(false, s.cb, proxy, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pl, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  note_img_layout(proxy, pl);
  if (index < s.real_layout.size()) s.real_layout[index] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
}

// present 的 pNext 裡的 present ID（VkPresentIdKHR／VkPresentId2KHR 結構相同：sType、pNext、count、ID 陣列）
struct SpecPresentIds {
  VkStructureType sType;
  const void *pNext;
  uint32_t swapchainCount;
  const uint64_t *pPresentIds;
};
constexpr uint32_t kSpecStPresentId = 1000294000u, kSpecStPresentId2 = 1000479001u, kSpecStPresentFence = 1000275001u;
// VkSwapchainPresentFenceInfoKHR：sType、pNext、swapchainCount、pFences
struct SpecPresentFences {
  VkStructureType sType;
  const void *pNext;
  uint32_t swapchainCount;
  const VkFence *pFences;
};

const SpecPresentIds *spec_present_ids(const VkPresentInfoKHR *pi, bool *has_fence, const SpecPresentFences **fences = nullptr) {
  const SpecPresentIds *ids = nullptr;
  for (auto *n = (const VkBaseInStructure *) pi->pNext; n; n = n->pNext) {
    const uint32_t st = (uint32_t) n->sType;
    if ((st == kSpecStPresentId || st == kSpecStPresentId2) && !ids) ids = (const SpecPresentIds *) n;
    else if (st == kSpecStPresentFence) {
      if (has_fence) *has_fence = true;
      if (fences && !*fences) *fences = (const SpecPresentFences *) n;
    }
  }
  return ids;
}

// 真的 present（沒略過）時記下 present ID，給 WaitForPresent 判斷被略過的 ID 該改等哪一個
void spec_note_real_ids(const VkPresentInfoKHR *pi) {
  if (!pi || !pi->pSwapchains) return;
  const SpecPresentIds *ids = spec_present_ids(pi, nullptr);
  if (!ids || !ids->pPresentIds) return;
  for (uint32_t i = 0; i < pi->swapchainCount && i < ids->swapchainCount; i++) {
    auto it = g.swaps.find(K(pi->pSwapchains[i]));
    if (it != g.swaps.end() && ids->pPresentIds[i] > it->second.spec_real_id) it->second.spec_real_id = ids->pPresentIds[i];
  }
}

// 被略過的 present ID 沒有真的 present，下層永遠不會回報完成：改等最後一個真的 present 的 ID（沒有就直接完成）。
// 規格上 present wait 是「該 swapchain 的 present ID 到達 >= id」，所以 ID 比被略過的大的真 present 完成時，原本的等待也會一起完成。
uint64_t spec_wait_target(VkSwapchainKHR swap, uint64_t id, bool *fake) {
  *fake = false;
  auto it = g.swaps.find(K(swap));
  if (it == g.swaps.end()) return id;
  const auto &s = it->second;
  if (id > s.spec_real_id && id <= s.spec_skip_id) {
    *fake = true;
    return s.spec_real_id;
  }
  return id;
}

VKAPI_ATTR VkResult VKAPI_CALL WaitForPresent(VkDevice dev, VkSwapchainKHR swap, uint64_t id, uint64_t timeout) {
  std::unique_lock lk(g.mu);
  hit("vkWaitForPresentKHR");
  ensure_swap_dispatch();
  bool fake = false;
  const uint64_t tgt = spec_wait_target(swap, id, &fake);
  auto fn = g.A.wait_present;
  lk.unlock();
  if (fake && tgt == 0) return VK_SUCCESS;
  return fn ? fn(dev, swap, tgt, timeout) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VKAPI_ATTR VkResult VKAPI_CALL WaitForPresent2(VkDevice dev, VkSwapchainKHR swap, const void *info) {
  // VkPresentWait2InfoKHR：sType、pNext、presentId、timeout
  struct Wait2 {
    VkStructureType sType;
    const void *pNext;
    uint64_t presentId;
    uint64_t timeout;
  };
  std::unique_lock lk(g.mu);
  hit("vkWaitForPresent2KHR");
  ensure_swap_dispatch();
  auto fn = g.A.wait_present2;
  if (!info) {
    lk.unlock();
    return fn ? fn(dev, swap, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
  }
  Wait2 w = *(const Wait2 *) info;
  bool fake = false;
  w.presentId = spec_wait_target(swap, w.presentId, &fake);
  lk.unlock();
  if (fake && w.presentId == 0) return VK_SUCCESS;
  return fn ? fn(dev, swap, fake ? (const void *) &w : info) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

bool spec_try_skip(std::unique_lock<DevMu> &lk, VkQueue queue, const VkPresentInfoKHR *pi, VkResult *out_res) {
  if (!g.split_viewport || g_mp.mode == 2 || g.spec_disabled || !g.spec_maint1 || !g.A.release_swap) return false;
  const uint32_t hz = spec_hz();
  if (hz == 0 || !pi->swapchainCount || !pi->pSwapchains) return false;
  bool has_fence = false;
  const SpecPresentFences *pfen = nullptr;
  const SpecPresentIds *pids = spec_present_ids(pi, &has_fence, &pfen);
  static std::atomic<bool> pnext_logged {false};
  if (!pnext_logged.exchange(true)) {
    std::string st;
    for (auto *n = (const VkBaseInStructure *) pi->pNext; n; n = n->pNext) st += " " + std::to_string((uint32_t) n->sType);
    logfmt("[VIPLE-VR-DUAL] spectator-throttle: present pNext sTypes:%s (present_id=%d present_fence=%d wait_present=%d wait_present2=%d)",
      st.empty() ? " none" : st.c_str(), pids ? 1 : 0, has_fence ? 1 : 0, g.A.wait_present ? 1 : 0, g.A.wait_present2 ? 1 : 0);
  }
  // present fence：略過時由空提交代為 signal（要 vkQueueSubmit2 與建立 semaphore）；做不到就不降頻
  if (has_fence && (!g.A.queue_submit2 || !g.A.create_sem || !pfen || !pfen->pFences || pfen->swapchainCount < pi->swapchainCount)) return false;
  // 先歸還已完成 GPU 等待的延後影像
  for (uint32_t i = 0; i < pi->swapchainCount; i++) spec_drain_swap(lk, pi->pSwapchains[i], false, 0);
  // 只對「不是 XR 眼睛輸出」的桌面代理 swapchain 降頻
  const State::SwapInf *s0 = nullptr;
  for (uint32_t i = 0; i < pi->swapchainCount; i++) {
    auto it = g.swaps.find(K(pi->pSwapchains[i]));
    if (it == g.swaps.end() || it->second.passthrough || it->second.proxy.empty() || swap_is_xr_eye(it->second)) return false;
    uint32_t idx = pi->pImageIndices ? pi->pImageIndices[i] : 0;
    if (idx >= it->second.real.size()) return false;
    if (!s0) s0 = &it->second;
  }
  if (!g.spec_log_on) {
    g.spec_log_on = true;
    logfmt("[VIPLE-VR-DUAL] spectator-throttle: enabled (%u Hz cap via VIPLE_MIRROR_SPECTATOR_HZ, %ux%u desktop swapchain, skipping proxy blit and releasing image via VK_EXT_swapchain_maintenance1)",
      hz, s0->w, s0->h);
  }
  const uint64_t now = now_ns();
  const uint64_t interval_ns = 1000000000ull / hz;
  bool all_due_skip = true;
  for (uint32_t i = 0; i < pi->swapchainCount; i++) {
    auto &s = g.swaps[K(pi->pSwapchains[i])];
    if (s.spec_next_ns == 0 || now >= s.spec_next_ns) {
      all_due_skip = false;
      break;
    }
  }
  if (!all_due_skip) {
    for (uint32_t i = 0; i < pi->swapchainCount; i++) {
      auto &s = g.swaps[K(pi->pSwapchains[i])];
      if (s.spec_next_ns == 0 || now - s.spec_next_ns >= interval_ns) s.spec_next_ns = now + interval_ns;
      else s.spec_next_ns += interval_ns;
    }
    return false;
  }
  // 被略過的幀：若有 wait semaphore，先用空提交等它們完成，待 fence 就緒後再透過 vkReleaseSwapchainImagesEXT 歸還影像
  VkQueue q = queue ? queue : g.queue_a;
  VkDevice dev = devA();
  if (pi->waitSemaphoreCount > 0 || has_fence) {
    if (!g.A.create_fence || !g.A.reset_fences || (!g.A.queue_submit2 && !g.A.queue_submit)) {
      g.spec_disabled = true;
      if (!g.spec_log_off) {
        g.spec_log_off = true;
        logf("[VIPLE-VR-DUAL] spectator-throttle: disabled (missing fence/submit entry points to consume wait semaphores)");
      }
      return false;
    }
    std::vector<VkFence> fens(pi->swapchainCount, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < pi->swapchainCount; i++) {
      auto &s = g.swaps[K(pi->pSwapchains[i])];
      VkFence fen = VK_NULL_HANDLE;
      if (!s.free_fences.empty()) {
        fen = s.free_fences.back();
        s.free_fences.pop_back();
        g.A.reset_fences(dev, 1, &fen);
      } else {
        VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (g.A.create_fence(dev, &fi, nullptr, &fen) != VK_SUCCESS) fen = VK_NULL_HANDLE;
      }
      if (!fen) {
        for (uint32_t j = 0; j < i; j++) g.swaps[K(pi->pSwapchains[j])].free_fences.push_back(fens[j]);
        g.spec_disabled = true;
        if (!g.spec_log_off) {
          g.spec_log_off = true;
          logf("[VIPLE-VR-DUAL] spectator-throttle: disabled (failed to create fence for semaphore drain)");
        }
        return false;
      }
      fens[i] = fen;
    }
    // 有 present fence 的 swapchain 另配一個 binary semaphore 串兩筆提交
    std::vector<VkSemaphore> sems(pi->swapchainCount, VK_NULL_HANDLE);
    bool sem_fail = false;
    for (uint32_t i = 0; i < pi->swapchainCount && has_fence; i++) {
      if (!pfen->pFences[i]) continue;
      auto &s = g.swaps[K(pi->pSwapchains[i])];
      if (!s.free_sems.empty()) {
        sems[i] = s.free_sems.back();
        s.free_sems.pop_back();
      } else {
        VkSemaphoreCreateInfo sci {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (g.A.create_sem(dev, &sci, nullptr, &sems[i]) != VK_SUCCESS) {
          sems[i] = VK_NULL_HANDLE;
          sem_fail = true;
          break;
        }
      }
    }
    if (sem_fail) {
      for (uint32_t i = 0; i < pi->swapchainCount; i++) {
        auto &s = g.swaps[K(pi->pSwapchains[i])];
        s.free_fences.push_back(fens[i]);
        if (sems[i]) s.free_sems.push_back(sems[i]);
      }
      g.spec_disabled = true;
      if (!g.spec_log_off) {
        g.spec_log_off = true;
        logf("[VIPLE-VR-DUAL] spectator-throttle: disabled (failed to create semaphore for present fence)");
      }
      return false;
    }
    std::vector<VkSemaphoreSubmitInfo> waits(pi->waitSemaphoreCount);
    for (uint32_t i = 0; i < pi->waitSemaphoreCount; i++) {
      waits[i] = VkSemaphoreSubmitInfo {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
      waits[i].semaphore = pi->pWaitSemaphores[i];
      waits[i].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    }
    lk.unlock();
    VkResult rs = VK_SUCCESS;
    for (uint32_t i = 0; i < pi->swapchainCount && rs == VK_SUCCESS; i++) {
      const uint32_t wc = (i == 0) ? (uint32_t) waits.size() : 0u;
      if (sems[i]) {
        // 第一筆：等應用程式的 semaphore → signal S，fence＝應用程式的 present fence；第二筆：等 S，fence＝我們的
        VkSemaphoreSubmitInfo sig {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sig.semaphore = sems[i];
        sig.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 s1 {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        s1.waitSemaphoreInfoCount = wc;
        s1.pWaitSemaphoreInfos = wc ? waits.data() : nullptr;
        s1.signalSemaphoreInfoCount = 1;
        s1.pSignalSemaphoreInfos = &sig;
        rs = g.A.queue_submit2(q, 1, &s1, pfen->pFences[i]);
        if (rs != VK_SUCCESS) break;
        VkSubmitInfo2 s2 {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        s2.waitSemaphoreInfoCount = 1;
        s2.pWaitSemaphoreInfos = &sig;
        rs = g.A.queue_submit2(q, 1, &s2, fens[i]);
      } else if (g.A.queue_submit2) {
        VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.waitSemaphoreInfoCount = wc;
        si.pWaitSemaphoreInfos = wc ? waits.data() : nullptr;
        rs = g.A.queue_submit2(q, 1, &si, fens[i]);
      } else {
        std::vector<VkPipelineStageFlags> stages(wc, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo si1 {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si1.waitSemaphoreCount = wc;
        si1.pWaitSemaphores = wc ? pi->pWaitSemaphores : nullptr;
        si1.pWaitDstStageMask = wc ? stages.data() : nullptr;
        rs = g.A.queue_submit(q, 1, &si1, fens[i]);
      }
    }
    lk.lock();
    if (rs != VK_SUCCESS) {
      for (uint32_t i = 0; i < pi->swapchainCount; i++) {
        auto it = g.swaps.find(K(pi->pSwapchains[i]));
        if (it != g.swaps.end()) it->second.free_fences.push_back(fens[i]);
        else if (g.A.destroy_fence) g.A.destroy_fence(dev, fens[i], nullptr);
      }
      g.spec_disabled = true;
      if (!g.spec_log_off) {
        g.spec_log_off = true;
        logfmt("[VIPLE-VR-DUAL] spectator-throttle: disabled (empty submit to consume wait semaphores failed: %d)", (int) rs);
      }
      *out_res = rs;
      return true;
    }
    for (uint32_t i = 0; i < pi->swapchainCount; i++) {
      auto it = g.swaps.find(K(pi->pSwapchains[i]));
      uint32_t idx = pi->pImageIndices ? pi->pImageIndices[i] : 0;
      if (it != g.swaps.end()) it->second.pending_rel.push_back({idx, fens[i], sems[i]});
    }
  } else {
    for (uint32_t i = 0; i < pi->swapchainCount; i++) {
      uint32_t idx = pi->pImageIndices ? pi->pImageIndices[i] : 0;
      spec_release_indices(pi->pSwapchains[i], {idx});
    }
  }
  if (pi->pResults) {
    for (uint32_t i = 0; i < pi->swapchainCount; i++) pi->pResults[i] = VK_SUCCESS;
  }
  if (pids && pids->pPresentIds) {
    for (uint32_t i = 0; i < pi->swapchainCount && i < pids->swapchainCount; i++) {
      auto it = g.swaps.find(K(pi->pSwapchains[i]));
      if (it != g.swaps.end() && pids->pPresentIds[i] > it->second.spec_skip_id) it->second.spec_skip_id = pids->pPresentIds[i];
    }
  }
  g.spec_skip++;
  *out_res = VK_SUCCESS;
  return true;
}

VkResult acquire_proxy(std::unique_lock<DevMu> &lk, VkDevice dev, VkSwapchainKHR swap, uint64_t timeout, VkSemaphore sem, VkFence fen, const VkAcquireNextImageInfoKHR *info2, uint32_t *idx) {
  ensure_swap_dispatch();
  auto call_next = [&](uint64_t t) -> VkResult {
    if (info2) {
      if (!g.A.acquire_next2) return VK_ERROR_EXTENSION_NOT_PRESENT;
      VkAcquireNextImageInfoKHR i2 = *info2;
      i2.timeout = t;
      return g.A.acquire_next2(dev, &i2, idx);
    }
    if (!g.A.acquire_next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return g.A.acquire_next(dev, swap, t, sem, fen, idx);
  };
  spec_drain_swap(lk, swap, false, 0);
  auto it = g.swaps.find(K(swap));
  if (it == g.swaps.end() || it->second.pending_rel.empty()) {
    lk.unlock();
    return call_next(timeout);
  }
  const uint64_t deadline = (timeout == UINT64_MAX) ? UINT64_MAX : now_ns() + timeout;
  for (;;) {
    lk.unlock();
    VkResult r = call_next(0);
    lk.lock();
    if (r != VK_NOT_READY && r != VK_TIMEOUT) return r;
    if (timeout == 0) return r;
    const uint64_t now = now_ns();
    if (deadline != UINT64_MAX && now >= deadline) return VK_TIMEOUT;
    const uint64_t rem = (deadline == UINT64_MAX) ? split_wait_ns() : std::min<uint64_t>(deadline - now, split_wait_ns());
    if (!spec_drain_swap(lk, swap, true, rem)) {
      it = g.swaps.find(K(swap));
      if (it == g.swaps.end() || it->second.pending_rel.empty()) {
        const uint64_t now2 = now_ns();
        const uint64_t rem2 = (deadline == UINT64_MAX) ? UINT64_MAX : (now2 < deadline ? deadline - now2 : 0);
        lk.unlock();
        return call_next(rem2);
      }
      return VK_TIMEOUT;
    }
    it = g.swaps.find(K(swap));
    if (it == g.swaps.end() || it->second.pending_rel.empty()) {
      const uint64_t now2 = now_ns();
      const uint64_t rem2 = (deadline == UINT64_MAX) ? UINT64_MAX : (now2 < deadline ? deadline - now2 : 0);
      lk.unlock();
      return call_next(rem2);
    }
  }
}

VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImage(VkDevice dev, VkSwapchainKHR swap, uint64_t timeout, VkSemaphore sem, VkFence fen, uint32_t *idx) {
  TwWait _tw(TwKind::Acquire, tw_table());  // §THREAD-WAIT
  B8eTrace _t8e(22, "AcquireNextImage");
  std::unique_lock lk(g.mu);
  hit("vkAcquireNextImageKHR");
  seen_dev(dev);
  return acquire_proxy(lk, dev, swap, timeout, sem, fen, nullptr, idx);
}

VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImage2(VkDevice dev, const VkAcquireNextImageInfoKHR *info, uint32_t *idx) {
  TwWait _tw(TwKind::Acquire, tw_table());  // §THREAD-WAIT
  B8eTrace _t8e(23, "AcquireNextImage2");
  std::unique_lock lk(g.mu);
  hit("vkAcquireNextImage2KHR");
  seen_dev(dev);
  if (!info) return VK_ERROR_INITIALIZATION_FAILED;
  return acquire_proxy(lk, dev, info->swapchain, info->timeout, info->semaphore, info->fence, info, idx);
}

VkResult present_proxy(std::unique_lock<DevMu> &lk, VkQueue queue, const VkPresentInfoKHR *pi) {
  ensure_swap_dispatch();
  if (!pi || !g.A.present) return VK_ERROR_INITIALIZATION_FAILED;
  // 幀邊界的工作（B 背壓、擷取、輪詢）每次 present 都要做，略過旁觀視窗的那幾次也一樣（§SPECTATOR-THROTTLE）
  s1_capture_present(lk, queue);
  VkResult skip_res = VK_SUCCESS;
  if (spec_try_skip(lk, queue, pi, &skip_res)) {
    lk.unlock();
    return skip_res;
  }
  spec_note_real_ids(pi);
  State::SwapInf *host = nullptr;
  bool need = false;
  for (uint32_t i = 0; i < pi->swapchainCount; i++) {
    auto it = g.swaps.find(K(pi->pSwapchains[i]));
    if (it == g.swaps.end() || it->second.passthrough || it->second.proxy.empty()) continue;
    need = true;
    if (!host) host = &it->second;
  }
  if (!need || !host) {
    lk.unlock();
    return g.A.present(queue, pi);
  }
  if (!ensure_blit(*host) || !g.A.begin_cb || !g.A.end_cb || !g.A.cmd_copy_img) {
    logf("present blit 資源建立失敗，改直接 present 真的 swapchain");
    lk.unlock();
    return g.A.present(queue, pi);
  }
  if (host->fence_pending && host->fence && g.A.wait_fences) {
    VkFence fen = host->fence;
    VkDevice dev = devA();
    lk.unlock();
    VkResult wr = g.A.wait_fences(dev, 1, &fen, VK_TRUE, split_wait_ns());
    lk.lock();
    host->fence_pending = false;
    if (wr != VK_SUCCESS) logfmt("等上一張 present blit 失敗 %d", (int) wr);
  }
  VkDevice dev = devA();
  if (g.A.reset_fences && host->fence) g.A.reset_fences(dev, 1, &host->fence);
  if (g.A.reset_cb) g.A.reset_cb(host->cb, 0);
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (g.A.begin_cb(host->cb, &bi) != VK_SUCCESS) {
    logf("present blit begin 失敗，改直接 present");
    lk.unlock();
    return g.A.present(queue, pi);
  }
  bool probed = false;
  for (uint32_t i = 0; i < pi->swapchainCount; i++) {
    auto it = g.swaps.find(K(pi->pSwapchains[i]));
    if (it == g.swaps.end() || it->second.passthrough || it->second.proxy.empty()) continue;
    uint32_t index = pi->pImageIndices ? pi->pImageIndices[i] : 0;
    // 拷貝錄在 host 的 command buffer，但 layout 記在各自的 swapchain。
    State::SwapInf &src = it->second;
    VkCommandBuffer saved = src.cb;
    src.cb = host->cb;
    bool one = false;
    record_proxy_blit(src, index, &one);
    if (one) probed = true;
    src.cb = saved;
  }
  if (g.A.end_cb(host->cb) != VK_SUCCESS) {
    logf("present blit end 失敗，改直接 present");
    lk.unlock();
    return g.A.present(queue, pi);
  }
  std::vector<VkSemaphoreSubmitInfo> waits(pi->waitSemaphoreCount);
  for (uint32_t i = 0; i < pi->waitSemaphoreCount; i++) {
    waits[i] = VkSemaphoreSubmitInfo {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    waits[i].semaphore = pi->pWaitSemaphores[i];
    waits[i].stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
  }
  VkCommandBufferSubmitInfo cbi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
  cbi.commandBuffer = host->cb;
  VkSemaphoreSubmitInfo sig {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
  sig.semaphore = host->sem;
  sig.stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
  VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
  si.waitSemaphoreInfoCount = (uint32_t) waits.size();
  si.pWaitSemaphoreInfos = waits.empty() ? nullptr : waits.data();
  si.commandBufferInfoCount = 1;
  si.pCommandBufferInfos = &cbi;
  si.signalSemaphoreInfoCount = 1;
  si.pSignalSemaphoreInfos = &sig;
  VkQueue q = queue ? queue : g.queue_a;
  VkFence fen = host->fence;
  lk.unlock();
  VkResult rs = VK_ERROR_EXTENSION_NOT_PRESENT;
  if (g.A.queue_submit2) rs = g.A.queue_submit2(q, 1, &si, fen);
  else if (g.A.queue_submit) {
    std::vector<VkPipelineStageFlags> stages(pi->waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkSubmitInfo si1 {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si1.waitSemaphoreCount = pi->waitSemaphoreCount;
    si1.pWaitSemaphores = pi->pWaitSemaphores;
    si1.pWaitDstStageMask = stages.empty() ? nullptr : stages.data();
    si1.commandBufferCount = 1;
    si1.pCommandBuffers = &host->cb;
    si1.signalSemaphoreCount = 1;
    si1.pSignalSemaphores = &host->sem;
    rs = g.A.queue_submit(q, 1, &si1, fen);
  }
  lk.lock();
  if (rs != VK_SUCCESS) {
    logfmt("present blit 提交失敗 %d", (int) rs);
    lk.unlock();
    return rs;
  }
  host->fence_pending = true;
  g.present_blit_n++;
  if (probed && fen && g.A.wait_fences && g.pprobe.ptr) {
    VkDevice pdev = devA();
    lk.unlock();
    VkResult wr = g.A.wait_fences(pdev, 1, &fen, VK_TRUE, split_wait_ns());
    lk.lock();
    host->fence_pending = false;
    auto *px = (const uint8_t *) g.pprobe.ptr;
    if (wr == VK_SUCCESS)
      logfmt("真 swapchain 左中央=%u,%u,%u,%u 右中央=%u,%u,%u,%u", px[0], px[1], px[2], px[3], px[16], px[17], px[18], px[19]);
    else logfmt("真 swapchain 讀回失敗 %d", (int) wr);
  }
  VkSemaphore sem = host->sem;
  VkPresentInfoKHR p2 = *pi;
  p2.waitSemaphoreCount = 1;
  p2.pWaitSemaphores = &sem;
  lk.unlock();
  VkResult rp = g.A.present(q, &p2);
  if (rp != VK_SUCCESS && rp != VK_SUBOPTIMAL_KHR) logfmt("代理 present 失敗 %d", (int) rp);
  return rp;
}

VKAPI_ATTR void VKAPI_CALL CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDispatch");
  ensure_swap_dispatch();
  Cb *c = cb_of(cb);
  mvs_dep_compute(c);  // compute 綁到深度候選／已認定的深度陣列：非分眼用途
  split_prepare_read(lk, c, cb, VK_NULL_HANDLE);
  bool a_only = c && g.split_viewport && !g.out_local && bound_samples(c, false, true) && !bound_samples(c, true, false);
  if (a_only) {
    g.split_aonly++;
    if (c->split_color) mark_complete_img(c->split_color);
    if (g.split_aonly <= 4) logf("dispatch 取樣已貼回的 color，這一筆只在 GPU A");
  }
  bool from_cs_split = false;
  int eye = c ? cs_dispatch_route(c, 0, x, y, z, &from_cs_split) : 2;
  if (eye == 2 && c && g.cseye) eye = cs_eye(c, x);  // 看得出只屬於一隻眼：只在那張卡做
  img_note_dispatch(c, eye);
  bind_flush(c, eye != 1, eye != 0);
  const bool b = !a_only && c && c->b_recording && c->b_ok && g.B.cmd_dispatch;
  if (c) g.cs_n[eye]++;
  const uint8_t rps = (eye == 0 || !b) ? 0 : (eye == 1 ? 1 : 2);
  if (eye != 0 && b) {
    if (rptime_cfg()) rptime_disp_pre(c, 1, c->cs_pipe, rps, x, y, z);
    g.B.cmd_dispatch(c->b, x, y, z);
  }
  if (from_cs_split && (eye == 0 || (eye == 1 && b))) g_mp.n_cs_half.fetch_add(1, std::memory_order_relaxed);
  if (eye == 1 && b) return;
  if (eye == 1) bind_flush(c, true, false);
  if (g.A.cmd_dispatch) {
    if (rptime_cfg()) rptime_disp_pre(c, 0, c->cs_pipe, rps, x, y, z);
    g.A.cmd_dispatch(cb, x, y, z);
  }
}
