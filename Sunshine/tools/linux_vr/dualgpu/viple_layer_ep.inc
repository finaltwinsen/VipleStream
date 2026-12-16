// SPDX-License-Identifier: GPL-3.0-only
// 另一眼的前置繪圖層不在第二張卡畫（§EP-SKIP，VIPLE_MIRROR_SKIP_OTHER_EYE_PRE；只在多 pass 立體分眼 VIPLE_MIRROR_MP=1、OUT=local 時作用）。
//
// 為什麼：多 pass 的遊戲每一眼前面有自己的前置繪圖層（Eleven Table Tennis：2160² 深度 prepass、4096x2048 陰影圖、螢幕空間陰影），
// 這些層不屬於任何一眼（沒有眼別），所以兩張卡都畫。左眼那一組只給左眼的場景層用，而左眼的場景層 B 不畫：B 白畫了左眼那一組。
// 桌球的兩組寫的是同一批影像（同一張陰影圖每幀寫兩次），所以不能用「影像」判斷，要用「這一次寫入」判斷。
//
// 規則（保守、通用，不認遊戲）：B 跳過一個繪圖層 P，條件是 P 的每個輸出（attachment、resolve 目標）在 B 下一次讀它之前，
// 都會被 B 自己執行的繪圖層整張蓋掉（loadOp 不是 LOAD、renderArea 滿版、單層單 mip），而且蓋掉它的繪圖層和 P 在同一條
// command buffer（同一條裡的先後順序才是執行順序）。B 在這段期間讀 P 的輸出（descriptor 取樣、以 LOAD 當 attachment、copy、
// push descriptor、產生的包裝、out-of-RP clear 的一部分）都算「B 讀了」；讀的人如果本身也是會被跳過的前置繪圖層，就看它能不能跳
// （同一條 command buffer 內求不動點）。P 的 draw 綁了 storage 類 descriptor（可能寫 buffer）一律不跳。
//
// 學習：繪圖層的鍵＝（attachment 的影像與 loadOp、renderArea 的雜湊，這個雜湊在這條 command buffer 第幾次出現）。
// 每條 command buffer 結束時結算：B 照畫的候選層「乾淨」（輸出在同一條裡被整張蓋掉、讀它的只有同樣乾淨的候選層）就連續次數 +1，
// 否則歸零；連續 kEpLearn 次而且它的讀者也都可以跳，才開始跳。一直不乾淨的鍵（kEpDead 次）之後不再追蹤（省掃描）。
//
// 安全網（需求驅動，和旁觀鏡頭的 vs_need 同一個想法）：跳過之後 B 上那幾張影像是舊內容（標成 stale）。
// B 在被整張蓋掉之前讀到它 → 這個鍵記成 bad、之後永遠由 B 照畫，記 log（這一次 B 讀到的是上一次 B 自己寫的內容）。
// 跳過的層的輸出到 command buffer 結束還沒被蓋掉、或被別條 command buffer 蓋掉，也記成 bad。
//
// 已知限制（和 vsave 的「留下來的綁定」同一個假設）：前面繪圖層綁的 set、這一層沒有重綁就直接拿來用的，不算讀。
// 舊式 render pass（attachment 在 framebuffer 裡）：還在追蹤的輸出一律當成被讀；次級 command buffer 出現時整個功能停用
// （錄製順序不是執行順序）；B 上 begin 失敗也停用。

constexpr uint32_t kEpLearn = 30;   // 連續乾淨幾次才跳
constexpr uint32_t kEpDead = 120;   // 連續不乾淨幾次之後不再追蹤
constexpr uint32_t kEpSkipCtx = 0xffffffffu;  // Cb::ep_cur：B 不畫這一層

struct EpKey {  // 學到的一個繪圖層（跨 command buffer）
  uint32_t streak = 0, unclean = 0;
  bool bad = false, dead = false, skip = false, logged = false;
  uint64_t rd[8] {};  // 學習期間讀它輸出的候選層的鍵（聯集）
  uint8_t nrd = 0;
  bool rd_over = false;
  uint32_t w = 0, h = 0, natt = 0, occ = 0;
  int fmt = 0;
  uint64_t n_skip = 0;
};
struct EpFr {  // 這條 command buffer 裡的一個候選繪圖層
  uint64_t key = 0;
  Cb *cb = nullptr;
  bool skipped = false, ext = false, storage = false, xcb = false, stale_read = false, rd_over = false;
  uint32_t pend = 0;  // 還沒被蓋掉的輸出數
  uint64_t out[12] {};  // 輸出的影像（結算時放掉還開著的）
  uint8_t nout = 0;
  uint32_t rd[8] {};  // 讀它輸出的候選層（EpFr id）
  uint8_t nrd = 0;
  bool clean = false;
};
struct EpGlobal {
  int on = -1;  // 0 關、1 開
  bool off = false;  // 執行中停用（次級 command buffer、舊式 render pass、B begin 失敗）
  std::unordered_map<uint64_t, EpKey> keys;
  std::unordered_map<uint32_t, EpFr> fr;
  uint32_t next_id = 1;
  uint32_t n_open = 0;  // 還在追蹤的輸出（影像的 ep_w 指著活的 EpFr）
  uint64_t n_pass_skip = 0, n_draw_skip = 0, s_pass_skip = 0, s_draw_skip = 0;
  uint64_t n_fallback = 0, n_learned = 0, n_reads = 0;
  uint32_t logs = 0, rlogs = 0;
};
EpGlobal g_ep;

bool ep_on() {
  if (g_ep.on < 0) {
    const char *e = vcfg("VIPLE_MIRROR_SKIP_OTHER_EYE_PRE");
    g_ep.on = (e && e[0] == '1') ? 1 : 0;
    logfmt("[VIPLE-VR-DUAL] ep-skip: 另一眼的前置繪圖層不在第二張卡畫：%s（VIPLE_MIRROR_SKIP_OTHER_EYE_PRE）", g_ep.on ? "開" : "關");
  }
  return g_ep.on == 1 && !g_ep.off;
}
bool ep_active() { return g_ep.on == 1 && !g_ep.off; }

void ep_disable(const char *why) {
  if (g_ep.on < 0) ep_on();
  if (g_ep.on != 1 || g_ep.off) return;
  g_ep.off = true;
  logfmt("[VIPLE-VR-DUAL] ep-skip: 停用（%s）：之後所有繪圖層 B 照畫", why);
}

EpFr *ep_fr(uint32_t id) {
  if (!id || id == kEpSkipCtx) return nullptr;
  auto it = g_ep.fr.find(id);
  return it == g_ep.fr.end() ? nullptr : &it->second;
}

// 影像不再由某個候選層負責（被蓋掉、換人寫、銷毀）
void ep_release(Img &im) {
  if (!im.ep_w) return;
  if (EpFr *f = ep_fr(im.ep_w); f && f->pend) f->pend--;
  im.ep_w = 0;
  if (g_ep.n_open) g_ep.n_open--;
}

// B 讀到影像 im（還在被某個候選層負責的期間）。reader：讀的人（EpFr id；0＝不是候選層）
void ep_read(uint64_t key, Img &im, Cb *c, uint32_t reader, const char *why) {
  EpFr *f = ep_fr(im.ep_w);
  if (!f) return;
  g_ep.n_reads++;
  if (f->skipped) {
    if (f->stale_read) return;
    f->stale_read = true;
    EpKey &k = g_ep.keys[f->key];
    if (!k.bad) {
      k.bad = true;
      k.skip = false;
      g_ep.n_fallback++;
      logfmt("[VIPLE-VR-DUAL] ep-skip: 安全網：B 跳過的繪圖層（鍵 %016llx，%ux%u fmt=%d，第 %u 次）的輸出 %llx %ux%u fmt=%d 在被蓋掉前被 B 讀了（%s，讀的人 %s）："
             "這一次 B 讀到舊內容，這個繪圖層之後 B 照畫（第 %llu 次改回）",
        (unsigned long long) f->key, k.w, k.h, k.fmt, k.occ, (unsigned long long) key, im.w, im.h, (int) im.format, why, reader ? "候選層" : "其他", (unsigned long long) g_ep.n_fallback);
    }
    return;
  }
  if (reader == im.ep_w) return;  // 自己讀自己（回饋迴圈另外由 LOAD 處理）
  EpFr *r = ep_fr(reader);
  if (r && r->cb == f->cb) {
    for (uint8_t i = 0; i < f->nrd; i++)
      if (f->rd[i] == reader) return;
    if (f->nrd < 8) f->rd[f->nrd++] = reader;
    else f->rd_over = true;
  } else {
    f->ext = true;
  }
  if (g_ep.rlogs < 24 && !g_ep.keys[f->key].logged && g_ep.keys[f->key].streak == 0) {
    g_ep.rlogs++;
    logfmt("[VIPLE-VR-DUAL] ep-skip: 學習：鍵 %016llx 的輸出 %llx %ux%u fmt=%d 被 B 讀（%s，讀的人 %s）", (unsigned long long) f->key, (unsigned long long) key, im.w, im.h, (int) im.format, why,
      r ? (r->cb == f->cb ? "同一條的候選層" : "別條的候選層") : "其他");
  }
  (void) c;
}

uint32_t ep_ctx(const Cb *c) { return c ? c->ep_cur : 0; }

void ep_read_key(Cb *c, uint64_t key, const char *why) {
  if (!g_ep.n_open || !key) return;
  auto it = g.images.find(key);
  if (it == g.images.end() || !it->second.ep_w) return;
  ep_read(key, it->second, c, ep_ctx(c), why);
}

// ---------------------------------------------------------------- 繪圖層

struct EpAtt {
  uint64_t key;
  Img *im;
  const View *v;
  bool load, color, dep, sten;
};

uint64_t ep_mix(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  return h * 0x100000001b3ull;
}

// BeginRendering（vs_rp 之後）。vs_skip：vs_rp 已決定 B 不 begin。回 true＝這一層 B 不 begin（另一眼的前置繪圖層）
bool ep_rp(Cb *c, const VkRenderingInfo *info, bool vs_skip) {
  if (!c) return false;
  c->ep_skip = false;
  if (g_ep.on < 0) ep_on();
  if (!ep_active() || !info) {
    c->ep_cur = 0;
    return false;
  }
  if (vs_skip || !c->b_recording) {
    c->ep_cur = kEpSkipCtx;
    return false;
  }
  c->ep_cur = 0;
  // attachment
  EpAtt at[12];
  int n = 0;
  auto add = [&](VkImageView view, VkAttachmentLoadOp lo, int kind) {  // kind：0 color、1 depth、2 stencil、3 resolve
    if (!view || n >= 12) return;
    const View *v = g.views.get(K(view));
    if (!v) return;
    auto it = g.images.find(K(v->image));
    if (it == g.images.end()) return;
    const bool load = (kind != 3 && lo == VK_ATTACHMENT_LOAD_OP_LOAD) || (info->flags & VK_RENDERING_RESUMING_BIT);
    for (int i = 0; i < n; i++)
      if (at[i].key == it->first) {
        at[i].load = at[i].load || load;
        if (kind == 1) at[i].dep = true;
        if (kind == 2) at[i].sten = true;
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
    if (info->pDepthAttachment->resolveMode != VK_RESOLVE_MODE_NONE) add(info->pDepthAttachment->resolveImageView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 3);
  }
  if (info->pStencilAttachment) add(info->pStencilAttachment->imageView, info->pStencilAttachment->loadOp, 2);
  // 整張蓋掉：不是 LOAD、單層單 mip、renderArea 滿版；有 stencil 的格式要 stencil 也不是 LOAD（沒給 stencil attachment＝保留舊的）
  auto full = [&](const EpAtt &a) {
    const Img &im = *a.im;
    if (a.load || im.layers != 1 || im.mips != 1 || im.depth != 1 || a.v->mip != 0) return false;
    if (info->renderArea.offset.x != 0 || info->renderArea.offset.y != 0 || info->renderArea.extent.width < im.w || info->renderArea.extent.height < im.h) return false;
    if (!a.color && (vs_aspect(im.format) & VK_IMAGE_ASPECT_STENCIL_BIT) && !a.sten) return false;
    if (!a.color && (vs_aspect(im.format) & VK_IMAGE_ASPECT_DEPTH_BIT) && !a.dep) return false;
    return true;
  };
  // 候選：兩張卡都畫、沒有眼別、不是 MVS／query／分段的繪圖層，attachment 都是單層、不是 XR swapchain、不是眼睛貼圖
  bool cand = n > 0 && c->mp_side == 2 && c->mp_tag == 0 && g_mp.mode == 1 && g.out_local && !g.split_off && !g.b_failed && g.dev_b && g_mp.verify != 2 && !c->mvs_split &&
              !c->mvs_tgt && !c->mvs_vma && !c->mvs_vmb && c->q_active == 0 && c->aq.empty() && info->viewMask == 0 && (info->layerCount <= 1) &&
              !(info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT));
  for (int i = 0; i < n && cand; i++) {
    const Img &im = *at[i].im;
    if (im.layers != 1 || im.mvs_eye || im.mp_tag || im.proxy || mp_is_sc(at[i].key) || at[i].v->n != 1) cand = false;
  }
  // 鍵
  uint64_t h = 0xcbf29ce484222325ull;
  for (int i = 0; i < n; i++) h = ep_mix(h, at[i].key ^ ((uint64_t) at[i].load << 1) ^ ((uint64_t) at[i].dep << 2) ^ ((uint64_t) at[i].sten << 3) ^ ((uint64_t) at[i].color << 4));
  h = ep_mix(h, ((uint64_t) info->renderArea.extent.width << 32) | info->renderArea.extent.height);
  uint32_t occ = 0;
  for (uint64_t x : c->ep_h) occ += x == h;
  if (c->ep_h.size() < 4096) c->ep_h.push_back(h);
  const uint64_t key = ep_mix(h, 0x51ed270b27ull + occ);
  EpKey *k = nullptr;
  if (cand) {
    auto kit = g_ep.keys.find(key);
    if (kit == g_ep.keys.end()) {
      if (g_ep.keys.size() >= 4096) cand = false;
      else {
        k = &g_ep.keys[key];
        k->w = info->renderArea.extent.width, k->h = info->renderArea.extent.height, k->natt = (uint32_t) n, k->occ = occ, k->fmt = (int) at[0].im->format;
      }
    } else k = &kit->second;
    if (k && k->dead) cand = false;
  }
  const bool skip = cand && k && k->skip && !k->bad;
  uint32_t id = 0;
  if (cand) {
    id = g_ep.next_id++;
    if (g_ep.next_id == kEpSkipCtx) g_ep.next_id = 1;
    EpFr &f = g_ep.fr[id];
    f.key = key;
    f.cb = c;
    f.skipped = skip;
  }
  // 讀（LOAD／不滿版的寫）：B 照畫才讀得到
  if (!skip)
    for (int i = 0; i < n; i++)
      if (at[i].im->ep_w && !full(at[i])) ep_read(at[i].key, *at[i].im, c, id, "以 LOAD／不滿版當 attachment");
  // 寫：B 照畫的層把輸出換成自己的（候選層）或放掉（不是候選層）；B 跳過的層把輸出標成 stale（B 上還是之前的內容）
  for (int i = 0; i < n; i++) {
    Img &im = *at[i].im;
    if (im.ep_w) {
      EpFr *o = ep_fr(im.ep_w);
      if (o && o->cb != c) {
        if (o->skipped && !o->stale_read) {
          EpKey &ok = g_ep.keys[o->key];
          if (!ok.bad) {
            ok.bad = true;
            ok.skip = false;
            g_ep.n_fallback++;
            logfmt("[VIPLE-VR-DUAL] ep-skip: 安全網：B 跳過的繪圖層（鍵 %016llx）的輸出 %llx 由別條 command buffer 蓋掉（執行順序不確定），之後 B 照畫", (unsigned long long) o->key,
              (unsigned long long) at[i].key);
          }
        }
        o->xcb = true;
      }
      ep_release(im);
    }
    if (cand) {
      EpFr &f = g_ep.fr[id];
      im.ep_w = id;
      f.pend++;
      if (f.nout < 12) f.out[f.nout++] = at[i].key;
      g_ep.n_open++;
    }
  }
  if (!cand) {
    c->ep_cur = 0;
    return false;
  }
  if (skip) {
    c->ep_cur = kEpSkipCtx;
    c->ep_skip = true;
    c->mp_side = 0;
    c->mp_eye_side = false;
    c->rp_eye = false;
    k->n_skip++;
    g_ep.n_pass_skip++;
    return true;
  }
  c->ep_cur = id;
  return false;
}

void ep_end_rp(Cb *c) {
  if (!c) return;
  if (c->ep_skip) g_ep.n_draw_skip += c->mp_draws;
  c->ep_skip = false;
  c->ep_cur = 0;
}

// ---------------------------------------------------------------- descriptor

bool ep_storage_dsl(const DslX *d) {
  if (!d) return false;
  for (auto &x : d->cnt)
    if (x.c && (x.t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || x.t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER || x.t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || x.t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC))
      return true;
  return false;
}

// set 裡所有影像（arena 裡還在的寫入＋即時更新記下來的清單，含深度格式）。fn(影像鍵)
template <class F>
void ep_set_imgs(SetRec &r, F fn) {
  if (r.px && r.dsl) {
    const uint64_t *A = r.px->arena.p;
    for (uint32_t sg = r.head; sg && sg <= r.px->arena.n; sg = (uint32_t) (A[sg - 1] >> 32))
      seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
        if (!desc_is_img(x.type)) return;
        for (uint32_t i = 0; i < x.count; i++) {
          const uint64_t v = q[i * 3 + 1];
          if (!v) continue;
          const View *vw = g.views.get(v);
          if (vw && (vw->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) fn(K(vw->image));
        }
      });
  }
  if (r.imgs)
    for (auto &e : *r.imgs) fn(e.sub.img);
}

// bind_emit 把一筆 set 綁定編給 B 之後。前面繪圖層留下來的（或 B 不畫的這一層裡綁的）不算讀
void ep_bind(Cb *c, const BindRec &r) {
  if (!ep_active() || !c || r.kind != 0) return;
  EpFr *cur = ep_fr(c->ep_cur);
  if (!g_ep.n_open && !cur) return;
  if (c->xfb_rp) {
    // transform feedback 的代用繪圖層：B 沒有附件，fragment 取樣的不算讀；頂點側看得到的影像會影響輸出，照樣算
    for (uint32_t i = 0; i < r.n && i < 8 && r.first + i < c->xfb_sets; i++) {
      if (!r.sets[i]) continue;
      set_pre_imgs(*set_rec(r.sets[i]), [&](uint64_t img) { ep_read_key(c, img, "transform feedback 的頂點側取樣"); });
    }
    return;
  }
  if (c->skip_rp > 0 || c->ep_cur == kEpSkipCtx || (r.bp == VK_PIPELINE_BIND_POINT_GRAPHICS && r.vs_seq != c->vs_seq)) return;
  for (uint32_t i = 0; i < r.n && i < 8; i++) {
    if (!r.sets[i]) continue;
    SetRec &s = *set_rec(r.sets[i]);
    if (cur && ep_storage_dsl(s.dsl)) cur->storage = true;
    if (!g_ep.n_open) continue;
    ep_set_imgs(s, [&](uint64_t key) { ep_read_key(c, key, r.bp == VK_PIPELINE_BIND_POINT_COMPUTE ? "compute 的 descriptor" : "descriptor 取樣"); });
  }
}

// push descriptor（note_push_imgs 之後）
void ep_push(Cb *c) {
  if (!ep_active() || !c || c->ep_cur == kEpSkipCtx || c->skip_rp > 0) return;
  if (EpFr *cur = ep_fr(c->ep_cur); cur && !c->push_stor.empty()) cur->storage = true;
  if (!g_ep.n_open) return;
  for (uint64_t k : c->push_imgs) ep_read_key(c, k, "push descriptor");
  for (auto &s : c->push_stor) ep_read_key(c, s.img, "push descriptor（storage）");
}

// B 照做的 copy／blit／buffer↔image：來源是讀；目的是不滿版的寫（也當讀，保守）
void ep_xfer(Cb *c, VkImage src, VkImage dst) {
  if (!ep_active() || !g_ep.n_open) return;
  if (src) ep_read_key(c, K(src), "copy 的來源");
  if (dst) ep_read_key(c, K(dst), "copy 的目的");
}

// B 照做的 out-of-RP clear：整張（全部 aspect、mip、layer）＝蓋掉，否則當讀
void ep_clear(Cb *c, VkImage img, uint32_t n, const VkImageSubresourceRange *ranges) {
  if (!ep_active() || !g_ep.n_open || !img) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end() || !it->second.ep_w) return;
  Img &im = it->second;
  bool whole = false;
  for (uint32_t i = 0; i < n && ranges; i++) {
    const auto &r = ranges[i];
    if ((r.aspectMask & vs_aspect(im.format)) == vs_aspect(im.format) && r.baseMipLevel == 0 && (r.levelCount == VK_REMAINING_MIP_LEVELS || r.levelCount >= im.mips) && r.baseArrayLayer == 0 &&
        (r.layerCount == VK_REMAINING_ARRAY_LAYERS || r.layerCount >= im.layers))
      whole = true;
  }
  EpFr *o = ep_fr(im.ep_w);
  if (!whole || (o && o->cb != c)) {
    ep_read(K(img), im, c, ep_ctx(c), "clear 不是整張或在別條 command buffer");
    if (o) o->xcb = o->xcb || o->cb != c;
  }
  ep_release(im);
}

// 產生的包裝（GenTx）用到影像：保守當讀
void ep_gen_img(VkImage x) {
  if (!ep_active() || !g_ep.n_open || !x) return;
  ep_read_key(t_vs_c, K(x), "產生的包裝");
}

// 舊式 render pass（vkCmdBeginRenderPass）：attachment 在 framebuffer 裡、這裡不追蹤。B 照畫時保守處理：
// 所有還在追蹤的輸出都當成被讀了（學習中的層不乾淨、跳過的層改回）。2026-12-09 host 的桌球在第 60 幀左右用到過
void ep_legacy_rp(Cb *c) {
  if (!ep_active() || !c || !c->b_recording || !g_ep.n_open) return;
  std::vector<std::pair<uint64_t, uint32_t>> v;
  for (auto &kv : g_ep.fr)
    for (uint8_t i = 0; i < kv.second.nout; i++) v.push_back({kv.second.out[i], kv.first});
  for (auto &x : v) {
    auto it = g.images.find(x.first);
    if (it != g.images.end() && it->second.ep_w == x.second) ep_read(x.first, it->second, c, 0, "舊式 render pass（attachment 不明）");
  }
}

void ep_image_gone(Img &im) {
  if (im.ep_w) ep_release(im);
}

// ---------------------------------------------------------------- 結算（command buffer 結束）

void ep_cb_close(Cb *c, bool ended) {
  if (g_ep.on != 1 || !c) return;
  c->ep_h.clear();
  c->ep_cur = 0;
  c->ep_skip = false;
  if (g_ep.fr.empty()) return;
  std::vector<uint32_t> ids;
  for (auto &kv : g_ep.fr)
    if (kv.second.cb == c) ids.push_back(kv.first);
  if (ids.empty()) return;
  // 還開著的輸出：放掉（之後的讀不再算到這一層頭上）
  for (uint32_t id : ids) {
    EpFr &f = g_ep.fr[id];
    if (!f.pend) continue;
    for (uint8_t i = 0; i < f.nout; i++) {
      auto it = g.images.find(f.out[i]);
      if (it != g.images.end() && it->second.ep_w == id) {
        it->second.ep_w = 0;
        if (g_ep.n_open) g_ep.n_open--;
      }
    }
  }
  // 乾淨：B 照畫、輸出都在同一條裡被蓋掉、沒有其他人讀、沒有 storage；讀它的候選層也要乾淨（不動點）
  for (uint32_t id : ids) {
    EpFr &f = g_ep.fr[id];
    f.clean = ended && !f.skipped && !f.pend && !f.ext && !f.storage && !f.xcb && !f.rd_over;
  }
  for (bool ch = true; ch;) {
    ch = false;
    for (uint32_t id : ids) {
      EpFr &f = g_ep.fr[id];
      if (!f.clean) continue;
      for (uint8_t i = 0; i < f.nrd; i++) {
        EpFr *r = ep_fr(f.rd[i]);
        if (!r || r->cb != c || !(r->clean || r->skipped)) {
          f.clean = false;
          ch = true;
          break;
        }
      }
    }
  }
  // 偵錯：前幾條有好幾個候選層的 command buffer，逐層印結算結果（第 2000 條之後再印一次，看穩定之後的樣子）
  static uint32_t ncb = 0, nlog = 0;
  ncb++;
  if (ids.size() >= 3 && (nlog < 3 || (ncb >= 2000 && nlog < 5))) {
    nlog++;
    std::sort(ids.begin(), ids.end());
    for (uint32_t id : ids) {
      EpFr &f = g_ep.fr[id];
      const EpKey &k = g_ep.keys[f.key];
      logfmt("[VIPLE-VR-DUAL] ep-skip: 結算（第 %u 條 cb）id=%u 鍵 %016llx %ux%u fmt=%d 第 %u 次：跳過=%d 乾淨=%d 未蓋掉=%u 其他人讀=%d storage=%d 別條蓋=%d 讀者=%u%s 連續=%u", ncb, id, (unsigned long long) f.key, k.w,
        k.h, k.fmt, k.occ, (int) f.skipped, (int) f.clean, f.pend, (int) f.ext, (int) f.storage, (int) f.xcb, (unsigned) f.nrd, f.rd_over ? "+" : "", k.streak);
    }
  }
  std::vector<uint64_t> seen;
  for (uint32_t id : ids) {
    EpFr &f = g_ep.fr[id];
    EpKey &k = g_ep.keys[f.key];
    seen.push_back(f.key);
    if (f.skipped) {
      if ((f.pend || !ended) && !k.bad) {
        k.bad = true;
        k.skip = false;
        g_ep.n_fallback++;
        logfmt("[VIPLE-VR-DUAL] ep-skip: 安全網：B 跳過的繪圖層（鍵 %016llx %ux%u）的輸出到 command buffer 結束都沒被蓋掉，之後 B 照畫", (unsigned long long) f.key, k.w, k.h);
      }
      continue;
    }
    if (f.clean) {
      k.streak++;
      k.unclean = 0;
      for (uint8_t i = 0; i < f.nrd; i++) {
        EpFr *r = ep_fr(f.rd[i]);
        if (!r) continue;
        bool have = false;
        for (uint8_t j = 0; j < k.nrd; j++) have = have || k.rd[j] == r->key;
        if (!have) {
          if (k.nrd < 8) k.rd[k.nrd++] = r->key;
          else k.rd_over = true;
        }
      }
    } else {
      k.streak = 0;
      if (++k.unclean >= kEpDead && !k.dead) k.dead = true;
    }
  }
  // 跳哪些：連續乾淨夠久（或已經在跳）、沒出過事，而且學到的讀者也都在跳的集合裡
  for (uint64_t kk : seen) {
    EpKey &k = g_ep.keys[kk];
    const bool want = !k.bad && !k.dead && !k.rd_over && (k.skip || k.streak >= kEpLearn);
    k.skip = want;
  }
  for (bool ch = true; ch;) {
    ch = false;
    for (uint64_t kk : seen) {
      EpKey &k = g_ep.keys[kk];
      if (!k.skip) continue;
      for (uint8_t i = 0; i < k.nrd; i++) {
        auto it = g_ep.keys.find(k.rd[i]);
        if (it == g_ep.keys.end() || !it->second.skip || it->second.bad) {
          k.skip = false;
          ch = true;
          break;
        }
      }
    }
  }
  for (uint64_t kk : seen) {
    EpKey &k = g_ep.keys[kk];
    if (k.skip && !k.logged) {
      k.logged = true;
      g_ep.n_learned++;
      char b[400];
      int o = snprintf(b, sizeof b, "[VIPLE-VR-DUAL] ep-skip: 學到：鍵 %016llx（%ux%u fmt=%d %u 個 attachment，這條 command buffer 裡同樣 attachment 的第 %u 次）連續 %u 次 B 讀不到它的輸出，之後 B 跳過；讀者 %u 個：",
        (unsigned long long) kk, k.w, k.h, k.fmt, k.natt, k.occ, k.streak, (unsigned) k.nrd);
      for (uint8_t i = 0; i < k.nrd && o < (int) sizeof b - 20; i++) o += snprintf(b + o, sizeof b - o, " %016llx", (unsigned long long) k.rd[i]);
      logf(b);
    }
  }
  for (uint32_t id : ids) g_ep.fr.erase(id);
}

// MP-STAT 每 5 秒一次
void ep_stats(double df) {
  if (g_ep.on != 1) return;
  const double d = df > 0 ? df : 1.0;
  uint32_t nk = 0, nskip = 0, nbad = 0, ndead = 0;
  for (auto &kv : g_ep.keys) {
    nk++;
    nskip += kv.second.skip;
    nbad += kv.second.bad;
    ndead += kv.second.dead;
  }
  logfmt("[VIPLE-VR-DUAL] ep-skip%s: B 跳過的繪圖層 %.2f/frame、draw %.1f/frame｜鍵 %u 個（跳 %u、改回 %u、不追蹤 %u）安全網改回累計 %llu｜追蹤中的輸出 %u、讀事件累計 %llu", g_ep.off ? "（已停用）" : "",
    (g_ep.n_pass_skip - g_ep.s_pass_skip) / d, (g_ep.n_draw_skip - g_ep.s_draw_skip) / d, nk, nskip, nbad, ndead, (unsigned long long) g_ep.n_fallback, g_ep.n_open, (unsigned long long) g_ep.n_reads);
  g_ep.s_pass_skip = g_ep.n_pass_skip;
  g_ep.s_draw_skip = g_ep.n_draw_skip;
}
