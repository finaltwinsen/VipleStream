// SPDX-License-Identifier: GPL-3.0-only
// 第 2a 階段：DXVK 會走、產生器（gen/gen_wrap.py）不適合自動處理的函式，加上產生的包裝要用的工具。

// 把應用程式給的參數複製一份，裡面的 handle 換成第二張卡的版本。找不到對應就 ok=false，這一筆不送第二張卡。
struct GenTx;
void gen_chain_tx(GenTx &t, VkBaseOutStructure *p);
size_t gen_chain_size(VkStructureType st);
#include "viple_gen_decl.inc"
struct GenTx {
  bool ok = true;
  bool skip = false;  // 用到只有第一張卡需要、B 上沒配置的影像：B 上這一筆整筆跳過（不是錯誤，不算 B 狀態不完整）
  struct Arena {
    std::unique_ptr<uint8_t[]> buf {new uint8_t[65536]};
    size_t used = 0;
    std::vector<std::unique_ptr<uint8_t[]>> big;
  };
  static Arena &ar() {
    thread_local Arena a;
    return a;
  }
  size_t mark = 0, nbig = 0;
  GenTx() : mark(ar().used), nbig(ar().big.size()) {}
  ~GenTx() {
    ar().used = mark;
    ar().big.resize(nbig);
  }
  void *mem(size_t n) {
    Arena &a = ar();
    n = (n + 15) & ~(size_t) 15;
    if (a.used + n <= 65536) {
      void *p = a.buf.get() + a.used;
      a.used += n;
      return p;
    }
    a.big.emplace_back(new uint8_t[n]);
    return a.big.back().get();
  }
  template <class T>
  T look(const HMap &m, T x) {
    if (!x) return x;
    auto it = m.find(K(x));
    if (it == m.end() || !it->second) return ok = false, (T) 0;
    return as_h<T>(it->second);
  }
  template <class M, class T>
  T lookb(const M &m, T x) {
    if (!x) return x;
    auto it = m.find(K(x));
    if (it == m.end() || !it->second.b) return ok = false, (T) 0;
    return it->second.b;
  }
  VkBuffer h(VkBuffer x) { return look(g.buffers, x); }
  VkSampler h(VkSampler x) { return look(g.samplers, x); }
  VkDescriptorSet h(VkDescriptorSet x) {
    if (!x) return x;
    VkDescriptorSet b = set_b_of(x);
    if (!b) ok = false;
    return b;
  }
  VkDescriptorSetLayout h(VkDescriptorSetLayout x) { return look(g.dsls, x); }
  VkPipelineLayout h(VkPipelineLayout x) { return look(g.playouts, x); }
  VkPipeline h(VkPipeline x) { return look(g.pipes, x); }
  VkRenderPass h(VkRenderPass x) { return look(g.rps, x); }
  VkShaderModule h(VkShaderModule x) { return look(g.shaders, x); }
  VkDescriptorPool h(VkDescriptorPool x) { return x ? (ok = false, x) : x; }
  VkImage h(VkImage x) {
    if (x) ei_gen_img(x);  // §EYE-INTER
    if (x) ep_gen_img(x);  // §EP-SKIP：產生的包裝用到追蹤中的輸出，保守當成 B 讀（viple_layer_ep.inc）
    if (x && !g.vs_lazy.empty())
      if (VkImage b = vs_gen_img(*this, x); b || skip) return b;  // B 上延後配置的影像（viple_layer_vsave.inc）
    return lookb(g.images, x);
  }
  VkImageView h(VkImageView x) {
    if (x && !g.vs_lazy.empty())
      if (VkImageView b = vs_gen_view(x)) return b;
    return lookb(g.views, x);
  }
  VkFramebuffer h(VkFramebuffer x) { return lookb(g.fbs, x); }
  VkQueryPool h(VkQueryPool x) { return lookb(g.qps, x); }
  VkDeviceMemory h(VkDeviceMemory x) { return lookb(g.mems, x); }
  VkBufferView h(VkBufferView x) { return look(g.gen_obj[0], x); }
  VkEvent h(VkEvent x) { return look(g.gen_obj[1], x); }
  VkSamplerYcbcrConversion h(VkSamplerYcbcrConversion x) { return look(g.gen_obj[2], x); }
  VkPipelineCache h(VkPipelineCache) { return VK_NULL_HANDLE; }
  VkDeferredOperationKHR h(VkDeferredOperationKHR) { return VK_NULL_HANDLE; }
  VkPrivateDataSlot h(VkPrivateDataSlot) { return VK_NULL_HANDLE; }
  VkValidationCacheEXT h(VkValidationCacheEXT) { return VK_NULL_HANDLE; }

  template <class T>
  const T *arr(const T *p, size_t n) {
    if (!p || !n) return p;
    T *d = (T *) mem(sizeof(T) * n);
    std::memcpy((void *) d, (const void *) p, sizeof(T) * n);
    for (size_t i = 0; i < n; i++) {
      if constexpr (std::is_pointer_v<T>) d[i] = h(d[i]);  // handle 在 64 位元是指標型別
      else gtx(*this, d[i]);
    }
    return d;
  }
  void *chain(const void *p0) {
    void *head = nullptr;
    void **link = &head;
    for (auto *p = (const VkBaseInStructure *) p0; p; p = p->pNext) {
      size_t n = gen_chain_size(p->sType);
      if (!n) {
        if (g.gen_pnext_drop++ < 8) logfmt("送第二張卡時略過 pNext sType=%d", (int) p->sType);
        continue;
      }
      auto *d = (VkBaseOutStructure *) mem(n);
      std::memcpy((void *) d, p, n);
      d->pNext = nullptr;
      gen_chain_tx(*this, d);
      *link = d;
      link = (void **) &d->pNext;
    }
    return head;
  }
};

// 停用這個裝置的分眼：之後所有 draw 都在第一張卡畫完整張、不再送第二張卡；應用程式照跑。
// §VR-DUALGPU B5：多 pass 的擷取不停，改成第一張卡送兩眼（mp_present 看到 split_off 就把右眼的擷取環搬到第一張卡），
// 並回報 server（DualDegraded）：server 記失敗紀錄、通知頭盔。
// 主機記憶體的影子留著（應用程式手上的指標不能換）。
// §DUAL-BFAIL：第二張卡壞掉的（b_dead）不等它——它手上的讀回拿不到了，影子裡留第一張卡的內容。
// report＝false：不回報「中途停分眼」，狀態由呼叫端另外處理（viple_layer_nvk.inc：還沒擷取成功過，要交回 runtime）
void split_disable(const char *why, uint32_t reason, bool report) {
  if (g.split_off || !g.split_viewport) return;
  std::lock_guard lk(g.mu);
  upload_wait_all();  // §UPLOAD-PAR：停用第二張卡之前等上傳拷貝做完
  if (g.split_off) return;
  char fw[96];
  if (b_fault_info(fw, &reason)) why = fw;  // §DUAL-BFAIL：第二張卡先壞了，叫到這裡的那個原因是它的結果（等的途中才壞的不算）
  // 先把已經送出、屬於第二張卡的讀回收完，之後整張都在第一張卡：屬主表裡「只有一張卡對」的標記全部作廢，
  // 否則之後的 copy 會把舊標記傳下去，CPU 讀到第二張卡的舊資料。
  if (!b_dead()) s1b_drain_b();  // 等的途中才發現它卡住也會在 3 秒內回來
  if (b_dead()) b_cut();
  s1b_rb_drop_b_after_split();  // §DUAL-READBACK：停用第二張卡之後它的暫存環與別名 buffer 收乾淨
  for (auto &om : g.own)
    for (auto &seg : om.second)
      if (seg.second.o == OWN_A || seg.second.o == OWN_B) seg.second.o = OWN_BOTH;
  g.split_off = true;
  g.split_off_why = why;
  cap_status_deactivate();  // §VR-CAP-WAIT：layer 中途改成不分眼，正在等 xrWaitFrame 立刻放行
  own_hold_release("split disabled");
  pre_ring_drop(1, "split disabled");  // §DUAL-RING-EARLY
  g_mp.frame_old = true;  // §DUAL-BFAIL：正在組的這一幀，前面可能已經送出過只有左眼的 command buffer
  g_mp.stop_gate.arm(now_ns());
  logfmt("停用分眼：%s，這個裝置退成單卡直通（程式照跑）", why);
  if (report) report_degraded(reason, why);
}

// ---------------------------------------------------------------- descriptor

void gtx(GenTx &t, VkWriteDescriptorSet &w) {
  // 三個指標只有和 descriptorType 對應的那一個有效，其他可能是垃圾值
  w.pNext = t.chain(w.pNext);
  if (w.dstSet) w.dstSet = t.h(w.dstSet);
  const VkDescriptorImageInfo *ii = nullptr;
  const VkDescriptorBufferInfo *bi = nullptr;
  const VkBufferView *tv = nullptr;
  switch (w.descriptorType) {
    case VK_DESCRIPTOR_TYPE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: {
      auto *d = (VkDescriptorImageInfo *) t.mem(sizeof(VkDescriptorImageInfo) * std::max(1u, w.descriptorCount));
      const bool smp = w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || w.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      for (uint32_t i = 0; i < w.descriptorCount; i++) {
        d[i] = w.pImageInfo[i];
        d[i].imageView = w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ? VK_NULL_HANDLE : t.h(d[i].imageView);
        d[i].sampler = smp ? t.h(d[i].sampler) : VK_NULL_HANDLE;
      }
      ii = d;
      break;
    }
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: tv = t.arr(w.pTexelBufferView, w.descriptorCount); break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
      auto *d = (VkDescriptorBufferInfo *) t.mem(sizeof(VkDescriptorBufferInfo) * std::max(1u, w.descriptorCount));
      for (uint32_t i = 0; i < w.descriptorCount; i++) {
        d[i] = w.pBufferInfo[i];
        d[i].buffer = t.h(d[i].buffer);
      }
      bi = d;
      break;
    }
    case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: break;
    default: t.ok = false;
  }
  w.pImageInfo = ii;
  w.pBufferInfo = bi;
  w.pTexelBufferView = tv;
}
void gtx(GenTx &t, VkDescriptorSetLayoutBinding &b) {
  bool smp = b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || b.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  b.pImmutableSamplers = smp && b.pImmutableSamplers ? t.arr(b.pImmutableSamplers, b.descriptorCount) : nullptr;
}

#include "viple_gen_tx.inc"

static_assert(GEN_FN_COUNT <= kGenMax);
PFN_vkVoidFunction gen_a(int i) {
  PFN_vkVoidFunction &f = g.gen_fa[i];
  for (int k = 0; !f && k < 3 && kGenNames[i][k]; k++) f = g.next_gdpa(devA(), kGenNames[i][k]);
  return f;
}
PFN_vkVoidFunction gen_b(int i) {
  if (g.b_gone) return nullptr;  // §DUAL-BFAIL：呼叫端都會看是不是空的
  PFN_vkVoidFunction &f = g.gen_fb[i];
  for (int k = 0; !f && g.dev_b && g.B.gdpa && k < 3 && kGenNames[i][k]; k++) f = g.B.gdpa(g.dev_b, kGenNames[i][k]);
  if (!f && g.dev_b && driver_leaf(gen_a(i))) f = gen_a(i);  // 同一個驅動的進入點，兩張卡共用
  return f;
}

// 手寫的包裝用：取一個函式在 A、B 的進入點（每個裝置記一次）
template <class F>
struct Fn2 {
  F a = nullptr, b = nullptr;
};
template <class F>
Fn2<F> fn2(int id, const char *name, const char *alt = nullptr) {
  PFN_vkVoidFunction &fa = g.fn2a[id], &fb = g.fn2b[id];
  if (!fa) fa = g.next_gdpa(devA(), name);
  if (!fa && alt) fa = g.next_gdpa(devA(), alt);
  if (!fb && g.dev_b && g.B.gdpa) {
    fb = g.B.gdpa(g.dev_b, name);
    if (!fb && alt) fb = g.B.gdpa(g.dev_b, alt);
    if (!fb && driver_leaf(fa)) fb = fa;
  }
  return {(F) fa, (F) fb};
}

#include "viple_layer_query.inc"
void update_sets_b(uint32_t nw, const VkWriteDescriptorSet *writes, uint32_t nc, const VkCopyDescriptorSet *copies);
#include "viple_layer_desc.inc"

// 每筆各自翻譯：一筆翻不過去不影響同一呼叫裡的其他筆
void update_sets_b(uint32_t nw, const VkWriteDescriptorSet *writes, uint32_t nc, const VkCopyDescriptorSet *copies) {
  for (uint32_t i = 0; i < nc; i++) {  // 記著的影像也跟著搬
    const uint32_t k0 = copies[i].srcBinding * 4096 + copies[i].srcArrayElement, d0 = copies[i].dstBinding * 4096 + copies[i].dstArrayElement;
    SetRec &sr = *set_rec(copies[i].srcSet), &dr = *set_rec(copies[i].dstSet);
    std::vector<SetImg> mv;
    if (sr.imgs)
      for (auto &e : *sr.imgs)
        if (e.key >= k0 && e.key < k0 + copies[i].descriptorCount) mv.push_back(e);
    if (!dr.imgs) dr.imgs = new std::vector<SetImg>;
    auto &d = *dr.imgs;
    std::erase_if(d, [&](const SetImg &e) { return e.key >= d0 && e.key < d0 + copies[i].descriptorCount; });
    for (auto &e : mv) e.key = e.key - k0 + d0, d.push_back(e);
    cs_copy_set_bufs(&sr, &dr, k0, d0, copies[i].descriptorCount);
  }
  if (!g.B.update_sets || !g.dev_b || g.split_off) return;
  GenTx t;
  std::vector<VkWriteDescriptorSet> ws;
  for (uint32_t i = 0; i < nw; i++) {
    t.ok = true;
    VkWriteDescriptorSet w = writes[i];
    gtx(t, w);
    if (t.ok) {
      ws.push_back(w);
      if (auto *ph = set_rec(writes[i].dstSet)->vs_php; ph && !ph->empty()) {  // 這幾格在 B 上不再是空 descriptor
        const uint32_t k0 = w.dstBinding * 4096 + w.dstArrayElement;
        std::erase_if(*ph, [&](uint32_t k) { return k >= k0 && k < k0 + w.descriptorCount; });
      }
    } else miss("vkUpdateDescriptorSets.write");
  }
  std::vector<VkCopyDescriptorSet> cs;
  for (uint32_t i = 0; i < nc; i++) {
    t.ok = true;
    VkCopyDescriptorSet c = copies[i];
    c.srcSet = t.h(c.srcSet);
    c.dstSet = t.h(c.dstSet);
    if (t.ok) {
      cs.push_back(c);
      auto *sp = set_rec(copies[i].srcSet)->vs_php;
      auto *&dp = set_rec(copies[i].dstSet)->vs_php;
      if ((sp && !sp->empty()) || (dp && !dp->empty())) {  // 空 descriptor 也跟著搬
        const uint32_t k0 = c.srcBinding * 4096 + c.srcArrayElement, d0 = c.dstBinding * 4096 + c.dstArrayElement;
        std::vector<uint32_t> mv;
        if (sp)
          for (uint32_t k : *sp)
            if (k >= k0 && k < k0 + c.descriptorCount) mv.push_back(k - k0 + d0);
        if (!dp) dp = new std::vector<uint32_t>;
        std::erase_if(*dp, [&](uint32_t k) { return k >= d0 && k < d0 + c.descriptorCount; });
        dp->insert(dp->end(), mv.begin(), mv.end());
      }
    } else miss("vkUpdateDescriptorSets.copy");
  }
  if (!ws.empty() || !cs.empty()) g.B.update_sets(g.dev_b, (uint32_t) ws.size(), ws.data(), (uint32_t) cs.size(), cs.data());
}
VkDescriptorSetLayout make_dsl_b(const VkDescriptorSetLayoutCreateInfo *ci) {
  GenTx t;
  VkDescriptorSetLayout b = VK_NULL_HANDLE;
  auto *bi = t.arr(ci, 1);
  if (!t.ok || g.B.create_dsl(g.dev_b, bi, nullptr, &b) != VK_SUCCESS) return VK_NULL_HANDLE;
  return b;
}

// 更新樣板：建立時記下各欄位，使用時展開成一般的 VkWriteDescriptorSet，兩張卡走同一條路
struct DxTemplate {
  std::vector<VkDescriptorUpdateTemplateEntry> e;
  VkPipelineBindPoint bp;
};
VKAPI_ATTR VkResult VKAPI_CALL CreateTmpl(VkDevice dev, const VkDescriptorUpdateTemplateCreateInfo *ci, const VkAllocationCallbacks *ac, VkDescriptorUpdateTemplate *out) {
  (void) dev, (void) ac;
  hit("vkCreateDescriptorUpdateTemplate");
  auto *t = new DxTemplate {{ci->pDescriptorUpdateEntries, ci->pDescriptorUpdateEntries + ci->descriptorUpdateEntryCount}, ci->pipelineBindPoint};
  *out = (VkDescriptorUpdateTemplate) (uintptr_t) t;
  return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyTmpl(VkDevice dev, VkDescriptorUpdateTemplate x, const VkAllocationCallbacks *ac) {
  (void) dev, (void) ac;
  delete (DxTemplate *) (uintptr_t) x;
}
void tmpl_expand(GenTx &t, const DxTemplate &T, VkDescriptorSet set, const void *data, std::vector<VkWriteDescriptorSet> &ws) {
  for (auto &e : T.e) {
    VkWriteDescriptorSet w {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = e.dstBinding;
    w.dstArrayElement = e.dstArrayElement;
    w.descriptorCount = e.descriptorCount;
    w.descriptorType = e.descriptorType;
    auto *src = (const uint8_t *) data + e.offset;
    if (e.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
      auto *ib = (VkWriteDescriptorSetInlineUniformBlock *) t.mem(sizeof(VkWriteDescriptorSetInlineUniformBlock));
      *ib = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK, nullptr, e.descriptorCount, src};
      w.pNext = ib;
      ws.push_back(w);
      continue;
    }
    bool img = e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || e.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
               e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || e.descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    bool tex = e.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    size_t sz = img ? sizeof(VkDescriptorImageInfo) : tex ? sizeof(VkBufferView) : sizeof(VkDescriptorBufferInfo);
    auto *dst = (uint8_t *) t.mem(sz * std::max(1u, e.descriptorCount));
    for (uint32_t i = 0; i < e.descriptorCount; i++) std::memcpy(dst + sz * i, src + e.stride * i, sz);
    if (img) w.pImageInfo = (VkDescriptorImageInfo *) dst;
    else if (tex) w.pTexelBufferView = (VkBufferView *) dst;
    else w.pBufferInfo = (VkDescriptorBufferInfo *) dst;
    ws.push_back(w);
  }
}
VKAPI_ATTR void VKAPI_CALL UpdateTmpl(VkDevice dev, VkDescriptorSet set, VkDescriptorUpdateTemplate x, const void *data) {
  hit("vkUpdateDescriptorSetWithTemplate");
  GenTx t;
  std::vector<VkWriteDescriptorSet> ws;
  tmpl_expand(t, *(DxTemplate *) (uintptr_t) x, set, data, ws);
  UpdateSets(dev, (uint32_t) ws.size(), ws.data(), 0, nullptr);
}

// push descriptor：記目前這條 command buffer 取樣的影像（認出並排 RT 用）
void note_push_imgs(VkCommandBuffer cb, uint32_t n, const VkWriteDescriptorSet *w) {
  Cb *c = cb_of(cb);
  if (!c) return;
  c->push_imgs.clear();
  c->push_stor.clear();
  for (uint32_t i = 0; i < n; i++) {
    if (w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
      for (uint32_t k = 0; k < w[i].descriptorCount; k++)
        if (auto v = g.views.find(K(w[i].pImageInfo[k].imageView)); v != g.views.end()) c->push_stor.push_back(v->second.ref());
    if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && w[i].descriptorType != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) continue;
    for (uint32_t k = 0; k < w[i].descriptorCount; k++) {
      auto v = g.views.find(K(w[i].pImageInfo[k].imageView));
      if (v != g.views.end()) c->push_imgs.push_back(K(v->second.image));
    }
  }
  c->ei_dirty = 1;  // §EYE-INTER
  ep_push(c);  // §EP-SKIP（viple_layer_ep.inc）
  if (shr_any()) shr_note_push(c);  // §DUAL-SHARED
  c->cs_gsets_dirty = true;
}
VKAPI_ATTR void VKAPI_CALL PushSet2(VkCommandBuffer cb, const VkPushDescriptorSetInfo *info) {
  std::lock_guard lk(g.mu);
  hit("vkCmdPushDescriptorSet2");
  auto f = fn2<PFN_vkCmdPushDescriptorSet2>(0, "vkCmdPushDescriptorSet2", "vkCmdPushDescriptorSet2KHR");
  note_push_imgs(cb, info->descriptorWriteCount, info->pDescriptorWrites);
  Cb *c = cb_of(cb);
  bind_flush(c, true, true);
  if (c && c->b_recording) {
    GenTx t;
    auto *bi = t.arr(info, 1);
    if (t.ok && f.b) bq_drain(), f.b(c->b, bi);
    else b_state_bad(c, "vkCmdPushDescriptorSet2");
  }
  if (f.a) f.a(cb, info);
}
VKAPI_ATTR void VKAPI_CALL PushSetTmpl2(VkCommandBuffer cb, const VkPushDescriptorSetWithTemplateInfo *info) {
  GenTx t;
  std::vector<VkWriteDescriptorSet> ws;
  auto &T = *(DxTemplate *) (uintptr_t) info->descriptorUpdateTemplate;
  tmpl_expand(t, T, VK_NULL_HANDLE, info->pData, ws);
  VkPushDescriptorSetInfo pi {VK_STRUCTURE_TYPE_PUSH_DESCRIPTOR_SET_INFO};
  pi.stageFlags = T.bp == VK_PIPELINE_BIND_POINT_COMPUTE ? (VkShaderStageFlags) VK_SHADER_STAGE_COMPUTE_BIT : (VkShaderStageFlags) VK_SHADER_STAGE_ALL_GRAPHICS;
  pi.layout = info->layout;
  pi.set = info->set;
  pi.descriptorWriteCount = (uint32_t) ws.size();
  pi.pDescriptorWrites = ws.data();
  PushSet2(cb, &pi);
}

// 第一版：樣板的 handle 是 layer 自己做的，不可以原樣交給驅動，所以展開成一般的 push descriptor
VKAPI_ATTR void VKAPI_CALL PushSetTmpl1(VkCommandBuffer cb, VkDescriptorUpdateTemplate x, VkPipelineLayout layout, uint32_t set, const void *data) {
  std::lock_guard lk(g.mu);
  hit("vkCmdPushDescriptorSetWithTemplate");
  GenTx t;
  std::vector<VkWriteDescriptorSet> ws;
  auto &T = *(DxTemplate *) (uintptr_t) x;
  tmpl_expand(t, T, VK_NULL_HANDLE, data, ws);
  auto f = fn2<PFN_vkCmdPushDescriptorSet>(7, "vkCmdPushDescriptorSet", "vkCmdPushDescriptorSetKHR");
  note_push_imgs(cb, (uint32_t) ws.size(), ws.data());
  Cb *c = cb_of(cb);
  bind_flush(c, true, true);
  if (c && c->b_recording) {
    auto bl = t.h(layout);
    auto *bw = t.arr(ws.data(), ws.size());
    if (t.ok && f.b) bq_drain(), f.b(c->b, T.bp, bl, set, (uint32_t) ws.size(), bw);
    else b_state_bad(c, "vkCmdPushDescriptorSetWithTemplate");
  }
  if (f.a) f.a(cb, T.bp, layout, set, (uint32_t) ws.size(), ws.data());
}

// 應用程式可以先送出等待 event／timeline 的工作，CPU 之後才寫資料、觸發：觸發前要把影子裡的新資料送進兩張卡
VKAPI_ATTR VkResult VKAPI_CALL SetEv(VkDevice dev, VkEvent e) {
  std::lock_guard lk(g.mu);
  hit("vkSetEvent");
  if (g.out_local) copy_all_host();
  auto f = fn2<PFN_vkSetEvent>(8, "vkSetEvent");
  GenTx t;
  VkEvent be = t.h(e);
  if (t.ok && be && f.b) f.b(g.dev_b, be);
  return f.a(dev, e);
}

// ---------------------------------------------------------------- buffer device address
// 建裝置時打開 bufferDeviceAddressCaptureReplay，第二張卡的記憶體用第一張卡的位址去要，兩張卡的 GPU 位址就相同，
// 應用程式把位址放進 push constant 或 buffer 都直接有效。對不上才停用分眼。
VKAPI_ATTR VkDeviceAddress VKAPI_CALL GetBda(VkDevice dev, const VkBufferDeviceAddressInfo *info) {
  std::lock_guard lk(g.mu);
  hit("vkGetBufferDeviceAddress");
  auto f = fn2<PFN_vkGetBufferDeviceAddress>(1, "vkGetBufferDeviceAddress", "vkGetBufferDeviceAddressKHR");
  VkDeviceAddress a = f.a ? f.a(dev, info) : 0;
  if (!g.dev_b || g.split_off || b_unused()) return a;  // §DUAL-BFAIL：第二張卡壞了就不會再有它的位址，比了一定不同
  auto it = g.buffers.find(K(info->buffer));
  VkDeviceAddress b = 0;
  if (it != g.buffers.end() && it->second && f.b) {
    VkBufferDeviceAddressInfo bi = *info;
    bi.buffer = as_h<VkBuffer>(it->second);
    b = f.b(g.dev_b, &bi);
  }
  if (a == b) g.bda_same++;
  else {
    if (g.bda_diff++ < 4) logfmt("buffer device address 兩張卡不同：A=%llx B=%llx（bda_same=%llu retry=%llu alloc_fail=%llu img_skip=%llu）", (unsigned long long) a, (unsigned long long) b,
      (unsigned long long) g.bda_same, (unsigned long long) g.bda_retry, (unsigned long long) g.bda_alloc_fail, (unsigned long long) g.bda_img_skip);
    // VIPLE_MIRROR_BDA_DIFF=ignore：照樣分眼。只適用於「拿了位址但不會交給 GPU 用」的程式（DXVK 的 D3D11 在沒有 descriptor buffer 時就是這樣）
    static const bool ign = [] {
      const char *e = vcfg("VIPLE_MIRROR_BDA_DIFF");
      return e && e[0] == 'i';
    }();
    if (!ign) split_disable("vkGetBufferDeviceAddress（兩張卡的位址不同）", (uint32_t) viple_vr_ipc::DegradeReason::AddressDiffers);
  }
  return a;
}

// ---------------------------------------------------------------- query、render pass、command buffer

VKAPI_ATTR void VKAPI_CALL BeginRP2(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, const VkSubpassBeginInfo *si) { CmdBeginRP(cb, bi, si ? si->contents : VK_SUBPASS_CONTENTS_INLINE); }
VKAPI_ATTR void VKAPI_CALL EndRP2(VkCommandBuffer cb, const VkSubpassEndInfo *ei) {
  (void) ei;
  CmdEndRP(cb);
}
VKAPI_ATTR void VKAPI_CALL NextSub(VkCommandBuffer cb, VkSubpassContents co) {
  std::lock_guard lk(g.mu);
  hit("vkCmdNextSubpass");
  auto f = fn2<PFN_vkCmdNextSubpass>(4, "vkCmdNextSubpass");
  Cb *c = cb_of(cb);
  if (c && c->b_recording && c->b_rp && f.b) bq_drain(), f.b(c->b, co);
  f.a(cb, co);
}
VKAPI_ATTR void VKAPI_CALL NextSub2(VkCommandBuffer cb, const VkSubpassBeginInfo *bi, const VkSubpassEndInfo *ei) {
  (void) ei;
  NextSub(cb, bi ? bi->contents : VK_SUBPASS_CONTENTS_INLINE);
}

VKAPI_ATTR void VKAPI_CALL ExecCmds(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *cbs) {
  std::lock_guard lk(g.mu);
  hit("vkCmdExecuteCommands");
  ei_stop("secondary command buffers");  // §EYE-INTER
  ep_disable("次級 command buffer（錄製順序不是執行順序）");  // §EP-SKIP（viple_layer_ep.inc）
  auto f = fn2<PFN_vkCmdExecuteCommands>(5, "vkCmdExecuteCommands");
  Cb *c = cb_of(cb);
  if (rptime_cfg() && c) rptime_exec_cmds(c, n, cbs);
  std::vector<VkCommandBuffer> bs;
  // 原生 Vulkan：第二張卡這一層沒有 begin 時，次級的內容會在 render pass 外執行（見 CmdBeginRP 的 Xid 31），不送
  const bool b_go = c && c->b_recording && f.b && !(g.nvk && c->skip_rp > 0);
  for (uint32_t i = 0; i < n; i++) {
    Cb *s = cb_of(cbs[i]);
    if (auto w = g.s1b_cbw.find(K(cbs[i])); w != g.s1b_cbw.end() && !w->second.empty()) {
      auto ops = w->second;
      auto &d = g.s1b_cbw[K(cb)];
      d.insert(d.end(), ops.begin(), ops.end());
    }
    if (!s || !c) continue;
    if (s->has_draw) c->has_draw = true;
    if ((s->has_draw && !s->pv_a) || s->pv_old) c->pv_old = true;  // §DUAL-VERIFY：次級看它自己錄的當時
    if (s->has_draw && !c->att_pend.empty()) {  // 次級的 draw 兩張卡都畫，範圍不知道：當成整個 render area
      uint32_t nv = std::exchange(c->nvp, 0u);
      img_draw_mark(c, 2);
      c->nvp = nv;
    }
    c->qops.insert(c->qops.end(), s->qops.begin(), s->qops.end());
    for (auto &x : s->shr_rd) shr_note(c, x.first, x.second);  // §DUAL-SHARED
    c->old_split = c->old_split || s->old_split;  // §DUAL-BFAIL：次級可能更早錄、一直重複執行
    int slot = s->cur >= 0 ? s->cur : s->sent_slot;
    if (slot < 0 || slot >= s->ring_n || s->ring_st[slot] == 1) {
      miss("vkCmdExecuteCommands.slot");
      if (g.nvk_log) nvk_exec_sec(c, s, false);
      continue;
    }
    if (g.nvk && b_go && !nvk_sec_idle(s, slot)) {  // 第二張卡等不到：這一條不送
      nvk_exec_sec(c, s, false);
      continue;
    }
    if (g.nvk_log) nvk_exec_sec(c, s, b_go);
    bs.push_back(s->ring[slot]);
    c->exec.push_back({K(cbs[i]), slot});
    s->ring_st[slot] = 4;
    s->ring_ref[slot]++;
    s->sent_slot = slot;
    s->b = VK_NULL_HANDLE;
    s->cur = -1;
  }
  if (g.nvk_log) nvk_stat(kNvkSecondary, n);
  if (b_go && !bs.empty()) bq_drain(), f.b(c->b, (uint32_t) bs.size(), bs.data());
  f.a(cb, n, cbs);
}

// DXVK 只重設整個 pool：錄好卻沒送出去的影子槽要放回來，否則會用完
VKAPI_ATTR VkResult VKAPI_CALL ResetCPool(VkDevice dev, VkCommandPool pool, VkCommandPoolResetFlags fl) {
  {
    std::lock_guard lk(g.mu);
    hit("vkResetCommandPool");
    auto it = g.pool_cbs.find(K(pool));
    if (it != g.pool_cbs.end())
      for (uint64_t k : it->second) {
        auto ci = g.cbs.find(k);
        if (ci == g.cbs.end()) continue;
        Cb &c = ci->second;
        s1b_cb_reset(as_h<VkCommandBuffer>(k));
        s2b_cb_drop(&c);
        if (rptime_cfg()) rptime_reset_cb(&c);
        for (int i = 0; i < c.ring_n; i++)
          if (c.ring_st[i] == 1 || c.ring_st[i] == 2) c.ring_st[i] = 0;
        c.b = VK_NULL_HANDLE;
        exec_unref(c);
        c.cur = c.sent_slot = -1;
        c.b_recording = false;
      }
  }
  return fn2<PFN_vkResetCommandPool>(6, "vkResetCommandPool").a(dev, pool, fl);
}

VKAPI_ATTR VkResult VKAPI_CALL SignalSem(VkDevice dev, const VkSemaphoreSignalInfo *si) {
  {
    std::lock_guard lk(g.mu);
    hit("vkSignalSemaphore");
    if (g.out_local) copy_all_host();
    if (auto it = g.timeline.find(K(si->semaphore)); it != g.timeline.end()) it->second = std::max(it->second, si->value);
  }
  auto f = (PFN_vkSignalSemaphore) g.next_gdpa(dev, "vkSignalSemaphore");
  return f(dev, si);
}

VKAPI_ATTR VkResult VKAPI_CALL MapMem2(VkDevice dev, const VkMemoryMapInfo *mi, void **pp) {
  TwWait _tw(TwKind::Map, tw_table());  // §THREAD-WAIT（轉 MapMem 時內層不重複算；帶 pNext 直接往下那條也算得到）
  if (mi->pNext) {
    // 指定映射位址（Wine 的 32 位元程式）：影子做不到
    split_disable("vkMapMemory2（指定映射位址）");
    auto f = (PFN_vkMapMemory2) g.next_gdpa(dev, "vkMapMemory2");
    if (!f) f = (PFN_vkMapMemory2) g.next_gdpa(dev, "vkMapMemory2KHR");
    return f(dev, mi, pp);
  }
  return MapMem(dev, mi->memory, mi->offset, mi->size, mi->flags, pp);
}
VKAPI_ATTR VkResult VKAPI_CALL UnmapMem2(VkDevice dev, const VkMemoryUnmapInfo *mi) {
  TwWait _tw(TwKind::Map, tw_table());  // §THREAD-WAIT
  UnmapMem(dev, mi->memory);
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL SetDbgName(VkDevice dev, const VkDebugUtilsObjectNameInfoEXT *ni) {
  if (ni->objectType == VK_OBJECT_TYPE_DESCRIPTOR_SET) return VK_SUCCESS;  // 這個 handle 是 layer 自己的，驅動不認得
  auto f = (PFN_vkSetDebugUtilsObjectNameEXT) g.next_gdpa(dev, "vkSetDebugUtilsObjectNameEXT");
  return f ? f(dev, ni) : VK_SUCCESS;
}
#include "viple_layer_xfb.inc"
#include "viple_gen_fn.inc"

void gen_destroy_b(VkDevice db) {
  auto bv = (PFN_vkDestroyBufferView) g.B.gdpa(db, "vkDestroyBufferView");
  auto ev = (PFN_vkDestroyEvent) g.B.gdpa(db, "vkDestroyEvent");
  for (auto &kv : g.gen_obj[0])
    if (bv && kv.second) bv(db, as_h<VkBufferView>(kv.second), nullptr);
  for (auto &kv : g.gen_obj[1])
    if (ev && kv.second) ev(db, as_h<VkEvent>(kv.second), nullptr);
  for (auto &m : g.gen_obj) m.clear();
}

struct HookDx {
  const char *name;
  PFN_vkVoidFunction fn;
};
const HookDx kDxHooks[] = {
    {"vkGetImageMemoryRequirements2", (PFN_vkVoidFunction) Ent<ImgReq2>::call},  // 不是 nvk 就直接往下（viple_layer_nvk.inc）
    {"vkGetImageMemoryRequirements2KHR", (PFN_vkVoidFunction) Ent<ImgReq2>::call},
    {"vkGetBufferMemoryRequirements2", (PFN_vkVoidFunction) Ent<BufReq2>::call},
    {"vkGetBufferMemoryRequirements2KHR", (PFN_vkVoidFunction) Ent<BufReq2>::call},
    {"vkCreateDescriptorUpdateTemplate", (PFN_vkVoidFunction) Ent<CreateTmpl>::call},
    {"vkCreateDescriptorUpdateTemplateKHR", (PFN_vkVoidFunction) Ent<CreateTmpl>::call},
    {"vkDestroyDescriptorUpdateTemplate", (PFN_vkVoidFunction) Ent<DestroyTmpl>::call},
    {"vkDestroyDescriptorUpdateTemplateKHR", (PFN_vkVoidFunction) Ent<DestroyTmpl>::call},
    {"vkUpdateDescriptorSetWithTemplate", (PFN_vkVoidFunction) Ent<UpdateTmpl>::call},
    {"vkUpdateDescriptorSetWithTemplateKHR", (PFN_vkVoidFunction) Ent<UpdateTmpl>::call},
    {"vkCmdPushDescriptorSet2", (PFN_vkVoidFunction) Ent<PushSet2>::call},
    {"vkCmdPushDescriptorSet2KHR", (PFN_vkVoidFunction) Ent<PushSet2>::call},
    {"vkCmdPushDescriptorSetWithTemplate2", (PFN_vkVoidFunction) Ent<PushSetTmpl2>::call},
    {"vkCmdPushDescriptorSetWithTemplate2KHR", (PFN_vkVoidFunction) Ent<PushSetTmpl2>::call},
    {"vkCmdPushDescriptorSetWithTemplate", (PFN_vkVoidFunction) Ent<PushSetTmpl1>::call},
    {"vkCmdPushDescriptorSetWithTemplateKHR", (PFN_vkVoidFunction) Ent<PushSetTmpl1>::call},
    {"vkCmdPushConstants2", (PFN_vkVoidFunction) Ent<CmdPush2>::call},
    {"vkCmdPushConstants2KHR", (PFN_vkVoidFunction) Ent<CmdPush2>::call},
    {"vkSetEvent", (PFN_vkVoidFunction) Ent<SetEv>::call},
    {"vkResetQueryPool", (PFN_vkVoidFunction) Ent<ResetQP>::call},
    {"vkResetQueryPoolEXT", (PFN_vkVoidFunction) Ent<ResetQP>::call},
    {"vkGetBufferDeviceAddress", (PFN_vkVoidFunction) Ent<GetBda>::call},
    {"vkGetBufferDeviceAddressKHR", (PFN_vkVoidFunction) Ent<GetBda>::call},
    {"vkGetBufferDeviceAddressEXT", (PFN_vkVoidFunction) Ent<GetBda>::call},
    {"vkCmdBeginQuery", (PFN_vkVoidFunction) Ent<BeginQuery>::call},
    {"vkCmdEndQuery", (PFN_vkVoidFunction) Ent<EndQuery>::call},
    {"vkCmdBindTransformFeedbackBuffersEXT", (PFN_vkVoidFunction) Ent<CmdBindXfb>::call},
    {"vkCmdBeginTransformFeedbackEXT", (PFN_vkVoidFunction) Ent<CmdBeginXfb>::call},
    {"vkCmdEndTransformFeedbackEXT", (PFN_vkVoidFunction) Ent<CmdEndXfb>::call},
    {"vkCmdBeginQueryIndexedEXT", (PFN_vkVoidFunction) Ent<BeginQueryIdx>::call},
    {"vkCmdEndQueryIndexedEXT", (PFN_vkVoidFunction) Ent<EndQueryIdx>::call},
    {"vkCmdBeginRenderPass2", (PFN_vkVoidFunction) Ent<BeginRP2>::call},
    {"vkCmdBeginRenderPass2KHR", (PFN_vkVoidFunction) Ent<BeginRP2>::call},
    {"vkCmdEndRenderPass2", (PFN_vkVoidFunction) Ent<EndRP2>::call},
    {"vkCmdEndRenderPass2KHR", (PFN_vkVoidFunction) Ent<EndRP2>::call},
    {"vkCmdNextSubpass", (PFN_vkVoidFunction) Ent<NextSub>::call},
    {"vkCmdNextSubpass2", (PFN_vkVoidFunction) Ent<NextSub2>::call},
    {"vkCmdNextSubpass2KHR", (PFN_vkVoidFunction) Ent<NextSub2>::call},
    {"vkCmdExecuteCommands", (PFN_vkVoidFunction) Ent<ExecCmds>::call},
    {"vkResetCommandPool", (PFN_vkVoidFunction) Ent<ResetCPool>::call},
    {"vkSignalSemaphore", (PFN_vkVoidFunction) Ent<SignalSem>::call},
    {"vkSignalSemaphoreKHR", (PFN_vkVoidFunction) Ent<SignalSem>::call},
    {"vkMapMemory2", (PFN_vkVoidFunction) Ent<MapMem2>::call},
    {"vkMapMemory2KHR", (PFN_vkVoidFunction) Ent<MapMem2>::call},
    {"vkUnmapMemory2", (PFN_vkVoidFunction) Ent<UnmapMem2>::call},
    {"vkUnmapMemory2KHR", (PFN_vkVoidFunction) Ent<UnmapMem2>::call},
    {"vkSetDebugUtilsObjectNameEXT", (PFN_vkVoidFunction) Ent<SetDbgName>::call},
#include "viple_gen_hooks.inc"
};
PFN_vkVoidFunction find_dx_hook(const char *name) {
  for (auto &x : kDxHooks)
    if (name_is(x.name, name)) return x.fn;
  return nullptr;
}
