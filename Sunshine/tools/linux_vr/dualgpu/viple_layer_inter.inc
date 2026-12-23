// SPDX-License-Identifier: GPL-3.0-only
// §EYE-INTER（VIPLE_MIRROR_INTER，預設關）：先畫進中間貼圖、最後才貼到眼睛貼圖的遊戲，從最後那一步往回推每一層是哪一眼的。
// 判斷與核對的邏輯在 viple_layer_inter.h（單元測試 tests/unit/test_vr_dual_inter.cpp）；這裡只把 Vulkan 的呼叫翻成它的節點與讀寫。
//
// VIPLE_MIRROR_INTER：沒設或 0＝關、probe＝照樣學與統計但不分、1＝分。只在多 pass 立體分眼（VIPLE_MIRROR_MP=1、OUT=local）時作用。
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
// 限制：compute 讀寫、拷到 buffer、陣列或 mipmap 的貼圖一律當成兩眼都要，所以鏈上有這些的遊戲只分得到它們之後的部分。
// 只在一張卡畫過、之後很久沒再畫、突然給另一眼用的貼圖：會抓到並停送兩幀，但那張卡上的內容要等遊戲重畫才會對。

struct EiGlobal {
  int on = -1;  // 0 關、1 probe、2 分眼
  viple_dual_inter::Tracker t;
  std::atomic<State *> dev {nullptr};  // 目前追蹤哪個裝置（第一個把眼睛畫面複製進 XR swapchain 的）
  const void *tid = nullptr;  // 錄繪圖層的那條執行緒
  bool stop_logged = false;
  uint64_t n_draw = 0, s_draw = 0, miss_logged = 0;
  viple_dual_inter::Stats s;  // 上一次統計時的值
};
EiGlobal g_ei;
thread_local int t_ei_hold = 0;  // 產生的包裝正在翻譯 resolve：影像由 ei_xfer 處理，不當成看不懂的讀者

bool ei_live() { return g_ei.on > 0 && g_ei.dev.load(std::memory_order_relaxed) == t_dev && g_ei.t.on(); }

void ei_stop(const char *why) {
  if (g_ei.on <= 0 || g_ei.dev.load(std::memory_order_relaxed) != t_dev || g_ei.t.off()) return;
  g_ei.t.disable();
  logfmt("[VIPLE-DUAL-INTER] stopped: %s; every pass is drawn on both GPUs from now on", why);
  g_ei.stop_logged = true;
}

void ei_device_gone() {
  if (g_ei.dev.load(std::memory_order_relaxed) != t_dev) return;
  g_ei.t = viple_dual_inter::Tracker(g_ei.on == 2 ? viple_dual_inter::Mode::Split : viple_dual_inter::Mode::Probe);
  g_ei.tid = nullptr;
  g_ei.stop_logged = false;
  g_ei.s = {};
  g_ei.n_draw = g_ei.s_draw = g_ei.miss_logged = 0;
  g_ei.dev.store(nullptr);
}

// 有節點猜錯：記下來，並讓這條 command buffer 所在的那一幀不送
void ei_after(Cb *c) {
  if (g_ei.t.healing()) vs_taint(c, kTaintInter);
  if (g_ei.t.stats().miss == g_ei.miss_logged) return;
  g_ei.miss_logged = g_ei.t.stats().miss;
  const auto &m = g_ei.t.last_miss();
  auto it = g.images.find(m.img);
  logfmt("[VIPLE-DUAL-INTER] wrong guess #%llu: image %ux%u fmt=%d is valid on GPU mask %u but mask %u was needed; pass %016llx goes back to both GPUs and this pair is not sent", (unsigned long long) g_ei.miss_logged,
    it == g.images.end() ? 0 : it->second.w, it == g.images.end() ? 0 : it->second.h, it == g.images.end() ? 0 : (int) it->second.format, (unsigned) m.valid, (unsigned) m.need, (unsigned long long) m.key);
  if (g_ei.t.off() && !g_ei.stop_logged) {
    g_ei.stop_logged = true;
    logf("[VIPLE-DUAL-INTER] stopped: too many wrong guesses; every pass is drawn on both GPUs from now on");
  }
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
uint64_t ei_shape(const Img &im) { return ((uint64_t) im.w << 40) ^ ((uint64_t) im.h << 16) ^ ((uint64_t) im.format << 4) ^ im.samples; }

// BeginRendering：mp_begin_rp 之後（已知眼別的它分好了）、vs_rp 之前。呼叫端拿著 g.mu
void ei_rp(Cb *c, const VkRenderingInfo *info) {
  using namespace viple_dual_inter;
  c->ei = {};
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
  } at[16];
  int n = 0;
  bool lost = false;
  auto add = [&](VkImageView view, VkAttachmentLoadOp lo, int kind) {  // kind：0 color、1 depth、2 stencil、3 resolve
    if (!view) return;
    const View *v = g.views.get(K(view));
    auto it = v ? g.images.find(K(v->image)) : g.images.end();
    if (!v || it == g.images.end() || n >= 16) return (void) (lost = true);
    const bool load = (kind != 3 && lo == VK_ATTACHMENT_LOAD_OP_LOAD) || (info->flags & VK_RENDERING_RESUMING_BIT);
    for (int i = 0; i < n; i++)
      if (at[i].key == it->first) {
        at[i].load = at[i].load || load;
        at[i].dep = at[i].dep || kind == 1;
        at[i].sten = at[i].sten || kind == 2;
        return;
      }
    at[n++] = {it->first, &it->second, v, load, kind == 0 || kind == 3, kind == 1, kind == 2};
  };
  for (uint32_t i = 0; info->pColorAttachments && i < info->colorAttachmentCount; i++) {
    const auto &a = info->pColorAttachments[i];
    add(a.imageView, a.loadOp, 0);
    if (a.resolveMode != VK_RESOLVE_MODE_NONE) add(a.resolveImageView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 3);
  }
  if (info->pDepthAttachment) {
    add(info->pDepthAttachment->imageView, info->pDepthAttachment->loadOp, 1);
    if (info->pDepthAttachment->resolveMode != VK_RESOLVE_MODE_NONE) add(info->pDepthAttachment->resolveImageView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 1);
  }
  if (info->pStencilAttachment) {
    add(info->pStencilAttachment->imageView, info->pStencilAttachment->loadOp, 2);
    if (info->pStencilAttachment->resolveMode != VK_RESOLVE_MODE_NONE) add(info->pStencilAttachment->resolveImageView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 2);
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
    a[i] = {at[i].key, !full, !odd && at[i].v->n == 1 && ei_trackable(at[i].key, im), ei_shape(im)};
    desktop = desktop || im.proxy;
  }
  const bool may = !odd && c->mp_side == 2 && c->mp_tag == 0 && g_mp.mode == 1 && g.out_local && g.dev_b && !g.split_off && !g.b_failed && c->b_recording && c->b_ok && c->skip_rp == 0 && c->q_active == 0 &&
                   c->aq.empty() && !c->xfb_on && vs_taint_drop_on() && !g_mp.taint_off;
  const uint8_t s = g_ei.t.begin(c->ei, a, n, odd ? 0 : c->mp_tag, desktop, ((uint64_t) info->renderArea.extent.width << 32) | info->renderArea.extent.height, may);
  c->ei_dirty = true;  // 前面的繪圖層綁的 set 這一層可能沒重綁就直接用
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
  if (c->ei.want != 3) g_ei.n_draw += c->mp_draws;
  g_ei.t.end(c->ei);
}

// 第二張卡上這一層 begin 失敗：第一張卡把整層畫完，之後不再分
void ei_b_fail(Cb *c) {
  if (c->ei.exec == 3) return;
  c->mp_side = 2;
  c->mp_eye_side = false;
  c->rp_eye = false;
  ei_stop("a pass could not be recorded on the second GPU");
  vs_taint(c, kTaintInter);
}

// draw 之前：綁定有變動時看它讀了哪些影像、會不會寫到別的地方
void ei_draw(Cb *c) {
  using namespace viple_dual_inter;
  const bool dirty = std::exchange(c->ei_dirty, false);
  if (c->ei.kind == Ctx::None) return;
  HotLock lk(g.mu);
  if (!ei_live()) return;
  if (c->xfb_on) g_ei.t.effect(c->ei);
  if (dirty) {
    if (!c->push_stor.empty()) g_ei.t.effect(c->ei);
    for (VkDescriptorSet s : c->gsets) {
      if (!s) continue;
      SetRec &r = *set_rec(s);
      if (ep_storage_dsl(r.dsl)) g_ei.t.effect(c->ei);
      ep_set_imgs(r, [&](uint64_t k) { g_ei.t.read(c->ei, k, kByOpaque); });
    }
    for (uint64_t k : c->push_imgs) g_ei.t.read(c->ei, k, kByOpaque);
    for (auto &s : c->push_stor) g_ei.t.read(c->ei, s.img, kByOpaque);
  }
  ei_after(c);
}

// dispatch：讀寫都當成兩張卡都要。mask：這支 shader 用到哪幾個 set（不知道就全部）
void ei_dispatch(Cb *c, uint32_t mask) {
  using namespace viple_dual_inter;
  if (!ei_live()) return;
  Ctx none;
  for (uint32_t i = 0; i < 8; i++)
    if (c->csets[i] && (mask & (1u << i))) ep_set_imgs(*set_rec(c->csets[i]), [&](uint64_t k) { g_ei.t.read(none, k, kByCompute); });
  for (uint64_t k : c->push_imgs) g_ei.t.read(none, k, kByCompute);
  for (auto &s : c->push_stor) g_ei.t.read(none, s.img, kByCompute);
  ei_after(c);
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
  if (!c) return;
  c->ei = {};
  if (!ei_live()) return;
  if (!fb || (fb->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)) ei_stop("legacy render pass with unknown attachments");
  std::vector<Att> a;
  for (uint64_t k : fb ? fb->imgs : std::vector<uint64_t> {}) a.push_back({k, true, false, 0});
  g_ei.t.begin(c->ei, a.data(), (int) a.size(), 0, false, 0, false);
  c->ei_dirty = true;
  ei_after(c);
}

// copy／blit／resolve 的一個 region（mp_note_xfer 認完眼別之後）。一幀的結尾也在這裡看：兩眼都複製進 XR swapchain
void ei_xfer(Cb *c, VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, uint32_t w, uint32_t h) {
  using namespace viple_dual_inter;
  if (g_ei.on == 0) return;
  if (g_ei.on < 0) {
    const char *e = vcfg("VIPLE_MIRROR_INTER");
    g_ei.on = !e || !e[0] || e[0] == '0' ? 0 : (e[0] == 'p' ? 1 : 2);
    if (mp_mode() != 1 || !g.out_local) g_ei.on = 0;
    if (g_ei.on) {
      g_ei.t = Tracker(g_ei.on == 2 ? Mode::Split : Mode::Probe);
      logfmt("[VIPLE-DUAL-INTER] intermediate textures by eye: %s (VIPLE_MIRROR_INTER)", g_ei.on == 2 ? "split" : "probe only");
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
  if (sc) g_ei.t.submit_eyes(eyes);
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

void ei_image_gone(uint64_t key) {
  if (ei_live()) g_ei.t.gone(key);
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
  g_ei.s = t;
  g_ei.s_draw = g_ei.n_draw;
}
