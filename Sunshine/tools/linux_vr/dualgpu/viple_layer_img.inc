// SPDX-License-Identifier: GPL-3.0-only
// 第 2a 階段：影像裡「哪一塊只有一張卡的內容是對的」。每張影像一份矩形清單，按 (mip, 片) 分開記（片＝array layer，3D 影像是深度）；
// 沒列到的地方兩張卡都有。眼睛 RT 還沒被 copy／blit 寫過時用預設：左半屬於 A、右半屬於 B，每個 mip、每一層都是。
//   - 繪圖、compute 只改「真的會寫到的範圍」，而且不會把別處（或沒蓋到的像素）的標記清掉，見 img_touch()。
//   - copy／blit／resolve 的每一個 region、每一層各自把來源的矩形換算到目的端；目的端原來的矩形在那個範圍內作廢。
//   - 清除影像 → 清除範圍回到預設（兩張卡都清過，從哪一張讀都對；之後不管用什麼方式寫入，預設也是對的）。
// 這份表在錄製時更新（和第 1c 階段一樣是錄製當下的近似；同一張影像在多條執行緒交錯錄製時不保證）。
// 矩形沒有上限、不會丟掉任何一塊：變多時把同一張卡、相鄰的合併（img_compact）。
constexpr uint32_t kImgCompactAt = 256;

struct FmtInfo {
  uint8_t bytes = 0, bw = 1, bh = 1;  // 一個區塊幾個位元組、區塊的寬高（texel）
};
FmtInfo fmt_info(VkFormat f, VkImageAspectFlags asp) {
  if (asp == VK_IMAGE_ASPECT_STENCIL_BIT) return {1, 1, 1};
  if (asp == VK_IMAGE_ASPECT_DEPTH_BIT) {
    if (f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D16_UNORM_S8_UINT) return {2, 1, 1};
    return {4, 1, 1};
  }
  switch (f) {
#include "viple_fmt_gen.inc"
    default: return {};
  }
}

uint32_t img_slices(const Img &im, uint32_t mip) { return im.depth > 1 ? std::max(1u, im.depth >> mip) : std::max(1u, im.layers); }

bool img_default_split(const Img &im) { return !im.own_known && s1_is_eye_rt(im); }

// 還在用預設的眼睛 RT 要改其中一塊時，先把預設展開成矩形
void img_expand(Img &im) {
  if (im.own_known) return;
  bool eye = s1_is_eye_rt(im);
  im.own_known = true;
  im.rects.clear();
  if (!eye) return;
  for (uint32_t m = 0; m < std::max(1u, im.mips); m++) {
    int32_t w = (int32_t) std::max(1u, im.w >> m), h = (int32_t) std::max(1u, im.h >> m), mid = (int32_t) ((im.w / 2) >> m);
    for (uint32_t l = 0; l < img_slices(im, m); l++) {
      im.rects.push_back({m, l, 0, 0, mid, h, OWN_A});
      im.rects.push_back({m, l, mid, 0, w, h, OWN_B});
    }
  }
}

// 合併：每個 (mip, 片) 依 y 的邊界切成橫條，橫條裡相鄰、同一張卡的接起來，上下相同的橫條再疊起來
void img_compact(Img &im) {
  std::map<std::pair<uint32_t, uint32_t>, std::vector<ImgRect>> by;
  for (auto &r : im.rects) by[{r.mip, r.layer}].push_back(r);
  im.rects.clear();
  for (auto &kv : by) {
    auto &v = kv.second;
    std::sort(v.begin(), v.end(), [](const ImgRect &a, const ImgRect &b) { return a.y0 < b.y0; });
    std::vector<int32_t> ys;
    for (auto &r : v) ys.push_back(r.y0), ys.push_back(r.y1);
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    struct Sp {
      int32_t a, b;
      uint8_t o;
      bool operator==(const Sp &x) const { return a == x.a && b == x.b && o == x.o; }
    };
    std::vector<Sp> prev, cur;
    std::vector<size_t> act;  // 目前這一橫條用到的矩形
    size_t next = 0;
    int32_t py0 = 0;
    auto flush = [&](int32_t y1) {
      for (auto &p : prev) im.rects.push_back({kv.first.first, kv.first.second, p.a, py0, p.b, y1, p.o});
    };
    for (size_t k = 0; k + 1 < ys.size(); k++) {
      while (next < v.size() && v[next].y0 <= ys[k]) act.push_back(next++);
      std::erase_if(act, [&](size_t i) { return v[i].y1 <= ys[k]; });
      cur.clear();
      for (size_t i : act) cur.push_back({v[i].x0, v[i].x1, v[i].own});
      std::sort(cur.begin(), cur.end(), [](const Sp &a, const Sp &b) { return a.a < b.a; });
      size_t w = 0;
      for (auto &p : cur) {
        if (w && cur[w - 1].o == p.o && cur[w - 1].b == p.a) cur[w - 1].b = p.b;
        else cur[w++] = p;
      }
      cur.resize(w);
      if (cur == prev) continue;
      flush(ys[k]);
      prev = cur, py0 = ys[k];
    }
    if (!ys.empty()) flush(ys.back());
  }
  im.rect_lim = std::max(kImgCompactAt, (uint32_t) im.rects.size() * 2);
  g.img_rect_max = std::max<uint64_t>(g.img_rect_max, im.rects.size());
  g.img_compacts++;
}

void img_rect_set(Img &im, ImgRect r) {
  if (r.x1 <= r.x0 || r.y1 <= r.y0) return;
  size_t w = 0;  // 就地縮：沒碰到的留在原位，被切開的剩餘部分接在後面
  const size_t n = im.rects.size();
  std::vector<ImgRect> cut;
  for (size_t i = 0; i < n; i++) {
    const ImgRect o = im.rects[i];
    if (o.mip != r.mip || o.layer != r.layer || o.x1 <= r.x0 || o.x0 >= r.x1 || o.y1 <= r.y0 || o.y0 >= r.y1) {
      im.rects[w++] = o;
      continue;
    }
    auto add = [&](int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
      if (x1 > x0 && y1 > y0) cut.push_back({o.mip, o.layer, x0, y0, x1, y1, o.own});
    };
    int32_t ya = std::max(o.y0, r.y0), yb = std::min(o.y1, r.y1);
    add(o.x0, o.y0, o.x1, ya);
    add(o.x0, yb, o.x1, o.y1);
    add(o.x0, ya, std::min(o.x1, r.x0), yb);
    add(std::max(o.x0, r.x1), ya, o.x1, yb);
  }
  im.rects.resize(w);
  im.rects.insert(im.rects.end(), cut.begin(), cut.end());
  if (r.own == OWN_A || r.own == OWN_B) im.rects.push_back(r);
  if (im.rects.size() > im.rect_lim) img_compact(im);
}

// 列出某個 mip／layer 裡和 [x0,x1)×[y0,y1) 相交的單邊矩形
std::vector<ImgRect> img_rects(const Img &im, uint32_t mip, uint32_t layer, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
  std::vector<ImgRect> out;
  if (g.split_off || g.b_failed) return out;  // 單卡直通：整張都在第一張卡
  auto add = [&](ImgRect r) {
    r.x0 = std::max(r.x0, x0), r.x1 = std::min(r.x1, x1), r.y0 = std::max(r.y0, y0), r.y1 = std::min(r.y1, y1);
    if (r.x1 > r.x0 && r.y1 > r.y0) out.push_back(r);
  };
  if (img_default_split(im)) {
    int32_t w = (int32_t) std::max(1u, im.w >> mip), h = (int32_t) std::max(1u, im.h >> mip), mid = (int32_t) ((im.w / 2) >> mip);
    if (g.verify) add({mip, layer, 0, 0, w, h, (uint8_t) (g.verify == 2 ? OWN_B : OWN_A)});
    else add({mip, layer, 0, 0, mid, h, OWN_A}), add({mip, layer, mid, 0, w, h, OWN_B});
    return out;
  }
  for (auto &r : im.rects)
    if (r.mip == mip && r.layer == layer) add(r);
  return out;
}

// 某個 mip／片回到預設：眼睛 RT＝左半 A、右半 B；其他影像＝兩邊都有
void img_default_sub(Img &im, uint32_t mip, uint32_t nm, uint32_t base, uint32_t n) {
  if (!im.own_known) return;
  const uint32_t mips = std::max(1u, im.mips);
  if (nm == VK_REMAINING_MIP_LEVELS || mip + nm > mips) nm = mips > mip ? mips - mip : 0;
  const bool eye = s1_is_eye_rt(im);
  if (mip == 0 && nm == mips && base == 0 && n >= img_slices(im, 0)) {
    im.rects.clear();
    im.own_known = !eye;
    return;
  }
  if (!eye && im.rects.empty()) return;
  for (uint32_t m = mip; m < mip + nm; m++) {
    const uint32_t ns = img_slices(im, m), e = n == VK_REMAINING_ARRAY_LAYERS ? ns : std::min(ns, base + n);
    const int32_t w = (int32_t) std::max(1u, im.w >> m), h = (int32_t) std::max(1u, im.h >> m), mid = (int32_t) ((im.w / 2) >> m);
    for (uint32_t l = base; l < e; l++) {
      img_rect_set(im, {m, l, 0, 0, w, h, OWN_BOTH});
      if (eye) img_rect_set(im, {m, l, 0, 0, mid, h, OWN_A}), img_rect_set(im, {m, l, mid, 0, w, h, OWN_B});
    }
  }
}
void img_cleared(VkImage img, uint32_t n, const VkImageSubresourceRange *r) {
  if (!g.out_local) return;
  auto it = g.images.find(K(img));
  if (it == g.images.end()) return;
  if (it->second.eye_scratch) cs_scratch_gone(it->second);
  if (!it->second.own_known) return;
  const bool vol = it->second.depth > 1;  // 3D 影像只有一個 array layer，清除的是整個深度
  for (uint32_t i = 0; r && i < n; i++) img_default_sub(it->second, r[i].baseMipLevel, r[i].levelCount, vol ? 0 : r[i].baseArrayLayer, vol ? VK_REMAINING_ARRAY_LAYERS : r[i].layerCount);
}

// 影像的一塊被繪圖或 compute 寫到。寫到的像素、沒蓋到的像素（三角形外面、alpha 丟掉的）都要從對的卡讀：
//   - 不是眼睛尺寸的影像：兩張卡都畫同一份。原來標「只有某張卡對」的地方，那張卡上蓋到沒蓋到都還是對的 → 標記不動。
//   - 眼睛尺寸、只在一張卡畫（side 0／1）→ 那一塊屬於那張卡。
//   - 眼睛尺寸、兩張卡都畫：來源有眼睛畫面時，每張卡只有自己那一半對 → 左右各半；否則原來的標記留著，沒標記的地方左右各半。
void img_touch(Img &im, const ImgSub &s, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int side, bool eye_in) {
  if (!im.own_known || !s1_is_eye_rt(im)) return;
  const uint32_t m = s.mip, ns = img_slices(im, m), e = s.n == VK_REMAINING_ARRAY_LAYERS ? ns : std::min(ns, s.base + s.n);
  const int32_t mid = (int32_t) ((im.w / 2) >> m);
  x0 = std::max(x0, 0), y0 = std::max(y0, 0), x1 = std::min(x1, (int32_t) std::max(1u, im.w >> m)), y1 = std::min(y1, (int32_t) std::max(1u, im.h >> m));
  if (x1 <= x0 || y1 <= y0) return;
  for (uint32_t l = s.base; l < e; l++) {
    if (side != 2 && !g.verify) {
      img_rect_set(im, {m, l, x0, y0, x1, y1, (uint8_t) (side ? OWN_B : OWN_A)});
      continue;
    }
    auto keep = eye_in ? std::vector<ImgRect> {} : img_rects(im, m, l, x0, y0, x1, y1);
    img_rect_set(im, {m, l, x0, y0, std::min(x1, mid), y1, OWN_A});
    img_rect_set(im, {m, l, std::max(x0, mid), y0, x1, y1, OWN_B});
    for (auto &k : keep) img_rect_set(im, k);
  }
}

// 這一層繪圖要寫進的影像裡，哪些現在不是預設狀態：有 draw 才改（只開了繪圖、沒畫東西的不動）
void img_note_att(Cb *c, VkImageView v, bool clear, const VkRect2D &a) {
  auto vt = v ? g.views.find(K(v)) : g.views.end();
  if (vt == g.views.end()) return;
  auto im = g.images.find(K(vt->second.image));
  if (im == g.images.end() || !im->second.own_known) return;
  Img &I = im->second;
  const ImgSub s = vt->second.ref();
  if (clear) {  // 整塊清除：兩張卡都清過
    const bool all = a.offset.x <= 0 && a.offset.y <= 0 && a.extent.width >= std::max(1u, I.w >> s.mip) && a.extent.height >= std::max(1u, I.h >> s.mip);
    if (all) img_default_sub(I, s.mip, 1, s.base, s.n);
    else
      for (uint32_t l = s.base; l < s.base + std::min(s.n, img_slices(I, s.mip)); l++)
        img_rect_set(I, {s.mip, l, a.offset.x, a.offset.y, a.offset.x + (int32_t) a.extent.width, a.offset.y + (int32_t) a.extent.height, OWN_BOTH});
    if (!I.own_known) return;
  }
  if (s1_is_eye_rt(I)) c->att_pend.push_back(s);
}
// resolve attachment：這一層結束時整塊從來源拷過去
void img_note_resolve(Cb *c, const VkRenderingAttachmentInfo &a, VkImageAspectFlags asp) {
  auto s = g.views.find(K(a.imageView)), d = g.views.find(K(a.resolveImageView));
  if (s == g.views.end() || d == g.views.end()) return;
  auto is = g.images.find(K(s->second.image)), id = g.images.find(K(d->second.image));
  if (is == g.images.end() || id == g.images.end()) return;
  if (is->second.own_known || id->second.own_known || s1_is_eye_rt(is->second) != s1_is_eye_rt(id->second)) c->res_pend.push_back({K(a.imageView), K(a.resolveImageView), asp});
}
void img_apply_resolves(Cb *c) {
  for (auto &r : c->res_pend) {
    auto s = g.views.find(r.src), d = g.views.find(r.dst);
    if (s == g.views.end() || d == g.views.end()) continue;
    const VkRect2D &a = c->rp_area;
    VkOffset3D o {a.offset.x, a.offset.y, 0}, e {a.offset.x + (int32_t) a.extent.width, a.offset.y + (int32_t) a.extent.height, 1};
    img_note_copy(s->second.image, d->second.image, {r.asp, s->second.mip, s->second.base, s->second.n}, {r.asp, d->second.mip, d->second.base, d->second.n}, o, e, o, e);
  }
  c->res_pend.clear();
}

// 綁著的來源裡有沒有眼睛畫面
bool samples_eye(Cb *c, bool compute) {
  auto eye = [&](uint64_t id) {
    auto im = g.images.find(id);
    return im != g.images.end() && s1_is_eye_rt(im->second);
  };
  bool found = false;
  for (VkDescriptorSet s : compute ? c->csets : c->gsets)
    set_each_img(s, [&](bool st, const ImgSub &x) { found = found || (!st && eye(x.img)); });
  if (found) return true;
  for (uint64_t id : c->push_imgs)
    if (eye(id)) return true;
  return false;
}
// 這一筆 draw 會寫到的範圍（viewport ∩ scissor ∩ renderArea；沒有動態 viewport 時用整個 render area）
void img_draw_rect(Cb *c, int32_t &x0, int32_t &y0, int32_t &x1, int32_t &y1) {
  x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
  const VkRect2D &ra = c->rp_area;
  const int32_t ax1 = ra.offset.x + (int32_t) ra.extent.width, ay1 = ra.offset.y + (int32_t) ra.extent.height;
  for (uint32_t i = 0; i < c->nvp; i++) {
    const VkViewport &v = c->vps[i];
    float l = v.x, r = v.x + v.width, t = std::min(v.y, v.y + v.height), b = std::max(v.y, v.y + v.height);
    if (i < c->nsc) {
      const VkRect2D &s = c->scissors[i];
      l = std::max(l, (float) s.offset.x), r = std::min(r, (float) s.offset.x + (float) s.extent.width);
      t = std::max(t, (float) s.offset.y), b = std::min(b, (float) s.offset.y + (float) s.extent.height);
    }
    if (r <= l || b <= t) continue;
    l = std::max(l, -1e6f), t = std::max(t, -1e6f), r = std::min(r, 1e6f), b = std::min(b, 1e6f);
    x0 = std::min(x0, (int32_t) std::floor(l)), x1 = std::max(x1, (int32_t) std::ceil(r)), y0 = std::min(y0, (int32_t) std::floor(t)), y1 = std::max(y1, (int32_t) std::ceil(b));
  }
  if (!c->nvp) x0 = ra.offset.x, x1 = ax1, y0 = ra.offset.y, y1 = ay1;
  x0 = std::max(x0, ra.offset.x), y0 = std::max(y0, ra.offset.y), x1 = std::min(x1, ax1), y1 = std::min(y1, ay1);
}
void img_draw_mark(Cb *c, int side) {
  int32_t x0, y0, x1, y1;
  img_draw_rect(c, x0, y0, x1, y1);
  const bool ei = side == 2 && samples_eye(c, false);
  const int32_t k[6] = {x0, y0, x1, y1, side, ei};
  if (!std::memcmp(k, c->att_last, sizeof k)) return;  // 和上一次 draw 同一塊
  std::memcpy(c->att_last, k, sizeof k);
  for (auto &s : c->att_pend)
    if (auto im = g.images.find(s.img); im != g.images.end()) img_touch(im->second, s, x0, y0, x1, y1, side, ei);
}
// §SBS-ISR：夾成兩半的 draw——左半只有 A 寫、右半只有 B 寫（同眼睛 RT 的預設歸屬）
void img_draw_mark_halves(Cb *c) {
  int32_t x0, y0, x1, y1;
  img_draw_rect(c, x0, y0, x1, y1);
  const int32_t mid = (int32_t) (c->render_w / 2);
  const int32_t k[6] = {x0, y0, x1, y1, 3, 0};  // side=3：和一般 draw 的快取鍵分開
  if (!std::memcmp(k, c->att_last, sizeof k)) return;
  std::memcpy(c->att_last, k, sizeof k);
  for (auto &s : c->att_pend)
    if (auto im = g.images.find(s.img); im != g.images.end()) {
      if (x0 < mid) img_touch(im->second, s, x0, y0, std::min(x1, mid), y1, 0, false);
      if (x1 > mid) img_touch(im->second, s, std::max(x0, mid), y0, x1, y1, 1, false);
    }
}
// compute 寫入：看不出寫到哪裡。沒有標記的地方左右各半（兩張卡都有，從哪張讀都對），原來的標記一律留著並計數；
// 分眼 compute 寫到非並排眼圖的暫存圖時標成「本卡自用、不同步」，不能依中線切。
// eye 是 §SBS-CS-SPLIT 的分法；§EYE-INTER 的 compute 節點（eye＝2 時）在 ei_dispatch 裡判斷，
// 回傳值是兩者合併之後這一筆真正該給哪張卡（SBS 的不被覆寫）。暫存圖標記只看 SBS 的 eye，不看合併值。
int img_note_dispatch(Cb *c, int eye, int kind, uint32_t gx, uint32_t gy, uint32_t gz) {
  if (!g.out_local || !c) return eye;
  uint32_t set_mask = 0;
  bool has_mask = false;
  if (c->cs_pipe) {
    if (auto pi = g.cs_pipes.find(K(c->cs_pipe)); pi != g.cs_pipes.end() && pi->second.mod_ok) {
      set_mask = pi->second.set_mask;
      has_mask = true;
    }
  }
  const int ei_eye = ei_dispatch(c, has_mask ? set_mask : 0xffu, kind, gx, gy, gz, eye);  // §EYE-INTER
  auto one = [&](const ImgSub &s) {
    auto im = g.images.find(s.img);
    if (im == g.images.end()) return;
    if (!s1_is_eye_rt(im->second)) {
      if (eye == 0 || eye == 1) cs_mark_scratch_img(im->second, K(c->cs_pipe));
      else if (im->second.eye_scratch) cs_scratch_gone(im->second);
      return;
    }
    if (!im->second.own_known) return;
    g.img_cs_keep++;
    for (uint32_t m = s.mip; m < s.mip + std::max(1u, std::min(s.nm, im->second.mips)); m++) {
      const int32_t mid = (int32_t) ((im->second.w / 2) >> m);
      img_touch(im->second, {s.img, m, 1, s.base, s.n}, eye == 1 ? mid : 0, 0, eye == 0 ? mid : INT32_MAX, INT32_MAX, eye, false);
    }
  };
  for (uint32_t si = 0; si < 8; si++) {
    if (has_mask && !(set_mask & (1u << si))) continue;
    set_each_img(c->csets[si], [&](bool st, const ImgSub &x) {
      if (st) one(x);
    });
  }
  for (auto &s : c->push_stor) one(s);
  return eye != 2 ? eye : ei_eye;
}

// copy／blit／resolve 的一個 region。座標是各自 mip 的 texel；blit 可以縮放、翻轉。
void img_note_copy(VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, VkOffset3D s0, VkOffset3D s1, VkOffset3D d0, VkOffset3D d1) {
  if (!g.out_local) return;
  auto is = g.images.find(K(src)), id = g.images.find(K(dst));
  if (is == g.images.end() || id == g.images.end() || s1.x == s0.x || s1.y == s0.y) return;
  Img &D = id->second;
  // 來源、目的各有幾片（3D 影像的片由 z 決定）；縮放深度的 blit 取最近的那一片
  auto span = [](const Img &im, const VkImageSubresourceLayers &sl, int32_t z0, int32_t z1, uint32_t *base, uint32_t *n) {
    if (im.depth > 1) *base = (uint32_t) std::min(z0, z1), *n = (uint32_t) std::abs(z1 - z0);
    else *base = sl.baseArrayLayer, *n = sl.layerCount == VK_REMAINING_ARRAY_LAYERS ? std::max(1u, im.layers) - sl.baseArrayLayer : sl.layerCount;
  };
  uint32_t sb, sn, db, dn;
  span(is->second, ss, s0.z, s1.z, &sb, &sn);
  span(D, ds, d0.z, d1.z, &db, &dn);
  if (is->second.depth <= 1 && D.depth <= 1) dn = sn = std::min(sn, dn);
  if (!sn || !dn) return;
  const bool zflip = is->second.depth > 1 && D.depth > 1 && (s1.z < s0.z) != (d1.z < d0.z);
  const int32_t dx0 = std::min(d0.x, d1.x), dx1 = std::max(d0.x, d1.x), dy0 = std::min(d0.y, d1.y), dy1 = std::max(d0.y, d1.y);
  // 整數換算（1:1 的拷貝一定剛好）：低的一端捨去、高的一端進位
  auto map1 = [](int32_t v, int32_t a0, int32_t a1, int32_t b0, int32_t b1, bool up) {
    int64_t num = (int64_t) (v - a0) * (b1 - b0), den = a1 - a0;
    if (den < 0) num = -num, den = -den;
    int64_t q = num / den, r = num % den;
    if (r < 0) q--, r += den;
    return (int32_t) (b0 + q + (up && r ? 1 : 0));
  };
  auto span1 = [&](int32_t p, int32_t q, int32_t a0, int32_t a1, int32_t b0, int32_t b1, int32_t *lo, int32_t *hi) {
    if ((a1 < a0) != (b1 < b0)) std::swap(p, q);
    *lo = map1(p, a0, a1, b0, b1, false), *hi = map1(q, a0, a1, b0, b1, true);
  };
  for (uint32_t l = 0; l < dn; l++) {
    uint32_t k = (uint32_t) (((uint64_t) l * 2 + 1) * sn / (dn * 2ull));
    if (zflip) k = sn - 1 - k;
    auto rs = img_rects(is->second, ss.mipLevel, sb + k, std::min(s0.x, s1.x), std::min(s0.y, s1.y), std::max(s0.x, s1.x), std::max(s0.y, s1.y));
    if (rs.empty() && D.own_known && D.rects.empty()) continue;  // 兩邊都乾淨，什麼都不用記
    if (rs.empty() && !D.own_known && !s1_is_eye_rt(D)) continue;
    img_expand(D);
    img_rect_set(D, {ds.mipLevel, db + l, dx0, dy0, dx1, dy1, OWN_BOTH});
    for (auto &r : rs) {
      int32_t a, b, c, e;
      span1(r.x0, r.x1, s0.x, s1.x, d0.x, d1.x, &a, &b);
      span1(r.y0, r.y1, s0.y, s1.y, d0.y, d1.y, &c, &e);
      img_rect_set(D, {ds.mipLevel, db + l, a, c, b, e, r.own});
    }
  }
}
// image copy 的 extent 在來源和目的的 texel 大小可以不同（壓縮格式對非壓縮格式）
void img_note_copy_ext(VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, VkOffset3D so, VkOffset3D dof, VkExtent3D e) {
  auto is = g.images.find(K(src)), id = g.images.find(K(dst));
  if (is == g.images.end() || id == g.images.end()) return;
  FmtInfo fs = fmt_info(is->second.format, 0), fd = fmt_info(id->second.format, 0);
  int32_t ew = (int32_t) e.width, eh = (int32_t) e.height, dw = ew, dh = eh;
  if (fs.bytes && fd.bytes) dw = (ew + fs.bw - 1) / fs.bw * fd.bw, dh = (eh + fs.bh - 1) / fs.bh * fd.bh;
  // 3D 影像和陣列互拷時，片數由 3D 那一邊的深度或陣列那一邊的 layerCount 決定，兩者相等
  const int32_t nz = is->second.depth > 1 || id->second.depth > 1 ? (int32_t) std::max(1u, e.depth) : 1;
  img_note_copy(src, dst, ss, ds, so, {so.x + ew, so.y + eh, so.z + nz}, dof, {dof.x + dw, dof.y + dh, dof.z + nz});
}

// 影像拷到 buffer：照矩形清單把每一列拆成「只有 A 對」「只有 B 對」「兩邊都有」的段
void s1b_note_i2b_one(VkCommandBuffer cb, VkImage src, VkBuffer dst, VkDeviceSize boff, uint32_t row_len, uint32_t img_h, VkOffset3D o, VkExtent3D e, const VkImageSubresourceLayers &sub) {
  if (!g.out_local) return;
  auto ii = g.images.find(K(src));
  if (ii == g.images.end()) return;
  const Img &im = ii->second;
  FmtInfo f = fmt_info(im.format, sub.aspectMask);
  if (!f.bytes) {
    // 不認得的格式：算不出範圍，從這裡到 buffer 結尾都當成 GPU 寫過、兩邊都有
    if (g.fmt_unknown++ < 4) logfmt("影像拷到 buffer：不認得格式 %d 的大小，整段到 buffer 結尾都當成要讀回", (int) im.format);
    s1b_add(cb, dst, boff, VK_WHOLE_SIZE, OWN_BOTH);
    return;
  }
  auto up = [](uint32_t v, uint32_t d) { return (v + d - 1) / d; };
  const uint32_t rl = up(row_len ? row_len : e.width, f.bw), ih = up(img_h ? img_h : e.height, f.bh), nbw = up(e.width, f.bw), nbh = up(e.height, f.bh);
  const uint32_t nlay = sub.layerCount == VK_REMAINING_ARRAY_LAYERS ? std::max(1u, im.layers) - sub.baseArrayLayer : std::max(1u, sub.layerCount);
  const uint32_t dep = std::max(1u, e.depth);
  for (uint32_t z = 0; z < nlay * dep; z++) {
    const VkDeviceSize lay = boff + (VkDeviceSize) z * ih * rl * f.bytes;
    auto rs = img_rects(im, sub.mipLevel, im.depth > 1 ? (uint32_t) o.z + z : sub.baseArrayLayer + z, o.x, o.y, o.x + (int32_t) e.width, o.y + (int32_t) e.height);
    if (rs.empty()) {
      if (rl == nbw) s1b_add(cb, dst, lay, (VkDeviceSize) nbh * rl * f.bytes, OWN_BOTH);
      else
        for (uint32_t y = 0; y < nbh; y++) s1b_add(cb, dst, lay + (VkDeviceSize) y * rl * f.bytes, (VkDeviceSize) nbw * f.bytes, OWN_BOTH);
      continue;
    }
    // 依 y 的邊界切成幾段，每段裡每一列的左右分布都一樣
    std::vector<uint32_t> ys {0, nbh};
    for (auto &r : rs) ys.push_back((uint32_t) (r.y0 - o.y) / f.bh), ys.push_back(up((uint32_t) (r.y1 - o.y), f.bh));
    std::sort(ys.begin(), ys.end());
    for (size_t k = 0; k + 1 < ys.size(); k++) {
      if (ys[k] >= ys[k + 1] || ys[k] >= nbh) continue;
      std::vector<std::tuple<uint32_t, uint32_t, uint8_t>> sp;  // 這一段的左右分布（單位：區塊）
      for (auto &r : rs) {
        uint32_t a = (uint32_t) (r.y0 - o.y) / f.bh, b = up((uint32_t) (r.y1 - o.y), f.bh);
        if (ys[k] >= a && ys[k] < b) sp.push_back({(uint32_t) (r.x0 - o.x) / f.bw, up((uint32_t) (r.x1 - o.x), f.bw), r.own});
      }
      std::sort(sp.begin(), sp.end());
      std::vector<std::tuple<uint32_t, uint32_t, uint8_t>> full;
      uint32_t p = 0;
      auto push = [&](uint32_t a, uint32_t b, uint8_t w) {
        if (b <= a) return;
        if (!full.empty() && std::get<2>(full.back()) == w && std::get<1>(full.back()) == a) std::get<1>(full.back()) = b;
        else full.push_back({a, b, w});
      };
      for (auto &s : sp) {
        push(p, std::get<0>(s), OWN_BOTH);
        push(std::max(p, std::get<0>(s)), std::get<1>(s), std::get<2>(s));
        p = std::max(p, std::get<1>(s));
      }
      push(p, nbw, OWN_BOTH);
      if (full.size() == 1 && rl == nbw) {
        s1b_add(cb, dst, lay + (VkDeviceSize) ys[k] * rl * f.bytes, (VkDeviceSize) (ys[k + 1] - ys[k]) * rl * f.bytes, std::get<2>(full[0]));
        continue;
      }
      for (uint32_t y = ys[k]; y < ys[k + 1]; y++)
        for (auto &s : full) s1b_add(cb, dst, lay + ((VkDeviceSize) y * rl + std::get<0>(s)) * f.bytes, (VkDeviceSize) (std::get<1>(s) - std::get<0>(s)) * f.bytes, std::get<2>(s));
    }
  }
}

// buffer 拷進影像：一律當成兩張卡都有（CPU 上傳的資料就是這樣）。
// 限制：來源 buffer 裡若是從眼睛 RT 讀出來、只有一張卡對的資料，屬主不會跟著進影像。
void img_note_b2i(VkImage dst, const VkImageSubresourceLayers &ds, VkOffset3D o, VkExtent3D e) {
  if (!g.out_local) return;
  auto id = g.images.find(K(dst));
  if (id == g.images.end()) return;
  Img &D = id->second;
  if (!s1_is_eye_rt(D) && D.rects.empty()) return;
  img_expand(D);
  const bool vol = D.depth > 1;
  const uint32_t base = vol ? (uint32_t) o.z : ds.baseArrayLayer;
  uint32_t nl = vol ? std::max(1u, e.depth) : ds.layerCount == VK_REMAINING_ARRAY_LAYERS ? std::max(1u, D.layers) - ds.baseArrayLayer : ds.layerCount;
  for (uint32_t l = 0; l < nl; l++) img_rect_set(D, {ds.mipLevel, base + l, o.x, o.y, o.x + (int32_t) e.width, o.y + (int32_t) e.height, OWN_BOTH});
}
