// SPDX-License-Identifier: GPL-3.0-only
// 第 1 階段：VIPLE_MIRROR_OUT=local（配 VIPLE_MIRROR_SPLIT=viewport）。這個檔在 viple_layer.cpp 的匿名命名空間裡被引入。
// 不貼回：B 的右半永遠不經主機寫進 A。在 A 的 vkQueuePresentKHR：
//   A 把並排 RT（這一幀 blit／copy 到 swapchain 的來源）左半 copy／blit 進 A 自己的擷取環；
//   B 把同一張 RT 在 B 上的影子的右半 copy／blit 進 B 自己的擷取環。
// tick 一律用 A 的 present 序號。B 目前是同步的（split_submit2 每筆提交都等 A 與 B 的 fence），
// 也就是計畫的退路「同步等 B、仍不貼回」；非同步加背壓還沒做，b_lag_max 因此恆為 0。
// 分眼只套用在眼睛 RT（尺寸等於並排 backbuffer 的那一張）；其他 RT 一律兩張卡都畫，並按（格式、寬、高）分類統計。
// 10-bit 的來源（vk 64 等）用 vkCmdBlitImage 轉成 BGRA8 進環（計畫第一段第 6 點的二選一：這裡選轉 8-bit）。

// 第 1b 階段（viple_layer_s1b.inc）的前置宣告
bool s1b_bsync();
void s1b_env();
void s1b_present(std::unique_lock<DevMu> &lk, VkQueue queue);
std::vector<std::string> s1b_stats_lines();

void s1_parse_dump() {
  if (g.s1_dump_parsed) return;
  g.s1_dump_parsed = true;
  const char *t = vcfg("VIPLE_MIRROR_DUMP_TICKS");
  const char *d = vcfg("VIPLE_MIRROR_DUMP_DIR");
  if (!t || !t[0] || !d || !d[0]) return;
  g.s1_dump_dir = d;
  vos::make_dir(d);
  const char *p = t;
  while (*p) {
    char *e = nullptr;
    unsigned long long v = strtoull(p, &e, 10);
    if (e == p) break;
    g.s1_dump_ticks.push_back(v);
    p = *e ? e + 1 : e;
  }
  logfmt("抽樣傾印 %zu 個 tick 到 %s（各卡只讀回自己的環）", g.s1_dump_ticks.size(), d);
}

bool s1_is_eye_rt(const Img &im) {
  if (g.eye_rt_w == 0) s1b_env();
  if (g.eye_rt_w == 0) return false;
  if (im.w == g.eye_rt_w && im.h == g.eye_rt_h) return true;
  // §SBS-QUANT：並排貼圖（複製進 XR swapchain 的那張）寬高不是 4 的倍數時，UE4 的場景 RT 往上取到 4 的倍數
  //（QuantizeSceneBufferSize）：Moss II 送 3975x1988，場景 color／depth 是 3976x1988。只在認出並排之後放寬，
  // 而且只多認「各自往上取 4 的倍數」那一個尺寸
  if (g_mp.sbs) {
    const uint32_t qw = (g.eye_rt_w + 3u) & ~3u, qh = (g.eye_rt_h + 3u) & ~3u;
    if ((qw != g.eye_rt_w || qh != g.eye_rt_h) && im.w == qw && im.h == qh) return true;
  }
  for (auto &x : g.eye_extra)  // VIPLE_MIRROR_EYE_RT_EXTRA：場景解析度和 backbuffer 不同（畫面百分比）時另外指定
    if (im.w == x.first && im.h == x.second) return true;
  // 診斷：g_mp.sbs 時，高度相同、寬度差 1–8 像素卻沒認到的尺寸各印一次
  if (g_mp.sbs && im.h == g.eye_rt_h) {
    const uint32_t dw = im.w > g.eye_rt_w ? im.w - g.eye_rt_w : g.eye_rt_w - im.w;
    if (dw >= 1 && dw <= 8) {
      static std::mutex dmu;
      static std::vector<std::pair<uint32_t, uint32_t>> dseen;
      std::lock_guard dlk(dmu);
      const std::pair<uint32_t, uint32_t> wh {im.w, im.h};
      if (dseen.size() < 32 && std::find(dseen.begin(), dseen.end(), wh) == dseen.end()) {
        dseen.push_back(wh);
        logfmt("SBS s1_is_eye_rt near-width miss: img=%ux%u eye_rt=%ux%u", im.w, im.h, g.eye_rt_w, g.eye_rt_h);
      }
    }
  }
  return false;
}

void img_draw_mark(Cb *c, int side);
void img_draw_mark_halves(Cb *c);
std::string s2b_stats();
bool s2b_clip(Cb *c);
bool s2b_clip_halves(Cb *c, int mask = 3);  // 預設引數只寫在這個宣告，定義那邊不要重複寫
void s2b_unclip(Cb *c);
void s1_note_present_src(VkImage src, VkImage dst);
// DXVK 的 present 是「取樣 backbuffer 畫一個全畫面三角形進 swapchain」，不是 copy／blit：從綁著的 descriptor 找出來源
void s2_note_present_draw(Cb *c, const Img &dst) {
  uint64_t best = 0;
  uint32_t area = 0;
  auto see = [&](uint64_t id) {
    auto it = g.images.find(id);
    if (it == g.images.end() || it->second.proxy || !(it->second.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return;
    uint32_t a = it->second.w * it->second.h;
    if (a > area) area = a, best = id;
  };
  for (VkDescriptorSet s : c->gsets)
    set_each_img(s, [&](bool st, const ImgSub &x) {
      if (!st) see(x.img);
    });
  for (uint64_t id : c->push_imgs) see(id);
  if (best && area * 2 >= dst.w * dst.h) s1_note_present_src(as_h<VkImage>(best), c->split_color);
}
// split_draw_flags 的 OUT=local 版本：回傳 true 表示已決定。每個 draw 都會進來：要查表的事一層繪圖只做一次（rp_stat）。
void s1_rp_first(Cb *c) {
  HotLock lk(g.mu);
  int fmt = -1;
  uint32_t w = 0, h = 0;
  if (c->split_color) {
    auto im = g.images.find(K(c->split_color));
    if (im != g.images.end()) fmt = (int) im->second.format, w = im->second.w, h = im->second.h;
  }
  c->rp_stat = &g.s1_rt[{fmt, w, h}];
  if (c->rp_eye && c->rp_ncol) g.s1b_last_eye = c->split_color;
}
// §SBS-ISR（2026-12-09，Moss／Moss II＝UE4.27 instanced stereo 經 DXVK）：並排眼睛 RT 裡一筆 draw 同時畫兩眼——
// viewport 是全寬、instance 數成對、vertex shader 讀 InstanceIndex 並寫 ClipDistance（或 ViewportIndex），
// 偶數 instance 落在左半、奇數落在右半。viewport 跨中線，draw_side 只能判「兩邊」，兩張卡都畫兩眼。
// 做法：兩張卡都錄，各用 scissor 夾成自己那一半（和 query 期間跨中線的 draw 同一招，s2b_clip_halves）。
// fragment／ROP 各省一半；vertex 與圖元設定兩張卡都做（要省 vertex 得改寫 InstanceIndex，第二階段）。
bool sbs_isr_draw(const Cb *c) {
  // VERIFY（g.verify＝VIPLE_MIRROR_VERIFY；並排路徑不看 g_mp.verify）照樣夾，只是「當參考的那張卡」不夾，見 s2b_clip_halves 的 mask
  if (g_mp.mode != 1 || !g_mp.sbs || !c->rp_eye || c->mp_tag != 0 || c->mp_side != 2 || c->mvs_split) return false;
  if (c->q_active > 0 || c->nsc == 0 || c->nsc > 8) return false;  // 管線統計 query 要整張；沒有動態 scissor 夾不了
  if (!(c->b_recording && c->b_ok && c->skip_rp == 0)) return false;  // 第二張卡錄不了：A 照畫整張
  const uint32_t pf = c->mvs_pf;
  if (pf & 0x400) return false;  // 看不到 shader
  return (pf & 0x004) && (pf & 0x012) && c->draw_inst >= 2 && (c->draw_inst & 1) == 0;
}
bool s1_draw_flags(Cb *c, bool *to_a, bool *to_b) {
  if (!g.out_local) return false;
  if (!c) return *to_a = true, *to_b = false, true;
  c->has_draw = true;
  if (c->ei_dirty || c->xfb_on) ei_draw(c);  // §EYE-INTER
  if (!c->mvs_tgt) mvs_depth_draw(c);  // 目標不是眼睛陣列的 pass：mvs_draw_state 不掃取樣，這裡補看深度陣列（有深度候選才會做事）
  if (g_mvs.split > 0 && (c->mvs_split || c->mvs_tgt || c->mvs_bound) && mvs_draw_state(c)) return *to_a = *to_b = false, true;
  if (c->cs_gsets_dirty) {
    if (g_mp.sbs.load(std::memory_order_relaxed)) {
      HotLock lk(g.mu);
      cs_check_gfx_reads(c);
    } else c->cs_gsets_dirty = false;
  }
  if (!c->rp_stat) s1_rp_first(c);
  if (c->rp_proxy) {
    HotLock lk(g.mu);
    if (auto im = g.images.find(K(c->split_color)); im != g.images.end()) s2_note_present_draw(c, im->second);
  }
  if (c->side_c < 0) c->side_c = (int8_t) draw_side(c);
  int side = c->side_c;
  S1RtStat &st = *c->rp_stat;
  if (!c->rp_eye && side != 2 && g_mp.mode != 1) {
    if (st.forced_both++ < 2) logfmt("非眼睛 RT 出現單側 viewport：%ux%u side=%d（照樣兩張卡都畫）", c->render_w, c->render_h, side);
    side = 2;
  }
  const bool isr = side == 2 && !g.split_off && !g.b_failed && sbs_isr_draw(c);
  if (side == 0) st.left++, g.split_l++;
  else if (side == 1) st.right++, g.split_r++;
  else if (isr) st.half++;
  else st.both++, g.split_both++;
  if (!c->att_pend.empty()) {
    HotLock lk(g.mu);
    if (isr) img_draw_mark_halves(c);  // 左半只有 A 寫、右半只有 B 寫
    else img_draw_mark(c, side);
  }
  if (g.split_off || g.b_failed) {  // 退成單卡直通
    if (c->clip_dirty) s2b_unclip(c);
    *to_a = true;
    *to_b = false;
    bind_flush(c, true, false);
    if (g_mp.mode > 0) {
      c->mp_draws++;
      g_mp.n_side[0]++;
      g_mp.n_side_noneye.fetch_add(1, std::memory_order_relaxed);
    }
    if (rptime_cfg()) rptime_note_draw(c, true, false, false);
    return true;
  }
  if (c->q_active > 0) side = 2;  // 管線統計等只在第一張卡算：兩張卡都畫，結果才完整
  if (g.nvk && !c->aq.empty()) side = 2;  // 傳統 render pass 不在第二張卡開 occlusion query 段，第一張卡要畫整張樣本數才完整
  // VERIFY=A：A 畫整張、B 只畫右半；VERIFY=B：B 畫整張、A 只畫左半。§DUAL-VERIFY 核對中的 command buffer 等於 VERIFY=A
  const int vf = c->pv_a ? 1 : g.verify;
  *to_a = side != 1 || vf == 1;
  if (c->bneed) bind_flush(c, *to_a, c->b_recording && c->b_ok && c->skip_rp == 0 && (side != 0 || vf == 2));
  const bool b_can = c->b_recording && c->b_ok && c->skip_rp == 0;  // 綁定失敗會讓 b_ok 變成 false，所以在 flush 之後才看
  if (c->xfb_on && !b_can) c->xfb_miss = "進行中有 draw 沒辦法在第二張卡錄";  // viple_layer_xfb.inc
  // occlusion query 期間跨中線的 draw：每張卡只畫自己那一半，兩邊的樣本數相加才不會重複算。
  // §SBS-ISR：instanced stereo 的 draw 也夾（b_can 要在 flush 之後才準：B 錄不了就不夾，A 照畫整張）
  // VERIFY=A（vf==1）：A 畫整張當參考、只夾 B；VERIFY=B：只夾 A
  const int pvf = g_pv_fault.load(std::memory_order_relaxed);  // 開發用注入（viple_layer_verify.inc）
  const bool pv_stale_isr = pvf == 2 && isr && c->pv_a && pv_fault_hit(c);  // stale：一筆畫兩眼的，第一張卡仍夾成左半，只少右眼那一半
  const bool isr_clip = isr && b_can && s2b_clip_halves(c, pv_stale_isr ? 3 : (vf == 1 ? 2 : (vf == 2 ? 1 : 3)));
  if (isr_clip) {
    if (g_mp.sbs_isr_logs.load(std::memory_order_relaxed) < 8) {
      const uint32_t idx = g_mp.sbs_isr_logs.fetch_add(1, std::memory_order_relaxed);
      if (idx < 8) {
        logfmt("SBS-ISR clip #%u: render_w=%u render_h=%u mid=%u pf=%03x inst=%u nvp=%u vp0=(%.1f,%.1f) nsc=%u sc0=(%d,%d,%ux%u)",
          idx, c->render_w, c->render_h, c->render_w / 2, c->mvs_pf, c->draw_inst,
          c->nvp, c->nvp ? c->vps[0].x : 0.f, c->nvp ? c->vps[0].width : 0.f,
          c->nsc, c->scissors[0].offset.x, c->scissors[0].offset.y, c->scissors[0].extent.width, c->scissors[0].extent.height);
      }
    }
  }
  // 只屬於一眼的繪圖層不夾：那裡 side==2 是 transform feedback 要兩張卡都算，夾成半邊那一眼的畫面會缺一半（樣本數偏大＝偏向看得到）
  const bool xfb_one = c->xfb_on && c->mp_side != 2;
  const bool clip = isr_clip || (!c->aq.empty() && c->rp_eye && side == 2 && !xfb_one && s2b_clip(c));
  if (c->clip_dirty && !clip) s2b_unclip(c);
  if (side == 1 && !b_can && g.lost_right++ < 4) logf("右眼的 draw 沒辦法在第二張卡錄（狀態不完整），這一筆右眼會缺");
  *to_b = b_can && (side != 0 || vf == 2);
  if (pvf) {
    const bool right = side == 1 || c->mp_tag == 2;  // 只畫右眼的 draw
    if (pvf == 1 && *to_b && (right || isr || c->mvs_split) && pv_fault_hit(c)) *to_b = false;
    else if (pvf == 2 && *to_a && right && c->pv_a && pv_fault_hit(c)) *to_a = false;
  }
  if (g.nvk && side != 2 && c->is_secondary) c->nvk_one |= 4;  // 執行時要核對（nvk_exec_sec）
  if (g_mp.mode > 0) {
    c->mp_draws++;
    g_mp.n_side[*to_a && *to_b ? 2 : (*to_b ? 1 : 0)]++;
    if (isr_clip && *to_a && *to_b) g_mp.n_side_half.fetch_add(1, std::memory_order_relaxed);
    if (*to_a != *to_b) {
      // 只計因逐眼路由而只送一張卡的 draw；旁觀鏡頭、前置跳過、B 錄製失敗等非眼別路由計入 n_side_noneye
      const bool sbs_eye_side = g_mp.mode == 1 && g_mp.sbs && c->rp_eye && c->mp_tag == 0 && c->mp_side == 2 && (side == 0 || side == 1);
      const bool eye_one = (c->mp_eye_side || sbs_eye_side) && ((side == 0 && *to_a && !*to_b) || (side == 1 && !*to_a && *to_b));
      (eye_one ? g_mp.n_side_eye : g_mp.n_side_noneye).fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (rptime_cfg()) rptime_note_draw(c, *to_a, *to_b, isr_clip);
  return true;
}

void s1_note_present_src(VkImage src, VkImage dst) {
  if (!g.out_local) return;
  if (g_mp.mode > 0) return;  // 多 pass 立體：桌面視窗的 backbuffer 不是並排的眼睛 RT，不靠它定尺寸、不從 present 擷取
  auto id = g.images.find(K(dst));
  if (id == g.images.end() || !id->second.proxy) return;
  for (auto &kv : g.swaps) {
    if (kv.second.is_xr_eye) continue;
    for (VkImage p : kv.second.proxy) {
      if (p == dst) {
        kv.second.is_xr_eye = true;
        break;
      }
    }
  }
  auto is = g.images.find(K(src));
  if (is == g.images.end()) return;
  if (g.present_src != src) {
    logfmt("並排 RT（blit 到 swapchain 的來源）img=%llx %ux%u fmt=%d", (unsigned long long) K(src), is->second.w, is->second.h, (int) is->second.format);
  }
  g.present_src = src;
  if (g.eye_rt_w == 0) {
    g.eye_rt_w = is->second.w;
    g.eye_rt_h = is->second.h;
    logfmt("眼睛 RT 尺寸定為 %ux%u（之後只有這個尺寸的 RT 才分眼）", g.eye_rt_w, g.eye_rt_h);
  }
}

// 在一條 one-shot CB 裡把 src 的某一半拷進 dst（擷取環的一格），必要時 blit 轉格式
void s1_record_half(bool on_b, VkCommandBuffer cb, VkImage src, VkImageLayout src_layout, VkFormat src_fmt, uint32_t x0, uint32_t hw, uint32_t h, VkImage dst,
  VkImageLayout dst_old, VkFormat dst_fmt) {
  Disp &d = own_disp(on_b);
  VkImageLayout sl = src_layout == VK_IMAGE_LAYOUT_UNDEFINED || src_layout == VK_IMAGE_LAYOUT_PREINITIALIZED ? VK_IMAGE_LAYOUT_GENERAL : src_layout;
  cmd_barrier_one(on_b, cb, src, sl, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    VK_PIPELINE_STAGE_TRANSFER_BIT);
  cmd_barrier_one(on_b, cb, dst, dst_old == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
    VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  if (src_fmt == dst_fmt && d.cmd_copy_img) {
    VkImageCopy cp {};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.srcOffset = {(int32_t) x0, 0, 0};
    cp.extent = {hw, h, 1};
    d.cmd_copy_img(cb, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
  } else if (d.cmd_blit) {
    VkImageBlit bl {};
    bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl.srcOffsets[0] = {(int32_t) x0, 0, 0};
    bl.srcOffsets[1] = {(int32_t) (x0 + hw), (int32_t) h, 1};
    bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl.dstOffsets[1] = {(int32_t) hw, (int32_t) h, 1};
    d.cmd_blit(cb, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
  }
  cmd_barrier_one(on_b, cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  cmd_barrier_one(on_b, cb, src, VK_IMAGE_LAYOUT_GENERAL, sl, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
}

VkResult s1_submit_one(bool on_b, VkQueue q, VkCommandBuffer cb, VkFence fen) {
  Disp &d = own_disp(on_b);
  if (d.queue_submit2) {
    VkCommandBufferSubmitInfo cbi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cb;
    VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    if (on_b && g.out_local) return b_submit2(q, si, fen, false);  // §DUAL-BFAIL
    return d.queue_submit2(q, 1, &si, fen);
  }
  if (!d.queue_submit) return VK_ERROR_EXTENSION_NOT_PRESENT;
  VkSubmitInfo si1 {VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si1.commandBufferCount = 1;
  si1.pCommandBuffers = &cb;
  return d.queue_submit(q, 1, &si1, fen);
}

// 抽樣傾印：各卡把自己環裡這一格讀回自己的主機暫存，寫成檔（不跨卡）
void s1_dump(uint64_t tick, uint32_t slot) {
  VkDeviceSize bytes = (VkDeviceSize) g.cap_w * g.cap_h * 4;
  for (int e = 0; e < 2; e++) {
    bool on_b = e == 1;
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    VkQueue q = on_b ? g.queue_b : g.queue_a;
    if (!split_ensure_buf(on_b, bytes)) {
      logf("傾印暫存建立失敗");
      return;
    }
    VkCommandBuffer cb = on_b ? g.split_cb_b : g.split_cb_a;
    VkFence fen = on_b ? g.split_fence_b : g.split_fence_a;
    VkBuffer buf = on_b ? g.split_buf_b : g.split_buf_a;
    void *ptr = on_b ? g.split_ptr_b : g.split_ptr_a;
    if (d.reset_fences) d.reset_fences(dev, 1, &fen);
    if (d.reset_cb) d.reset_cb(cb, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d.begin_cb(cb, &bi) != VK_SUCCESS) return;
    VkBufferImageCopy reg {};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {g.cap_w, g.cap_h, 1};
    cmd_barrier_one(on_b, cb, g.cap_img[e][slot], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (d.cmd_i2b) d.cmd_i2b(cb, g.cap_img[e][slot], VK_IMAGE_LAYOUT_GENERAL, buf, 1, &reg);
    d.end_cb(cb);
    if (s1_submit_one(on_b, q, cb, fen) != VK_SUCCESS) return;
    if (d.wait_fences(dev, 1, &fen, VK_TRUE, split_wait_ns()) != VK_SUCCESS) return;
    char path[512];
    snprintf(path, sizeof path, "%s/t%06llu_%c.raw", g.s1_dump_dir.c_str(), (unsigned long long) tick, on_b ? 'B' : 'A');
    log_push(2, path, std::string((const char *) ptr, (size_t) bytes));  // 這裡持有 g.mu，不可以同步寫檔
  }
  char path[512];
  snprintf(path, sizeof path, "%s/t%06llu.txt", g.s1_dump_dir.c_str(), (unsigned long long) tick);
  char meta[256];
  snprintf(meta, sizeof meta, "w=%u h=%u fmt=%d verify=%d half_A=%s half_B=%s\n", g.cap_w, g.cap_h, (int) g.cap_fmt, g.verify, g.verify == 2 ? "left" : (g.verify == 1 ? "right" : "left"),
    g.verify == 1 ? "right" : (g.verify == 2 ? "left" : "right"));
  log_push(2, path, meta);
}

// A 的 present：兩張卡各自把自己那一半拷進自己的擷取環，等兩邊都好再送 FrameMsg
void s1_capture_present(std::unique_lock<DevMu> &lk, VkQueue queue) {
  if (g.out_local && !s1b_bsync()) {
    // 第 1b 階段：非同步（背壓＋兩張卡各自完成，不在 present 裡等）
    s1b_present(lk, queue);
    return;
  }
  if (!g.out_local || !g.present_src || !g.dev_b || g.b_failed) return;
  auto is = g.images.find(K(g.present_src));
  if (is == g.images.end() || !is->second.b) {
    miss("擷取找不到並排 RT 的影子");
    return;
  }
  Img im = is->second;
  uint32_t hw = im.w / 2;
  VkFormat ring_fmt = bpp_of_format(im.format) == 4 && (im.format == VK_FORMAT_R8G8B8A8_UNORM || im.format == VK_FORMAT_B8G8R8A8_UNORM) ? im.format : VK_FORMAT_B8G8R8A8_UNORM;
  ensure_ring(hw, im.h, ring_fmt);
  if (!g.cap_ready) return;
  drain_acks();
  uint64_t tick = g.present_calls;
  State::CapFrame *cf = cap_claim(tick);
  if (!cf || cf->skip) return;
  uint32_t s = cf->slot;
  if (!split_ensure_pool(false) || !split_ensure_pool(true)) {
    logf("擷取的 command pool 建立失敗");
    return;
  }
  uint64_t t0 = now_ns();
  cf->t_claim = (int64_t) t0;
  cf->diag_claim = t0;
  VkImageLayout lay = im.layout;
  // 一般：A 拷左半、B 拷右半。VERIFY=A：兩邊都拷右半（A 畫了整張）；VERIFY=B：兩邊都拷左半（B 畫了整張）
  uint32_t xa = g.verify == 1 ? hw : 0;
  uint32_t xb = g.verify == 2 ? 0 : hw;
  VkFence fa = g.split_fence_a, fb = g.split_fence_b;
  VkDevice da = devA(), db = g.dev_b;
  for (int e = 0; e < 2; e++) {
    bool on_b = e == 1;
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? db : da;
    VkFence fen = on_b ? fb : fa;
    VkCommandBuffer cb = on_b ? g.split_cb_b : g.split_cb_a;
    if (d.reset_fences) d.reset_fences(dev, 1, &fen);
    if (d.reset_cb) d.reset_cb(cb, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d.begin_cb(cb, &bi) != VK_SUCCESS) return;
    s1_record_half(on_b, cb, on_b ? im.b : g.present_src, lay, im.format, on_b ? xb : xa, hw, im.h, g.cap_img[e][s], g.cap_layout[e][s], ring_fmt);
    g.cap_layout[e][s] = VK_IMAGE_LAYOUT_GENERAL;
    if (d.end_cb(cb) != VK_SUCCESS) return;
    const uint64_t ts = now_ns();
    if (e == 0) cf->diag_sub_a = ts;
    else cf->diag_sub_b = ts;
    if (std::strcmp(g.timing_cap_path, "unknown") == 0) g.timing_cap_path = "s1_sync";
    if (std::strcmp(g.timing_b_hook, "none") == 0) g.timing_b_hook = "s1_capture_present";
    if (std::strcmp(g.timing_b_wait, "none") == 0) g.timing_b_wait = "sync_poll50us";
    VkResult r = s1_submit_one(on_b, on_b ? g.queue_b : queue, cb, fen);
    if (r != VK_SUCCESS) {
      logfmt("擷取提交失敗 eye=%d %d", e, (int) r);
      return;
    }
  }
  // 兩邊各自量完成時刻：輪詢兩個 fence（50 µs），記下各自第一次看到完成的時間，差值就是 |t_ready_L − t_ready_R| 的上界（解析度約 50 µs）
  lk.unlock();
  uint64_t ta = 0, tb = 0, tlim = t0 + split_wait_ns();
  VkResult wa = VK_NOT_READY, wb = VK_NOT_READY;
  while ((!ta || !tb) && now_ns() < tlim) {
    if (!ta) {
      wa = g.A.wait_fences(da, 1, &fa, VK_TRUE, 0);
      if (wa == VK_SUCCESS) ta = now_ns();
      else if (wa != VK_NOT_READY && wa != VK_TIMEOUT) break;
    }
    if (!tb) {
      wb = g.B.wait_fences(db, 1, &fb, VK_TRUE, 0);
      if (wb == VK_SUCCESS) tb = now_ns();
      else if (wb != VK_NOT_READY && wb != VK_TIMEOUT) break;
    }
    if (!ta || !tb) {
      timespec ts {0, 50000};
      nanosleep(&ts, nullptr);
    }
  }
  lk.lock();
  if (now_ns() - t0 > 50000000ull) {
    timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    logfmt("擷取等待過久 real=%ld.%03ld tick=%llu A=%.1f ms B=%.1f ms", (long) rt.tv_sec, rt.tv_nsec / 1000000, (unsigned long long) tick, ta ? (ta - t0) / 1e6 : -1.0, tb ? (tb - t0) / 1e6 : -1.0);
  }
  if (wa != VK_SUCCESS || wb != VK_SUCCESS) {
    logfmt("擷取等 fence 失敗 A=%d B=%d", (int) wa, (int) wb);
    g.slot_state[s] = 0;
    cf->skip = true;
    cf->live = false;
    note_cap_drop(tick);
    return;
  }
  if (tick > 90) {
    keep_recent(g.s1_ready_diff, (double) (tb > ta ? tb - ta : ta - tb) / 1e6);
    keep_recent(g.s1_cap_ms, (double) (tb - t0) / 1e6);
  }
  cf->left_copied = cf->right_copied = true;
  cf->left_done = cf->right_done = true;
  cf->t_sub[0] = (int64_t) ta;
  cf->t_sub[1] = (int64_t) tb;
  cf->diag_done_a = ta;
  cf->diag_done_b = tb;
  s1_parse_dump();
  for (uint64_t dt : g.s1_dump_ticks)
    if (dt == tick) s1_dump(tick, s);
  send_cap(cf);
}

std::vector<std::string> s1_stats_lines() {
  std::vector<std::string> out;
  auto wr = [&](const char *x) { out.push_back(x); };
  if (!g.out_local) return out;
  char b[512];
  snprintf(b, sizeof b, "out_local=1 verify=%d eye_rt=%ux%u xgpu_bytes=%llu (composite=%llu host_a_to_b=%llu) host_write_bytes_A=%llu host_write_bytes_B=%llu b_lag_max=%llu b_mode=%s",
    g.verify, g.eye_rt_w, g.eye_rt_h, (unsigned long long) (g.xgpu_bytes + g.a_map_read_bytes), (unsigned long long) g.xgpu_bytes, (unsigned long long) g.a_map_read_bytes, (unsigned long long) g.host_write_a,
    (unsigned long long) g.host_write_b, (unsigned long long) g.b_lag_max, s1b_bsync() ? "sync" : "async");
  wr(b);
  for (auto &l : s1b_stats_lines()) out.push_back(l);
  out.push_back(s2b_stats());
  auto eye = [](uint32_t w, uint32_t h) {
    Img im;
    im.w = w, im.h = h;
    return s1_is_eye_rt(im);
  };
  for (auto &kv : g.s1_rt) {
    snprintf(b, sizeof b, "rt fmt=%d %ux%u eye_rt=%d left=%llu right=%llu half=%llu both=%llu noneye_onesided=%llu", std::get<0>(kv.first), std::get<1>(kv.first), std::get<2>(kv.first),
      eye(std::get<1>(kv.first), std::get<2>(kv.first)) ? 1 : 0, (unsigned long long) kv.second.left, (unsigned long long) kv.second.right, (unsigned long long) kv.second.half,
      (unsigned long long) kv.second.both, (unsigned long long) kv.second.forced_both);
    wr(b);
  }
  auto st = [&](const char *name, std::vector<double> v) {
    if (v.empty()) return;
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto pc = [&](double p) { return v[std::min(v.size() - 1, (size_t) (p * (v.size() - 1) + 0.5))]; };
    snprintf(b, sizeof b, "%s n=%zu avg=%.3f p50=%.3f p99=%.3f max=%.3f", name, v.size(), sum / v.size(), pc(0.5), pc(0.99), v.back());
    wr(b);
  };
  st("ready_diff_ms", g.s1_ready_diff);
  st("capture_ms", g.s1_cap_ms);
  return out;
}
