// SPDX-License-Identifier: GPL-3.0-only
// 第 2c 階段：descriptor set 完全延後。應用程式拿到的 VkDescriptorSet 是 layer 自己的 SetRec 指標，兩張卡上的 set 都是「用到才建」。
//   DXVK 每個 draw 配置、更新、綁定新的 set。以前第一張卡照做一遍，右眼的 draw 卻只用第二張卡的；現在每個 draw 只在真的要畫的那張卡做。
//   - 配置：從 SetRec 陣列切一格，自己照 pool 的大小算剩多少（不夠就回 VK_ERROR_OUT_OF_POOL_MEMORY，和規格一樣）。
//   - 更新：只把內容接到 pool 的 arena；綁定也先記著。draw 決定在哪張卡畫之後，才在那張卡配置、寫入、綁定。
//   - 同一個 set 兩張卡各自記做到哪一段（at[]），之後再更新只補新的那幾段。
//   - 延後寫入時，內容裡的物件可能已經被銷毀（那個 descriptor 應用程式不會再用）：用 dead_objs 認出來，跳過那一筆。
//   - 「即時」的 pool（可以個別釋放、update after bind、帶 pNext）：照應用程式的時機做，不延後。
//   - pool 重設：第二張卡可能還在讀舊的 set，不等它，換一個備用的 pool，舊的等第二張卡做完再重設、收回備用。
// SetRec 與 DPoolX 的記憶體不釋放（只回收重用），所以留著舊 handle 的地方讀到的一定是有效的記憶體。

enum : int { OBJ_BUF = 0, OBJ_VIEW = 1, OBJ_SMP = 2, OBJ_TBV = 3 };
void obj_new(int kind, uint64_t h) {
  if (!g.dead_objs[kind].empty()) g.dead_objs[kind].erase(h);
}
void obj_dead(int kind, uint64_t h) {
  if (!h) return;
  g.dead_objs[kind][h] = 1;
  g.obj_gen++;
}

SetRec *set_rec(VkDescriptorSet s) { return (SetRec *) (uintptr_t) K(s); }
int pool_tslot(VkDescriptorType t) { return (uint32_t) t <= 10 ? (int) t : t == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ? 11 : -1; }

DslX *dslx_of(VkDescriptorSetLayout l) {
  thread_local struct {
    State *st;
    uint64_t k, gen;
    DslX *x;
  } c[16] {};
  auto &e = c[(K(l) >> 5) & 15];
  const uint64_t gen = g.dslx_gen.load(std::memory_order_acquire);
  if (e.st == t_dev && e.k == K(l) && e.gen == gen && e.x) return e.x;
  HotLock lk(g.mu);
  auto *p = g.dslx.get(K(l));
  e = {t_dev, K(l), gen, p ? *p : nullptr};
  return e.x;
}
DPoolX *pool_of(VkDescriptorPool p) {
  thread_local struct {
    State *st;
    uint64_t k, gen;
    DPoolX *x;
  } c[4] {};
  auto &e = c[(K(p) >> 6) & 3];
  const uint64_t gen = g.dslx_gen.load(std::memory_order_acquire);
  if (e.st == t_dev && e.k == K(p) && e.gen == gen && e.x) return e.x;
  HotLock lk(g.mu);
  auto *x = g.dpool_x.get(K(p));
  e = {t_dev, K(p), gen, x ? *x : nullptr};
  return e.x;
}

// 一段寫入裡的每一筆（由 DescRaw 開頭）
template <class F>
void seg_each(const uint64_t *A, uint32_t seg, F fn) {
  const uint64_t *p = A + seg, *e = p + (uint32_t) A[seg - 1];
  while (p < e) {
    auto &x = *(const DescRaw *) p;
    const uint64_t *q = p + sizeof(DescRaw) / 8;
    p = q + x.words;
    fn(x, q);
  }
}
bool desc_is_img(VkDescriptorType t) {
  return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

VkResult set_alloc_a(SetRec &r) {
  DPoolX *px = r.px;
  VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, px->over.empty() ? px->a : px->over.back(), 1, &r.dsl->a};
  if (!ai.descriptorPool || !r.dsl->a || !g.A.alloc_sets) return VK_ERROR_INITIALIZATION_FAILED;
  px->used_a = true;
  VkResult rr = g.A.alloc_sets(devA(), &ai, &r.a);
  if (rr == VK_SUCCESS) return rr;
  // 照規格不該發生（數量都在 pool 的範圍內）；發生就多開一個 pool，不可以讓第一張卡少東西
  VkDescriptorPool np = VK_NULL_HANDLE;
  if (g.dpool_over++ == 0) logfmt("descriptor pool 在第一張卡提早用完（%d），多開一個", (int) rr);
  if (g.A.create_dpool(devA(), &px->ci, nullptr, &np) == VK_SUCCESS) {
    px->over.push_back(np);
    ai.descriptorPool = np;
    rr = g.A.alloc_sets(devA(), &ai, &r.a);
  }
  if (rr != VK_SUCCESS) {
    r.a = VK_NULL_HANDLE;
    miss("vkAllocateDescriptorSets");
  }
  return rr;
}

// 把一段寫入送進第一張卡（內容原樣）。chk：這段內容給了之後有物件被銷毀，要檢查
void set_apply_a(SetRec &r, uint32_t sg, bool chk) {
  constexpr uint32_t kW = 16;
  VkWriteDescriptorSet ws[kW];
  uint32_t nw = 0;
  seg_each(r.px->arena.p, sg, [&](const DescRaw &x, const uint64_t *q) {
    if (nw == kW) g.A.update_sets(devA(), nw, ws, 0, nullptr), nw = 0;
    bool ok = true;
    if (chk) {
      const bool tb = x.type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || x.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
      const bool bf = !tb && x.type >= VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && x.type <= VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
      for (uint32_t i = 0; i < x.count; i++) {
        if (tb) ok = ok && !(q[i] && g.dead_objs[OBJ_TBV].get(q[i]));
        else if (bf) ok = ok && !(q[i * 3] && g.dead_objs[OBJ_BUF].get(q[i * 3]));
        else {
          if (x.type == VK_DESCRIPTOR_TYPE_SAMPLER || x.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ok = ok && !(q[i * 3] && g.dead_objs[OBJ_SMP].get(q[i * 3]));
          if (x.type != VK_DESCRIPTOR_TYPE_SAMPLER) ok = ok && !(q[i * 3 + 1] && g.dead_objs[OBJ_VIEW].get(q[i * 3 + 1]));
        }
      }
    }
    if (ok) ws[nw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, r.a, x.binding, x.elem, x.count, x.type, (const VkDescriptorImageInfo *) q, (const VkDescriptorBufferInfo *) q, (const VkBufferView *) q};
    else g.desc_dead++;
  });
  if (nw) g.A.update_sets(devA(), nw, ws, 0, nullptr);
}

// 把一段寫入編給第二張卡：handle 在這裡換好，配置與寫入由錄製第二張卡的執行緒做。sg=0＝只配置
void set_apply_b(SetRec &r, uint32_t sg, bool alloc) {
  if (sg && shr_any()) shr_desc_seg(r, r.px->arena.p, sg, alloc);  // §DUAL-SHARED
  if (sg) vs_desc_seg(r, r.px->arena.p, sg);  // 取樣到 B 上延後配置的影像：先配好，或放空 descriptor（viple_layer_vsave.inc）
  const bool ph = vs_ph_ctx();
  const uint64_t *src = sg ? r.px->arena.p + sg : nullptr;
  const uint32_t words = sg ? (uint32_t) src[-1] : 0;
  bq_emit(BqSet::run, sizeof(BqSet) + words * 8, [&](void *pp) {
    *(BqSet *) pp = {t_dev, r.px->b, alloc ? r.dsl->b : VK_NULL_HANDLE, r.b, words};
    uint64_t *p = (uint64_t *) ((BqSet *) pp + 1), *e = p + words;
    for (uint32_t i = 0; i < words; i++) p[i] = src[i];
    while (p < e) {
      auto &x = *(DescRaw *) p;
      uint64_t *q = p + sizeof(DescRaw) / 8;
      p = q + x.words;
      x.pad = 0;
      auto tr = [&](const HMap &m, uint64_t &v) {
        if (!v) return;
        uint64_t *b = m.get(v);
        if (b && *b) v = *b;
        else x.pad = 1;
      };
      switch (x.type) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
          for (uint32_t i = 0; i < x.count; i++) tr(g.gen_obj[0], q[i]);
          break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
          for (uint32_t i = 0; i < x.count; i++) tr(g.buffers, q[i * 3]);
          break;
        default: {
          const bool smp = x.type == VK_DESCRIPTOR_TYPE_SAMPLER || x.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
          for (uint32_t i = 0; i < x.count; i++) {
            uint64_t &v = q[i * 3 + 1];
            if (smp) tr(g.samplers, q[i * 3]);
            else q[i * 3] = 0;
            if (x.type == VK_DESCRIPTOR_TYPE_SAMPLER) v = 0;
            else if (v) {
              View *vw = g.views.get(v);
              if (vw && vw->b) v = K(vw->b);
              else if (vw && ph) v = 0;  // B 上還沒配置、這次不是 B 要畫：空 descriptor
              else x.pad = 1;
            }
          }
        }
      }
      if (x.pad) miss("vkUpdateDescriptorSets.write");
    }
  });
}
// set 在某張卡上建好、內容補齊。card：0＝第一張、1＝第二張。呼叫端拿著內層
bool set_build(SetRec &r, int card) {
  if (!r.px || !r.dsl) return false;
  bool alloc = false;
  if (!card) {
    if (!r.a && set_alloc_a(r) != VK_SUCCESS) return false;
  } else {
    if (!r.b) {
      if (!r.px->b || !r.dsl->b) return miss("vkAllocateDescriptorSets"), false;
      r.b = r.px->b->take();
      *r.b = VK_NULL_HANDLE;
      if (r.vs_php) r.vs_php->clear();
      r.px->used = alloc = true;
    }
    r.used = true;
  }
  const uint32_t from = r.at[card], to = r.head;
  if (from == to) {
    if (alloc) set_apply_b(r, 0, true);
    return true;
  }
  r.at[card] = to;
  const bool chk = !card && r.gen != (uint32_t) g.obj_gen.load(std::memory_order_relaxed);
  auto one = [&](uint32_t s) {
    if (card) set_apply_b(r, s, alloc), alloc = false;
    else set_apply_a(r, s, chk);
  };
  const uint64_t *A = r.px->arena.p;
  const uint32_t prev = (uint32_t) (A[to - 1] >> 32);
  if (prev == from || !prev) {
    one(to);
    return true;
  }
  std::vector<uint32_t> segs;
  for (uint32_t s = to; s && s != from; s = (uint32_t) (A[s - 1] >> 32)) segs.push_back(s);
  while (!segs.empty()) one(segs.back()), segs.pop_back();  // 由舊到新
  return true;
}
VkDescriptorSet set_a_of(VkDescriptorSet x) { return x && set_build(*set_rec(x), 0) ? set_rec(x)->a : VK_NULL_HANDLE; }
VkDescriptorSet set_b_of(VkDescriptorSet x) {  // 立刻要用到 handle 的少數地方：等佇列做完
  if (!x || !set_build(*set_rec(x), 1)) return VK_NULL_HANDLE;
  bq_drain();
  return *set_rec(x)->b;
}

// 還在 arena 裡的影像 descriptor，由新到舊，蓋掉的不算。fn(鍵, 是不是 storage, 影像子範圍, 是不是深度格式的 attachment)
// with_dep：也回報深度格式的 attachment（set 自己的清單要記，給 §EP-SKIP 的讀取偵測；set_each_img 不要）
template <class F>
void set_arena_imgs(SetRec &r, std::vector<uint32_t> &seen, F fn, bool with_dep = false) {
  const uint64_t *A = r.px->arena.p;
  for (uint32_t sg = r.head; sg && sg <= r.px->arena.n; sg = (uint32_t) (A[sg - 1] >> 32))
    seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
      if (!desc_is_img(x.type)) return;
      for (uint32_t i = 0; i < x.count; i++) {
        const uint32_t key = x.binding * 4096u + x.elem + i;
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
        seen.push_back(key);
        const View *v = q[i * 3 + 1] ? g.views.get(q[i * 3 + 1]) : nullptr;
        const bool st = x.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        const bool dep = v && !st && !(v->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && (v->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        if (v && (st || (v->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || (with_dep && dep))) fn(key, st, v->ref(), dep);
      }
    });
}
// set 裡光柵化之前的 stage 看得到的影像（render target 類）。fn(影像鍵)
template <class F>
void set_pre_imgs(SetRec &s, F fn) {
  if (!s.px || !s.dsl || s.dsl->pre_img.empty()) return;
  const auto &pre = s.dsl->pre_img;
  auto see = [&](uint32_t key, uint64_t img) {
    if (std::find(pre.begin(), pre.end(), key / 4096u) != pre.end()) fn(img);
  };
  std::vector<uint32_t> seen;
  set_arena_imgs(s, seen, [&](uint32_t key, bool, const ImgSub &x, bool) { see(key, x.img); }, true);
  if (s.imgs)
    for (auto &e : *s.imgs)
      if (std::find(seen.begin(), seen.end(), e.key) == seen.end()) see(e.key, e.sub.img);
}
// 走訪 set 裡值得記的影像（storage image、取樣的 color attachment）。fn(是不是 storage, 影像子範圍)
void set_each_img(VkDescriptorSet s, const std::function<void(bool, const ImgSub &)> &fn) {
  if (!s) return;
  SetRec &r = *set_rec(s);
  if (!r.px || !r.dsl) return;
  std::vector<uint32_t> seen;
  std::vector<std::pair<bool, ImgSub>> out;
  set_arena_imgs(r, seen, [&](uint32_t, bool st, const ImgSub &x, bool) { out.push_back({st, x}); });
  if (r.imgs)
    for (auto &e : *r.imgs)
      if (!e.dep && std::find(seen.begin(), seen.end(), e.key) == seen.end()) out.push_back({e.storage, e.sub});
  for (auto &o : out) fn(o.first, o.second);
}

// 即時更新用：把這一筆的影像記在 set 自己的清單
void note_desc_images(const VkWriteDescriptorSet &w) {
  if (!w.dstSet || !desc_is_img(w.descriptorType) || !w.pImageInfo) return;
  const bool stor = w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  SetRec &r = *set_rec(w.dstSet);
  for (uint32_t i = 0; i < w.descriptorCount; i++) {
    const uint32_t key = w.dstBinding * 4096u + w.dstArrayElement + i;
    VkImageView view = w.pImageInfo[i].imageView;
    const View *vt = view ? g.views.get(K(view)) : nullptr;
    const bool dep = vt && !stor && !(vt->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && (vt->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    const bool want = vt && (stor || (vt->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || dep);
    if (!want && (!r.imgs || r.imgs->empty())) continue;
    if (!r.imgs) r.imgs = new std::vector<SetImg>;
    auto &v = *r.imgs;
    size_t k = 0;
    while (k < v.size() && v[k].key != key) k++;
    if (want) {
      if (k == v.size()) v.push_back({});
      v[k] = {key, stor, vt->ref(), dep};
    } else if (k < v.size()) v.erase(v.begin() + (long) k);
  }
}

// 把延後的內容全部做完（兩張卡都寫好），之後這個 set 的更新可以照應用程式的時機直接做
void set_settle(SetRec &r) {
  if (!r.px || !r.dsl) return;
  if (r.head) {  // 影像資訊搬到 set 自己的清單
    std::vector<SetImg> v;
    std::vector<uint32_t> seen;
    set_arena_imgs(r, seen, [&](uint32_t key, bool st, const ImgSub &x, bool dep) { v.push_back({key, st, x, dep}); }, true);
    if (r.imgs)
      for (auto &o : *r.imgs)
        if (std::find(seen.begin(), seen.end(), o.key) == seen.end()) v.push_back(o);
    if (!r.imgs) r.imgs = new std::vector<SetImg>;
    r.imgs->swap(v);
  }
  cs_settle_bufs(r);
  set_build(r, 0);
  const bool was = r.used;
  if (g.dev_b && !g.split_off && !g.b_failed) {
    vs_settle_mark(true, was);  // 這次編給 B 是因為應用程式直接改寫 set，不是 B 要畫（viple_layer_vsave.inc）
    set_build(r, 1);
    vs_settle_mark(false, was);
  }
  r.used = was;
  r.head = r.at[0] = r.at[1] = 0;
  r.full = false;
}

SetRec *set_take(DPoolX *px) {
  if (!px->freel.empty()) {
    SetRec *r = px->freel.back();
    px->freel.pop_back();
    return r;
  }
  if (px->n == px->chunks.size() * 256) {
    HotLock lk(g.mu);
    if (!g.set_chunks.empty()) px->chunks.push_back(g.set_chunks.back()), g.set_chunks.pop_back();
    else px->chunks.push_back(new SetRec[256]);
  }
  SetRec *r = px->chunks[px->n >> 8] + (px->n & 255);
  px->n++;
  return r;
}
void set_init(SetRec *r, DPoolX *px, DslX *d) {
  r->a = VK_NULL_HANDLE;
  r->b = nullptr;
  r->dsl = d;
  r->px = px;
  r->head = r->at[0] = r->at[1] = 0;
  r->used = false;
  r->full = true;
  r->vs_phn = 0;
  if (r->vs_php) r->vs_php->clear();
  if (r->shr) r->shr->clear();
  if (r->imgs) r->imgs->clear();
}

VKAPI_ATTR VkResult VKAPI_CALL AllocSets(VkDevice dev, const VkDescriptorSetAllocateInfo *ci, VkDescriptorSet *out) {
  hit("vkAllocateDescriptorSets");
  DPoolX *px = pool_of(ci->descriptorPool);
  if (!px) return VK_ERROR_INITIALIZATION_FAILED;
  const uint32_t n = ci->descriptorSetCount;
  if (!px->eager && !ci->pNext) {
    for (uint32_t i = 0; i < n; i++) {
      DslX *d = dslx_of(ci->pSetLayouts[i]);
      bool ok = d && px->left_sets > 0;
      for (uint32_t k = 0; ok && k < d->n; k++) ok = px->left[d->cnt[k].t] >= (int64_t) d->cnt[k].c;
      if (!ok) {  // 這一次的全部退回去
        for (uint32_t j = 0; j < i; j++) {
          SetRec *r = set_rec(out[j]);
          px->left_sets++;
          for (uint32_t k = 0; k < r->dsl->n; k++) px->left[r->dsl->cnt[k].t] += r->dsl->cnt[k].c;
          px->freel.push_back(r);
        }
        for (uint32_t j = 0; j < n; j++) out[j] = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_POOL_MEMORY;
      }
      px->left_sets--;
      for (uint32_t k = 0; k < d->n; k++) px->left[d->cnt[k].t] -= d->cnt[k].c;
      SetRec *r = set_take(px);
      set_init(r, px, d);
      __builtin_prefetch(r + 1, 1);
      out[i] = (VkDescriptorSet) (uintptr_t) r;
    }
    return VK_SUCCESS;
  }
  std::lock_guard lk(g.mu);
  std::vector<VkDescriptorSet> a(n);
  VkResult r = g.A.alloc_sets ? g.A.alloc_sets(dev, ci, a.data()) : VK_ERROR_INITIALIZATION_FAILED;
  if (r != VK_SUCCESS) {
    for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
    return r;
  }
  px->used_a = true;
  for (uint32_t i = 0; i < n; i++) {
    SetRec *s = set_take(px);
    set_init(s, px, dslx_of(ci->pSetLayouts[i]));
    s->a = a[i];
    out[i] = (VkDescriptorSet) (uintptr_t) s;
    if (ci->pNext && px->b && s->dsl && s->dsl->b && n == 1) {  // 可變長度等：照原樣立刻配置
      VkDescriptorSetAllocateInfo bi = *ci;
      bi.descriptorPool = px->b->p;
      bi.pSetLayouts = &s->dsl->b;
      s->b = px->b->take();
      bq_drain();
      if (g.B.alloc_sets(g.dev_b, &bi, s->b) != VK_SUCCESS) s->b = nullptr, miss("vkAllocateDescriptorSets");
      else px->used = true;
    }
  }
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL FreeSets(VkDevice dev, VkDescriptorPool pool, uint32_t n, const VkDescriptorSet *sets) {
  std::lock_guard lk(g.mu);
  hit("vkFreeDescriptorSets");
  DPoolX *px = pool_of(pool);
  if (!px) return VK_SUCCESS;
  std::vector<VkDescriptorSet> as, bs;
  bq_drain();
  for (uint32_t i = 0; i < n; i++) {
    if (!sets[i]) continue;
    SetRec *r = set_rec(sets[i]);
    if (r->a) as.push_back(r->a);
    if (r->b && *r->b) bs.push_back(*r->b);
    cs_forget_set_bufs(r);
    set_init(r, px, nullptr);
    px->freel.push_back(r);
  }
  if (!bs.empty() && g.B.free_sets) {
    s1b_wait_seen();
    bq_drain();
    g.B.free_sets(g.dev_b, px->b->p, (uint32_t) bs.size(), bs.data());
  }
  return as.empty() || !g.A.free_sets ? VK_SUCCESS : g.A.free_sets(dev, pool, (uint32_t) as.size(), as.data());
}

// 延後的 pool：內容接到 arena 後面就好。呼叫端拿著內層
bool upd_store(uint32_t nw, const VkWriteDescriptorSet *writes) {
  for (uint32_t i = 0; i < nw; i++) {
    if ((uint32_t) writes[i].descriptorType > 10) return false;
    if (i && writes[i].dstSet == writes[i - 1].dstSet) continue;
    const SetRec *sr = set_rec(writes[i].dstSet);
    const DPoolX *x = sr->px;
    if (sr->used && !sr->full) return false;
    if (x->eager || x->arena.n > (1u << 22)) return false;
  }
  SetRec *r = nullptr;
  uint32_t seg = 0;
  for (uint32_t i = 0; i < nw; i++) {
    const VkWriteDescriptorSet &w = writes[i];
    if (SetRec *t = set_rec(w.dstSet); t != r) {
      r = t;
      if (r->used) r->b = nullptr, r->at[1] = 0, r->used = false, g.set_fresh++;  // 第二張卡可能落後、還在讀舊內容：下次用到時另外配一個新的，從頭寫一遍
      if (r->head == r->at[0] && r->head == r->at[1]) r->gen = (uint32_t) g.obj_gen.load(std::memory_order_relaxed);
      *r->px->arena.take(1) = (uint64_t) r->head << 32;
      seg = r->head = r->px->arena.n;
    }
    const uint64_t *src = (const uint64_t *) w.pImageInfo;
    uint32_t words = w.descriptorCount * 3;
    switch (w.descriptorType) {
      case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: src = (const uint64_t *) w.pTexelBufferView, words = w.descriptorCount; break;
      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: src = (const uint64_t *) w.pBufferInfo; break;
      default: break;
    }
    constexpr uint32_t hw = sizeof(DescRaw) / 8;
    uint64_t *d = r->px->arena.take(hw + words);
    *(DescRaw *) d = {w.dstBinding, w.dstArrayElement, w.descriptorCount, words, w.descriptorType, 0};
    for (uint32_t k = 0; k < words; k++) d[hw + k] = src[k];
    r->px->arena.p[seg - 1] += hw + words;
  }
  return true;
}

VKAPI_ATTR void VKAPI_CALL UpdateSets(VkDevice dev, uint32_t nw, const VkWriteDescriptorSet *writes, uint32_t nc, const VkCopyDescriptorSet *copies) {
  hit("vkUpdateDescriptorSets");
  if (!nc) {
    HotLock lk(g.mu);
    if (upd_store(nw, writes)) return;
  }
  std::lock_guard lk(g.mu);
  bool used = nc != 0;
  for (uint32_t i = 0; i < nw; i++) used = used || set_rec(writes[i].dstSet)->used;
  if (used) s1b_wait_seen();  // B 落後時還在讀這些 set
  std::vector<DPoolX *> full;
  for (uint32_t i = 0; i < nw; i++) {
    SetRec &r = *set_rec(writes[i].dstSet);
    if (!r.px->eager && r.px->arena.n > (1u << 22)) full.push_back(r.px);
    set_settle(r);
  }
  for (uint32_t i = 0; i < nc; i++) set_settle(*set_rec(copies[i].srcSet)), set_settle(*set_rec(copies[i].dstSet));
  for (DPoolX *px : full) {  // 一直被改、從不重設的 pool：之後改成即時
    if (px->eager) continue;
    for (uint32_t i = 0; i < px->n; i++)
      if (SetRec &r = px->chunks[i >> 8][i & 255]; r.px == px && r.dsl && r.head) set_settle(r);
    px->arena.n = 0;
    px->eager = true;
    g.dpool_eager++;
  }
  for (uint32_t i = 0; i < nw; i++) note_desc_images(writes[i]), cs_note_desc_bufs(writes[i]);
  if (shr_any()) shr_desc_now(nw, writes, nc, copies);  // §DUAL-SHARED
  bq_drain();
  update_sets_b(nw, writes, nc, copies);
  std::vector<VkWriteDescriptorSet> ws(writes, writes + nw);
  std::vector<VkCopyDescriptorSet> cs(copies, copies + nc);
  for (auto &w : ws) w.dstSet = set_rec(w.dstSet)->a;
  for (auto &c : cs) c.srcSet = set_rec(c.srcSet)->a, c.dstSet = set_rec(c.dstSet)->a;
  if (g.A.update_sets) g.A.update_sets(dev, nw, ws.data(), nc, cs.data());
}

// ---------------------------------------------------------------- layout、pool

VKAPI_ATTR VkResult VKAPI_CALL CreateDSL(VkDevice dev, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *ac, VkDescriptorSetLayout *out) {
  std::lock_guard lk(g.mu);
  hit("vkCreateDescriptorSetLayout");
  ensure_b();
  VkResult r = g.A.create_dsl ? g.A.create_dsl(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
  if (r != VK_SUCCESS) return r;
  auto *d = new DslX;
  d->a = *out;
  if (ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT) d->ubind = true;
  for (auto *bn = (const VkBaseInStructure *) ci->pNext; bn; bn = bn->pNext)
    if (bn->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) {
      const auto *bf = (const VkDescriptorSetLayoutBindingFlagsCreateInfo *) bn;
      for (uint32_t i = 0; i < bf->bindingCount; i++)
        if (bf->pBindingFlags[i] & (VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT)) d->ubind = true;
    }
  for (uint32_t i = 0; i < ci->bindingCount; i++) {
    auto &b = ci->pBindings[i];
    const int t = pool_tslot(b.descriptorType);
    if (t < 0 || !b.descriptorCount) continue;
    if (desc_is_img(b.descriptorType) && (b.stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS & ~(VkShaderStageFlags) VK_SHADER_STAGE_FRAGMENT_BIT)) d->pre_img.push_back(b.binding);
    uint32_t k = 0;
    while (k < d->n && d->cnt[k].t != t) k++;
    if (k == d->n) d->cnt[d->n++] = {t, 0};
    d->cnt[k].c += b.descriptorCount;
  }
  if (g.B.create_dsl && g.dev_b) {
    d->b = make_dsl_b(ci);  // 內嵌的 sampler 要換成 B 的
    if (d->b) g.dsls[K(*out)] = K(d->b);
    else miss("vkCreateDescriptorSetLayout");
  }
  g.dslx[K(*out)] = d;
  g.dslx_gen++;
  return r;
}
// set 可能還沒在某張卡配置：兩張卡的 layout 都留到裝置關掉（handle 因此不會被重用）
VKAPI_ATTR void VKAPI_CALL DestroyDSL(VkDevice dev, VkDescriptorSetLayout h, const VkAllocationCallbacks *ac) {
  (void) dev, (void) ac;
  std::lock_guard lk(g.mu);
  hit("vkDestroyDescriptorSetLayout");
  auto it = g.dsls.find(K(h));
  if (it != g.dsls.end()) g.dead_dsls.push_back(as_h<VkDescriptorSetLayout>(it->second));
  g.dsls.erase(K(h));
  if (h) g.dead_dsls_a.push_back(h);
}

void bpool_free(BPool *b) {
  g.B.destroy_dpool(g.dev_b, b->p, nullptr);
  for (auto p : b->over) g.B.destroy_dpool(g.dev_b, p, nullptr);
  delete b;
}
void bpool_reset(BPool *b, PFN_vkResetDescriptorPool f) {
  f(g.dev_b, b->p, 0);
  for (auto p : b->over) g.B.destroy_dpool(g.dev_b, p, nullptr);
  b->over.clear();
  b->n = 0;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateDPool(VkDevice dev, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *ac, VkDescriptorPool *out) {
  std::lock_guard lk(g.mu);
  hit("vkCreateDescriptorPool");
  ensure_b();
  VkResult r = g.A.create_dpool ? g.A.create_dpool(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
  if (r != VK_SUCCESS) return r;
  DPoolX *x = nullptr;
  if (!g.dead_px.empty()) x = g.dead_px.back(), g.dead_px.pop_back();
  else x = new DPoolX;
  x->a = *out;
  x->b = nullptr;
  x->id = ++g.dslx_gen;
  x->ci = *ci;
  x->plain = !ci->pNext;
  x->sz.assign(ci->pPoolSizes, ci->pPoolSizes + ci->poolSizeCount);
  x->ci.pPoolSizes = x->sz.data();
  x->ci.pNext = nullptr;
  x->eager = ci->pNext || ci->flags;
  x->used = x->used_a = false;
  for (auto &s : x->sz)
    if (pool_tslot(s.type) < 0) x->eager = true;
  x->refill();
  if (g.B.create_dpool && g.dev_b) {
    x->b = new BPool;
    x->b->ci = &x->ci;
    x->b->id = x->id;
    if (g.B.create_dpool(g.dev_b, ci, nullptr, &x->b->p) != VK_SUCCESS) {
      delete x->b;
      x->b = nullptr;
      miss("vkCreateDescriptorPool");
    }
  }
  g.dpool_x[K(*out)] = x;
  g.dslx_gen++;
  return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyDPool(VkDevice dev, VkDescriptorPool h, const VkAllocationCallbacks *ac) {
  std::lock_guard lk(g.mu);
  hit("vkDestroyDescriptorPool");
  if (auto *xp = g.dpool_x.get(K(h)); xp && *xp) {
    DPoolX *x = *xp;
    if (x->b) s1b_defer([b = x->b] { bpool_free(b); });
    for (auto p : x->over) g.A.destroy_dpool(dev, p, nullptr);
    for (SetRec *c : x->chunks) {
      for (int i = 0; i < 256; i++) cs_forget_set_bufs(c + i), set_init(c + i, nullptr, nullptr);
      g.set_chunks.push_back(c);
    }
    for (auto b : x->spare) bpool_free(b);
    x->recycle();
    g.dead_px.push_back(x);
    g.dpool_x.erase(K(h));
    g.dslx_gen++;
  }
  if (g.A.destroy_dpool) g.A.destroy_dpool(dev, h, ac);
}

VKAPI_ATTR VkResult VKAPI_CALL ResetDPool(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags fl) {
  hit("vkResetDescriptorPool");
  DPoolX *x = pool_of(pool);
  std::lock_guard lk(g.mu);
  auto f = fn2<PFN_vkResetDescriptorPool>(9, "vkResetDescriptorPool");
  if (!x) return f.a ? f.a(dev, pool, fl) : VK_ERROR_INITIALIZATION_FAILED;
  if (!g.cs_eager_bufs.empty())
    for (uint32_t i = 0; i < x->n; i++) cs_forget_set_bufs(&x->chunks[i >> 8][i & 255]);
  x->arena.n = x->n = 0;
  x->freel.clear();
  x->refill();
  for (auto p : x->over) g.A.destroy_dpool(dev, p, nullptr);
  x->over.clear();
  if (g.b_gone) x->b = nullptr, x->used = false;  // §DUAL-BFAIL：B 可能還在讀這些 set，整個 pool 留著不動
  if (x->used && x->b && f.b) {
    bool busy = false;
    for (auto &s : g.s1b_subs) busy = busy || !s.b_done;
    busy = busy || !bq_passed(bq_pos());
    BPool *nb = nullptr;
    if (busy && x->plain && g.out_local) {
      if (!x->spare.empty()) nb = x->spare.back(), x->spare.pop_back();
      else {
        nb = new BPool;
        nb->ci = &x->ci;
        nb->id = x->id;
        if (g.B.create_dpool(g.dev_b, &x->ci, nullptr, &nb->p) != VK_SUCCESS) delete nb, nb = nullptr;
        else g.dpool_new++;
      }
    }
    if (nb) {
      BPool *old = x->b;
      x->b = nb;
      s1b_defer([old, key = K(pool), fb = f.b] {
        auto *y = g.dpool_x.get(key);
        if (y && *y && (*y)->spare.size() < 8 && old->id == (*y)->id) bpool_reset(old, fb), (*y)->spare.push_back(old);
        else bpool_free(old);
      });
    } else {
      s1b_wait_seen();
      bq_drain();
      bpool_reset(x->b, f.b);
    }
    x->used = false;
  }
  if (!x->used_a) return VK_SUCCESS;
  x->used_a = false;
  return f.a ? f.a(dev, pool, fl) : VK_ERROR_INITIALIZATION_FAILED;
}

// ---------------------------------------------------------------- 綁定

void pipe_emit(Cb *c, const BindRec &r, bool on_b) {
  // 一次畫兩眼的繪圖：這張卡綁單眼版（viple_layer_mvx.inc）
  const VkPipeline ov = (c->mvs_want || c->mvs_bound) ? mvs_pipe_for(c, r, on_b) : VK_NULL_HANDLE;
  if (!on_b) {
    if (g.A.cmd_bind_pipe) g.A.cmd_bind_pipe(c->app, r.bp, ov ? ov : r.pipe);
    return;
  }
  if (!c->b_recording || !g.B.cmd_bind_pipe) return;
  if (ov) return g.B.cmd_bind_pipe(c->b, r.bp, ov);
  HotLock lk(g.mu);
  uint64_t *b = g.pipes.get(K(r.pipe));
  if (b && *b) g.B.cmd_bind_pipe(c->b, r.bp, as_h<VkPipeline>(*b));
  else {
    miss("vkCmdBindPipeline");
    b_state_bad(c, "pipeline");
  }
}
void push_emit(Cb *c, const BindRec &r, bool on_b) {
  VkPipelineLayout l = r.layout;
  if (on_b) {
    if (!c->b_recording) return;
    HotLock lk(g.mu);
    uint64_t *b = g.playouts.get(K(r.layout));
    if (!b || !*b) return b_state_bad(c, "push constant");
    l = as_h<VkPipelineLayout>(*b);
    if (g.bq_on) {
      auto f = r.v2 ? fn2<PFN_vkCmdPushConstants2>(10, "vkCmdPushConstants2", "vkCmdPushConstants2KHR").b : nullptr;
      return bq_push(f, g.Br.cmd_push, c->b, l, r.stages, r.first, r.n, r.data);
    }
  }
  Disp &d = on_b ? g.B : g.A;
  VkCommandBuffer cb = on_b ? c->b : c->app;
  if (r.v2) {
    VkPushConstantsInfo i {VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO, nullptr, l, r.stages, r.first, r.n, r.data};
    auto f = fn2<PFN_vkCmdPushConstants2>(10, "vkCmdPushConstants2", "vkCmdPushConstants2KHR");
    (on_b ? f.b : f.a)(cb, &i);
  } else if (d.cmd_push) d.cmd_push(cb, l, r.stages, r.first, r.n, r.data);
}
void bind_emit(Cb *c, const BindRec &r, bool on_b) {
  if (r.kind == 1) return pipe_emit(c, r, on_b);
  if (r.kind == 2) return push_emit(c, r, on_b);
  if (!on_b) {
    HotLock lk(g.mu);
    VkDescriptorSet as[8];
    for (uint32_t i = 0; i < r.n; i++) as[i] = set_a_of(r.sets[i]);
    if (r.v2) {
      VkBindDescriptorSetsInfo i {VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO, nullptr, r.stages, r.layout, r.first, r.n, as, r.nd, r.dyn};
      if (g.A.cmd_bind_sets2) g.A.cmd_bind_sets2(c->app, &i);
    } else if (g.A.cmd_bind_sets) g.A.cmd_bind_sets(c->app, r.bp, r.layout, r.first, r.n, as, r.nd, r.dyn);
    return;
  }
  if (!c->b_recording) return;
  HotLock lk(g.mu);
  VkDescriptorSet *bs[8];
  auto *bl = g.playouts.get(K(r.layout));
  bool ok = bl && *bl;
  vs_bind_ctx(c, &r);  // 前面幾層（或 B 沒在畫的這一層）留下來的綁定：B 上還沒配置的影像放空 descriptor（viple_layer_vsave.inc）
  for (uint32_t i = 0; i < r.n && ok; i++) {
    bs[i] = nullptr;
    if (!r.sets[i]) continue;
    ok = set_build(*set_rec(r.sets[i]), 1);
    if (ok && !vs_ph_ctx()) vs_ph_hit(*set_rec(r.sets[i]));
    // 頂點側看得到的影像在 B 上是空的或舊的：B 算出來的 transform feedback 輸出會和 A 不同（viple_layer_xfb.inc）。
    // 已經被後面的綁定蓋掉的不看：這裡會把欠著的綁定全部補送，舊的也在裡面
    if (ok && c->xfb_on && r.first + i < c->xfb_sets && r.first + i < 8 && c->gsets[r.first + i] == r.sets[i])
      if (const char *why = xfb_set_bad(*set_rec(r.sets[i]), nullptr)) c->xfb_miss = why;
    bs[i] = set_rec(r.sets[i])->b;
  }
  vs_bind_ctx(nullptr, nullptr);
  if (ok && shr_any()) shr_bind(c, r);  // §DUAL-SHARED：B 要讀匯入的影像，送出時先補內容
  if (ok) ep_bind(c, r);  // §EP-SKIP：B 要畫的繪圖層綁了追蹤中的輸出＝B 讀（viple_layer_ep.inc）
  if (!ok) {
    b_state_bad(c, "descriptor set");
    return;
  }
  bq_emit(BqBindS::run, sizeof(BqBindS) + r.n * 8 + r.nd * 4, [&](void *p) {
    *(BqBindS *) p = {t_dev, c->b, as_h<VkPipelineLayout>(*bl), r.stages, r.bp, r.first, r.n, r.nd, r.v2};
    auto *d = (VkDescriptorSet **) ((BqBindS *) p + 1);
    for (uint32_t i = 0; i < r.n; i++) d[i] = bs[i];
    for (uint32_t i = 0; i < r.nd; i++) ((uint32_t *) (d + r.n))[i] = r.dyn[i];
  });
}
// 把還沒送的綁定送進指定的卡（draw／dispatch 之前）
void bind_flush(Cb *c, bool a, bool b) {
  const uint8_t m = (uint8_t) ((a ? 1 : 0) | (b ? 2 : 0));
  if (!c || !(c->bneed & m)) return;
  HotLock lk(g.mu);
  uint8_t left = 0;
  for (uint32_t i = 0; i < c->nbind; i++) {
    BindRec &r = c->binds[c->bord[i]];
    uint8_t k = m;
    // transform feedback 的代用繪圖層會放空 descriptor：compute 用的 set 留著，之後 dispatch 要用時才照正常的方式編（快滿時照舊全送）
    if (c->xfb_rp && !r.kind && c->nbind < 16 && (r.v2 ? !(r.stages & VK_SHADER_STAGE_ALL_GRAPHICS) : r.bp == VK_PIPELINE_BIND_POINT_COMPUTE)) k &= 1;
    if (r.need & k & 1) bind_emit(c, r, false);
    if (r.need & k & 2) bind_emit(c, r, true);
    r.need &= (uint8_t) ~k;
    left |= r.need;
  }
  c->bneed = left;
  if (!left) c->nbind = 0;
}
// 找同一種、同一個位置的舊記錄來蓋掉，並移到最後面（先後順序要照應用程式的）；沒有就新開一格
template <class Eq>
BindRec *bind_rec(Cb *c, Eq eq) {
  for (uint32_t i = c->nbind; i--;) {
    const uint8_t k = c->bord[i];
    if (!eq(c->binds[k])) continue;
    for (; i + 1 < c->nbind; i++) c->bord[i] = c->bord[i + 1];
    c->bord[i] = k;
    return &c->binds[k];
  }
  if (c->nbind == 16) bind_flush(c, true, true), c->nbind = 0;
  const uint8_t k = c->nbind;  // 清單只會整批清空，所以第 nbind 格一定是空的
  c->bord[c->nbind++] = k;
  return &c->binds[k];
}
BindRec *bind_slot(Cb *c, bool v2, VkPipelineBindPoint bp, VkShaderStageFlags st, uint32_t first, uint32_t n) {
  return bind_rec(c, [&](const BindRec &r) { return !r.kind && r.first == first && r.n == n && r.v2 == v2 && r.bp == bp && r.stages == st; });
}

// pipeline 與 push constant 也等 draw 才送：右眼的 draw 用的 pipeline 不必在第一張卡綁一次
BindRec *rec_slot(Cb *c, uint8_t kind, VkPipelineBindPoint bp, VkPipelineLayout l, VkShaderStageFlags st, uint32_t first, uint32_t n) {
  return bind_rec(c, [&](const BindRec &r) { return r.kind == kind && (kind == 1 ? r.bp == bp : r.layout == l && r.stages == st && r.first == first && r.n == n); });
}
void bind_pipe_lazy(Cb *c, VkPipelineBindPoint bp, VkPipeline pipe) {
  BindRec &r = *rec_slot(c, 1, bp, VK_NULL_HANDLE, 0, 0, 0);
  r.kind = 1;
  r.bp = bp;
  r.pipe = pipe;
  r.need = c->b_recording ? 3 : 1;
  c->bneed = 3;
  if (!g.out_local) bind_flush(c, true, true);
}
bool push_lazy(Cb *c, VkPipelineLayout layout, VkShaderStageFlags st, uint32_t off, uint32_t sz, const void *v, bool v2) {
  if (sz > 128 || !v) return bind_flush(c, true, true), false;
  BindRec &r = *rec_slot(c, 2, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, st, off, sz);
  r.kind = 2;
  r.v2 = v2;
  r.layout = layout;
  r.stages = st;
  r.first = off;
  r.n = sz;
  std::memcpy(r.data, v, sz);
  r.need = c->b_recording ? 3 : 1;
  c->bneed = 3;
  return true;
}
VKAPI_ATTR void VKAPI_CALL CmdPush2(VkCommandBuffer cb, const VkPushConstantsInfo *i) {
  hit("vkCmdPushConstants2");
  Cb *c = cb_hot(cb);
  if (c && g.out_local && !i->pNext && push_lazy(c, i->layout, i->stageFlags, i->offset, i->size, i->pValues, true)) return;
  HotLock lk(g.mu);
  auto f = fn2<PFN_vkCmdPushConstants2>(10, "vkCmdPushConstants2", "vkCmdPushConstants2KHR");
  if (c) bind_flush(c, true, true);
  if (c && c->b_recording) {
    GenTx t;
    auto *bi = t.arr(i, 1);
    if (t.ok && f.b) bq_drain(), f.b(c->b, bi);
    else b_state_bad(c, "vkCmdPushConstants2");
  }
  f.a(cb, i);
}

VKAPI_ATTR void VKAPI_CALL CmdBindSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info) {
  hit("vkCmdBindDescriptorSets2");
  Cb *c = cb_hot(cb);  // 只動這條 command buffer 自己的狀態，不必上鎖
  if (!c || info->descriptorSetCount > 8 || info->dynamicOffsetCount > 16 || info->pNext) {
    std::lock_guard lk(g.mu);
    ei_stop("descriptor sets bound in a form that is not tracked");  // §EYE-INTER：讀了什麼看不到
    if (c) bind_flush(c, true, true);
    if (c && c->b_recording && g.B.cmd_bind_sets2) {
      GenTx t;
      auto *bi = t.arr(info, 1);
      if (t.ok) g.B.cmd_bind_sets2(c->b, bi);
      else b_state_bad(c, "descriptor set");
    }
    std::vector<VkDescriptorSet> as(info->descriptorSetCount);
    for (uint32_t i = 0; i < info->descriptorSetCount; i++) as[i] = set_a_of(info->pDescriptorSets[i]);
    VkBindDescriptorSetsInfo ai = *info;
    ai.pDescriptorSets = as.data();
    if (g.A.cmd_bind_sets2) g.A.cmd_bind_sets2(cb, &ai);
    return;
  }
  for (uint32_t i = 0; i < info->descriptorSetCount && info->firstSet + i < 8; i++) {
    if (info->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) c->csets[info->firstSet + i] = info->pDescriptorSets[i];
    if (info->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS) c->gsets[info->firstSet + i] = info->pDescriptorSets[i];
  }
  if (info->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS) c->cs_gsets_dirty = true, c->ei_dirty = 1;
  if (!g.out_local && (info->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS)) {
    c->has_sets = c->sets2 = true;
    c->set_bp = VK_PIPELINE_BIND_POINT_GRAPHICS;
    c->set_layout = info->layout;
    c->set_first = info->firstSet;
    c->nsets = info->descriptorSetCount;
    for (uint32_t i = 0; i < c->nsets; i++) c->cur_sets[i] = info->pDescriptorSets[i];
    c->ndyn = info->dynamicOffsetCount;
    for (uint32_t i = 0; i < c->ndyn; i++) c->cur_dyn[i] = info->pDynamicOffsets[i];
  }
  BindRec &r = *bind_slot(c, true, VK_PIPELINE_BIND_POINT_GRAPHICS, info->stageFlags, info->firstSet, info->descriptorSetCount);
  r.kind = 0;
  r.v2 = true;
  r.bp = VK_PIPELINE_BIND_POINT_GRAPHICS;
  r.stages = info->stageFlags;
  r.layout = info->layout;
  r.first = info->firstSet;
  r.n = info->descriptorSetCount;
  r.nd = info->dynamicOffsetCount;
  for (uint32_t i = 0; i < r.n; i++) r.sets[i] = info->pDescriptorSets[i];
  for (uint32_t i = 0; i < r.nd; i++) r.dyn[i] = info->pDynamicOffsets[i];
  r.need = c->b_recording ? 3 : 1;
  r.vs_seq = c->vs_seq;
  c->bneed = 3;
  if (!g.out_local) bind_flush(c, true, true);
}

VKAPI_ATTR void VKAPI_CALL CmdBindSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet *sets, uint32_t nd, const uint32_t *dyn) {
  std::lock_guard lk(g.mu);
  hit("vkCmdBindDescriptorSets");
  Cb *c = cb_of(cb);
  if (!c || n > 8 || nd > 16) {
    ei_stop("descriptor sets bound in a form that is not tracked");  // §EYE-INTER：讀了什麼看不到
    if (c) bind_flush(c, true, true);
    if (c && c->b_recording && g.B.cmd_bind_sets) {
      GenTx t;
      auto *bs = t.arr(sets, n);
      auto bl = t.h(layout);
      if (t.ok) g.B.cmd_bind_sets(c->b, bp, bl, first, n, bs, nd, dyn);
      else b_state_bad(c, "descriptor set");
    }
    std::vector<VkDescriptorSet> as(n);
    for (uint32_t i = 0; i < n; i++) as[i] = set_a_of(sets[i]);
    if (g.A.cmd_bind_sets) g.A.cmd_bind_sets(cb, bp, layout, first, n, as.data(), nd, dyn);
    return;
  }
  for (uint32_t i = 0; i < n && first + i < 8; i++) (bp == VK_PIPELINE_BIND_POINT_COMPUTE ? c->csets : c->gsets)[first + i] = sets[i];
  if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) c->cs_gsets_dirty = true, c->ei_dirty = 1;
  if (!g.out_local && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
    c->has_sets = true;
    c->sets2 = false;
    c->set_bp = bp;
    c->set_layout = layout;
    c->set_first = first;
    c->nsets = n;
    for (uint32_t i = 0; i < n; i++) c->cur_sets[i] = sets[i];
    c->ndyn = nd;
    for (uint32_t i = 0; i < nd; i++) c->cur_dyn[i] = dyn[i];
  }
  BindRec &r = *bind_slot(c, false, bp, 0, first, n);
  r.kind = 0;
  r.v2 = false;
  r.bp = bp;
  r.stages = 0;
  r.layout = layout;
  r.first = first;
  r.n = n;
  r.nd = nd;
  for (uint32_t i = 0; i < n; i++) r.sets[i] = sets[i];
  for (uint32_t i = 0; i < nd; i++) r.dyn[i] = dyn[i];
  r.need = c->b_recording ? 3 : 1;
  r.vs_seq = c->vs_seq;
  c->bneed = 3;
  if (!g.out_local) bind_flush(c, true, true);
}
